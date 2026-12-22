#!/usr/bin/env python3
"""The GPU page tables of drivers/board/mali.c on the host: mapping and unmapping by range (mali_vm_map_run,
hakios_mali_vm_unmap_range) must leave the same tables as page by page, for runs that start and end anywhere in a table, and
every entry that is written must be cleaned to memory. Usage: mali_vm_range_test.py [CC]"""
import os, re, subprocess, sys, tempfile

here = os.path.dirname(os.path.abspath(__file__))
source = open(os.path.join(here, '../../../drivers/board/mali.c')).read()

def function(name):
    m = re.search(r'\n(?:static )?[a-z0-9_ ]+\*?\n' + name + r'\([^;{]*\)\n\{.*?\n\}\n', source, re.S)
    assert m, name
    return m[0]

C = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint64_t addr64_t;
struct mali_vm { uint64_t *pgd; };
static struct { struct { struct mali_vm vm; bool vm_live; } c[2]; } mali_api;
static uint8_t *arena; static size_t used; static uint8_t *dirty;
#define ARENA (64u << 20)
static uint64_t phystokv_(uint64_t pa) { return (uint64_t)arena + pa; }
#define phystokv phystokv_
static uint64_t *mali_vm_table_new(struct mali_vm *vm, uint64_t *pa) { (void)vm; used += 4096; *pa = used; return (uint64_t *)(arena + used); }
static unsigned long barriers;
static void mali_flush_range(const void *va, size_t len)
{
	barriers++;
	for (size_t i = 0; i < len; i += 8) dirty[((const uint8_t *)va - arena + i) / 8] = 1;
}
static void mali_unmap_note(unsigned c, uint64_t va, uint64_t size) { (void)c; (void)va; (void)size; }
@@
static uint64_t look(struct mali_vm *vm, uint64_t va, bool *cleaned)
{
	uint64_t *t = vm->pgd;
	for (int l = 0; l < 3; l++) { uint64_t p = t[(va >> (39 - l * 9)) & 511]; if (!(p & 3)) return 0; t = (uint64_t *)phystokv(p & 0xfffffffff000ull); }
	*cleaned = dirty[((uint8_t *)&t[(va >> 12) & 511] - arena) / 8];
	return t[(va >> 12) & 511];
}
int main(void)
{
	unsigned long wrong = 0, checked = 0, by_range = 0, by_page = 0;
	arena = aligned_alloc(4096, ARENA); dirty = malloc(ARENA / 8);
	srand(1);
	for (int round = 0; round < 400; round++) {
		uint64_t pa = 0;
		memset(arena, 0, used + 8192); memset(dirty, 0, ARENA / 8); used = 0;
		for (int c = 0; c < 2; c++) { mali_api.c[c].vm.pgd = mali_vm_table_new(&mali_api.c[c].vm, &pa); mali_api.c[c].vm_live = true; }
		const uint64_t base = (round & 1) ? 0x7fc0000000ull - 0x400000 : 0x40000000ull;
		for (int k = 0; k < 12; k++) {
			const uint64_t va = base + ((uint64_t)(rand() % 2500) << 12), n = 1 + (rand() % (k & 1 ? 1500 : 5)), at = 0x202000000ull + ((uint64_t)rand() << 12);
			const bool map = rand() % 3 != 0;
			barriers = 0;
			if (map) { if (!mali_vm_map_run(&mali_api.c[0].vm, va, at, n << 12, 0x65b)) wrong++; } else hakios_mali_vm_unmap_range(0, va, n << 12);
			by_range += barriers; barriers = 0;
			for (uint64_t i = 0; i < n; i++) {
				if (map) mali_vm_map_page(&mali_api.c[1].vm, va + (i << 12), at + (i << 12), 0x65b);
				else hakios_mali_vm_unmap_range(1, va + (i << 12), 4096);
			}
			by_page += barriers;
		}
		for (uint64_t va = base - 0x4000; va < base + (4100ull << 12); va += 4096) {
			bool a = true, b = true;
			const uint64_t x = look(&mali_api.c[0].vm, va, &a), y = look(&mali_api.c[1].vm, va, &b);
			checked++; wrong += x != y || a != b;
		}
	}
	printf("%lu pages looked at, %lu wrong; barriers: %lu by range, %lu page by page\n", checked, wrong, by_range, by_page);
	return wrong != 0;
}
'''
C = C.replace('@@', ''.join(function(n) for n in ('mali_vm_map_page', 'mali_vm_map_run', 'hakios_mali_vm_unmap_range')))
with tempfile.TemporaryDirectory() as d:
    open(d + '/t.c', 'w').write(C)
    subprocess.run([sys.argv[1] if len(sys.argv) > 1 else 'cc', '-O1', '-fsanitize=address,undefined', '-Wall', '-o', d + '/t', d + '/t.c'], check=True)
    sys.exit(subprocess.run([d + '/t']).returncode)
