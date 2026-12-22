#!/usr/bin/env python3
"""The Mali scheduler and its slots (drivers/board/mali.c, from "The kernel side of HakiosMali" to the group's submit) on the
host, with a made-up firmware and MMU that keep to what panthor relies on: a group runs only in a slot whose address space
holds its own tables, its state is kept by SUSPEND in the buffer the slot names and is read back from there by RESUME, a queue
goes on where CS_EXTRACT_INIT says, one group at a time makes progress. More programs than slots draw, end, begin again and
hang; every stream must be run once, in order, by its own program's group. Usage: mali_slots_test.py [CC]"""
import os, re, subprocess, sys, tempfile

here = os.path.dirname(os.path.abspath(__file__))
source = open(os.environ.get('MALI_C', os.path.join(here, '../../../drivers/board/mali.c'))).read()

def between(a, b):
    i = source.index(a)
    return source[i:source.index(b, i)]

def function(name):
    m = re.search(r'\n(?:static )?(?:inline )?[a-z0-9_ ]+\*?\n' + name + r'\([^;{]*\)\n\{.*?\n\}\n', source, re.S)
    assert m, name
    return m[0]

C = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint64_t addr64_t; typedef uint64_t vm_offset_t;
/* memory: physical address = place in the arena */
#define ARENA (512ull << 20)
static uint8_t *arena; static uint64_t used = 0x10000;
static uint64_t kvtophys(vm_offset_t va) { return va - (uint64_t)arena; }
static vm_offset_t phystokv(uint64_t pa) { return (vm_offset_t)arena + pa; }
static void *mali_kmem_alloc(size_t n) { n = (n + 0x3fff) & ~0x3fffull; used += n; assert(used < ARENA); memset(arena + used - n, 0, n); return arena + used - n; }
#define kmem_free(map, va, size) ((void)(va))
#define kernel_map 0
#define round_page(x) (((x) + 0x3fffull) & ~0x3fffull)
static void mali_flush_range(const void *va, size_t n) { (void)va; (void)n; }
static void mali_inval_range(const void *va, size_t n) { (void)va; (void)n; }
static void mali_io_zero(void *va, size_t n) { memset(va, 0, n); }
static uint64_t clock_us = 1000; static void fw_run(uint64_t us);
static uint64_t now_us(void) { clock_us++; fw_run(1); return clock_us; }
static void sleep_us(uint64_t us) { clock_us += us; fw_run(us); }
static bool talk; static unsigned long stuck_lines, hung_lines;
static void hakios_say(const char *f, ...) { va_list a; va_start(a, f); if (talk) vprintf(f, a); va_end(a); if (strstr(f, "failed") || strstr(f, "stuck") || strstr(f, "timed out") || strstr(f, "not answer")) stuck_lines++; if (strstr(f, "hung")) hung_lines++; }
/* registers */
static uint32_t regs[0x400000 / 4]; static uint64_t mali_base;
static uint32_t rd(uint64_t r) { return regs[r / 4]; }
static void reg_written(uint64_t r);
static void wr(uint64_t r, uint32_t v) { if (r < sizeof(regs)) { regs[r / 4] = v; reg_written(r); } }
static void wr64(uint64_t r, uint64_t v) { regs[r / 4] = (uint32_t)v; regs[r / 4 + 1] = (uint32_t)(v >> 32); }
static bool wait_mask_clear(uint64_t r, uint32_t m, unsigned n) { (void)n; return (rd(r) & m) == 0; }
/* the firmware's interface memory (AS0): addressed by its own numbers */
static uint32_t fwmem[0x20000 / 4];
static uint32_t csf_read_gpu_u32(uint64_t *pgd, uint64_t va, bool *ok) { (void)pgd; (void)ok; assert(va >= 0x4000000 && va < 0x4020000); return fwmem[(va - 0x4000000) / 4]; }
static void csf_write_gpu_u32(uint64_t *pgd, uint64_t va, uint32_t v) { (void)pgd; assert(va >= 0x4000000 && va < 0x4020000); fwmem[(va - 0x4000000) / 4] = v; }
static int v11_phase2_suspend(uint64_t *a, uint64_t b, uint64_t c, uint64_t d, volatile uint32_t *e, const volatile uint32_t *f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
@@DEFS
static struct mali_unmap_ { int x; } unused_;
static bool mali_irq_attached;
@@BODY
/* the made-up firmware: contexts it holds in slots, and what it has written into suspend buffers */
struct ctx { bool there, runs; uint64_t pgd, extract; uint32_t left; };
static struct ctx in_slot[8]; static unsigned long wrong, steps, jobs_done;
#define WRONG(...) do { if (wrong++ < 10) { printf(__VA_ARGS__); printf("\n"); } } while (0)
static bool fresh[8];                              /* the slot was given to a group since its last start: programmed anew */
static uint64_t as_pgd[16]; static unsigned tlb_dirty[16];
static uint8_t *user(uint64_t pgd, uint64_t va)
{
	uint64_t *t = (uint64_t *)phystokv(pgd);
	for (int l = 0; l < 4; l++) { uint64_t e = t[(va >> (39 - 9 * l)) & 511]; if ((e & 3) == 0) return NULL; t = (uint64_t *)phystokv(e & 0xfffffffff000ull); }
	return (uint8_t *)t + (va & 0xfff);
}
static uint8_t *fw_page(uint64_t va)             /* a client's firmware-side buffers */
{
	for (unsigned c = 0; c < mali_api.nclients; c++) {
		struct mali_client *k = &mali_api.c[c];
		if (va == k->susp_va) return k->susp_kva;
		for (unsigned q = 0; q < MALI_API_QUEUES; q++) { if (va == k->uin_va[q]) return (uint8_t *)k->uin_cpu[q]; if (va == k->uout_va[q]) return (uint8_t *)k->uout_cpu[q]; }
	}
	return NULL;
}
static uint32_t fr(uint64_t va) { return fwmem[(va - 0x4000000) / 4]; }
static uint64_t fr64(uint64_t va) { return fr(va) | (uint64_t)fr(va + 4) << 32; }
static uint32_t glb_in_[64], glb_out_[64];
static void reg_written(uint64_t r)
{
	for (unsigned as = 1; as < 8; as++) if (r == MALI_AS_REG(as, 0x18U)) {
		if (rd(r) == 1U) {
			const uint64_t pgd = (rd(MALI_AS_REG(as, 0x30U)) & 0xf) == 6 ? rd(MALI_AS_REG(as, 0)) | (uint64_t)rd(MALI_AS_REG(as, 4)) << 32 : 0;
			if (in_slot[as - 1].there && in_slot[as - 1].runs && pgd != as_pgd[as]) WRONG("AS%u changed under a running group", as);
			if (pgd != 0 && tlb_dirty[as]) WRONG("AS%u: new tables, the old ones' entries not flushed", as);
			as_pgd[as] = pgd; fresh[as - 1] = true; if (pgd != 0) tlb_dirty[as] = 1;
		}
		if (rd(r) == 5U && (rd(MALI_AS_REG(as, 0x10U)) & 63) == 47) tlb_dirty[as] = 0;
	}
	if (r != MALI_CSF_KERNEL_DB0) return;
	for (unsigned s = 0; s < 8; s++) {
		if (((glb_in_[2] ^ glb_out_[2]) >> s & 1) == 0) continue;
		glb_out_[2] ^= 1u << s;
		const struct mali_csg_if *g = &mali_api.csg[s]; struct ctx *k = &in_slot[s];
		const uint32_t req = fr(g->in), ack = fr(g->out);
		uint32_t *ackp = &fwmem[(g->out - 0x4000000) / 4];
		if ((req & 7) != (ack & 7)) switch (req & 7) {
		case 1: case 3: {
			if (k->there && k->runs) { WRONG("slot %u: START or RESUME on a running group", s); break; }
			const uint32_t as = fr(g->in + 0x50);
			uint8_t *uin = fw_page(fr64(g->cs_in[0] + 0x30)), *susp = fw_page(fr64(g->in + 0x40));
			if (as != s + 1 || as_pgd[as] == 0) WRONG("slot %u: started with AS%u, tables %#lx", s, as, (unsigned long)as_pgd[as & 15]);
			if (uin == NULL || susp == NULL) { WRONG("slot %u: no buffers", s); break; }
			if ((req & 7) == 3) {
				struct ctx was;
				memcpy(&was, susp, sizeof(was));
				if (!was.there || was.pgd != as_pgd[as]) WRONG("slot %u: resumed another group's state", s);
				if (fresh[s] && *(uint64_t *)(uin + 8) != was.extract) WRONG("slot %u: goes on at %#lx, was at %#lx", s, (unsigned long)*(uint64_t *)(uin + 8), (unsigned long)was.extract);
				*k = was;
			} else *k = (struct ctx){ .pgd = as_pgd[as], .extract = *(uint64_t *)(uin + 8) };
			k->there = k->runs = true; fresh[s] = false;
			fwmem[(g->cs_out[0] - 0x4000000) / 4] = (fr(g->cs_out[0]) & ~7u) | 1;
			break; }
		case 2: {
			uint8_t *susp = fw_page(fr64(g->in + 0x40));
			if (!k->there || !k->runs) WRONG("slot %u: SUSPEND of nothing", s);
			k->runs = false; memcpy(susp, k, sizeof(*k)); break; }
		case 0: k->there = k->runs = false; break;
		}
		*ackp = req;
		fwmem[(g->out + 0x14 - 0x4000000) / 4] = fr(g->in + 0x34);
	}
}
/* the one running group with work goes on: every window of its ring is one job of some microseconds, its last word SYNC_ADD32 */
static int hang_pgd_set; static uint64_t hang_pgd;
static void fw_run(uint64_t us)
{
	while (us != 0) {
		struct ctx *k = NULL; unsigned at = 0;
		for (unsigned s = 0; s < 8 && k == NULL; s++) {
			if (!in_slot[s].there || !in_slot[s].runs) continue;
			uint8_t *uin = fw_page(fr64(mali_api.csg[s].cs_in[0] + 0x30));
			if (*(uint64_t *)uin != in_slot[s].extract) { k = &in_slot[s]; at = s; }
		}
		if (k == NULL) return;
		if (hang_pgd_set && k->pgd == hang_pgd) return;             /* this one is stuck and holds the GPU */
		if (as_pgd[at + 1] != k->pgd) { WRONG("slot %u runs in another program's memory", at); return; }
		if (k->left == 0) k->left = 1 + (uint32_t)rand() % 3000;
		const uint64_t n = k->left < us ? k->left : us;
		k->left -= (uint32_t)n; us -= n; steps++;
		if (k->left != 0) return;
		k->left = 0;
		uint8_t *uin = fw_page(fr64(mali_api.csg[at].cs_in[0] + 0x30)), *uout = fw_page(fr64(mali_api.csg[at].cs_in[0] + 0x38));
		uint64_t e = (k->extract + 255) & ~255ull, stop = *(uint64_t *)uin; uint64_t reg = 0; bool added = false;
		for (; e < stop && !added; e += 8) {
			uint64_t *w = (uint64_t *)user(k->pgd, fr64(mali_api.csg[at].cs_in[0] + 0x10) + e % MALI_API_RING_SIZE);
			if (w == NULL) { WRONG("ring not mapped"); return; }
			if (*w >> 56 == 1) reg = *w & 0xffffffffffffull;
			if (*w >> 56 == 0x25) { uint32_t *sync = (uint32_t *)user(k->pgd, reg); if (sync == NULL) WRONG("seqno not mapped"); else ++*sync; added = true; jobs_done++; }
		}
		if (!added) WRONG("a ring without a job: %#lx..%#lx", (unsigned long)k->extract, (unsigned long)stop);
		k->extract = e; *(uint64_t *)uout = e;
	}
}
#define PROGRAMS 23
int main(int argc, char **argv)
{
	static uint64_t boot_pgd[1]; (void)boot_pgd;
	talk = argc > 1; (void)argv; arena = aligned_alloc(0x10000, ARENA); memset(arena, 0, ARENA); srand(7);
	mali_base = 0; regs[0x18 / 4] = 0xff; regs[MALI_SHADER_PRESENT_LO / 4] = 0xee0077;
	mali_api.glb_in = glb_in_; mali_api.glb_out = glb_out_; mali_api.ncsg = 8; mali_api.nslots = MALI_SLOTS; mali_api.nclients = MALI_CLIENTS; mali_api.ready = true;
	for (unsigned s = 0; s < MALI_SLOTS; s++) mali_api.slot_client[s] = -1;
	for (unsigned s = 0; s < 8; s++) {
		struct mali_csg_if *g = &mali_api.csg[s]; g->in = 0x4003000 + s * 0x80; g->out = 0x4007000 + s * 0x40;
		for (unsigned q = 0; q < 3; q++) { g->cs_in[q] = 0x4008000 + s * 0x400 + q * 0x80; g->cs_out[q] = 0x400c000 + s * 0x400 + q * 0x100; }
	}
	for (unsigned c = 0; c < MALI_CLIENTS; c++) {
		struct mali_client *k = &mali_api.c[c]; k->slot = -1; k->susp_kva = mali_kmem_alloc(0x7000);
		k->susp_va = 0x4100000 + c * 0x20000; k->protm_va = k->susp_va + 0x7000;
		for (unsigned q = 0; q < 3; q++) { k->uin_va[q] = k->susp_va + 0xe000 + q * 0x2000; k->uout_va[q] = k->uin_va[q] + 0x1000; k->uin_cpu[q] = mali_kmem_alloc(4096); k->uout_cpu[q] = mali_kmem_alloc(4096); }
	}
	int client[PROGRAMS]; uint32_t want[PROGRAMS] = { 0 }; uint64_t since[PROGRAMS]; unsigned long submits = 0, ends = 0, hangs = 0; uint64_t ui_longest = 0, app_longest = 0;
	for (int p = 0; p < PROGRAMS; p++) client[p] = -1;
	for (unsigned long round = 0; round < 120000; round++) {
		int p = rand() % 4 == 0 ? 0 : rand() % PROGRAMS;
		if (client[p] < 0) {
			int c = hakios_mali_client_open(p == 0);
			if (c < 0 || (p == 0) != (c == 0)) { WRONG("no client"); continue; }
			if (hakios_mali_vm_create(c) != 0 || hakios_mali_group_create(c, 1, ~0ull, ~0ull, 0, 0) != 0) { WRONG("no group for %d", c); hakios_mali_client_close(c); continue; }
			client[p] = c; want[p] = 0; since[p] = clock_us;
		} else if (p != 0 && rand() % 400 == 0) { hakios_mali_client_close(client[p]); client[p] = -1; ends++; }
		else if (p != 0 && rand() % 6000 == 0 && !hang_pgd_set) { hang_pgd = mali_api.c[client[p]].vm.pgd_pa; hang_pgd_set = 1; uint32_t q; hakios_mali_group_submit(client[p], 0, 0x1000, 64, &q); for (int i = 0; i < 400; i++) { sleep_us(100); hakios_mali_poll(); } hakios_mali_hang(client[p]); hang_pgd_set = 0; hakios_mali_client_close(client[p]); client[p] = -1; hangs++; }
		else if ((int32_t)(want[p] - hakios_mali_seq_value(client[p], 0)) < 6) {
			uint32_t seq = 0;
			if (want[p] == hakios_mali_seq_value(client[p], 0)) since[p] = clock_us;
			if (hakios_mali_group_submit(client[p], 0, 0x1000, 64, &seq) != 0) WRONG("submit refused");
			if (seq != ++want[p]) WRONG("sequence %u, not %u", seq, want[p]);
			submits++;
		}
		sleep_us(rand() % 500); hakios_mali_poll();
		for (int k = 0; k < PROGRAMS; k++) if (client[k] >= 0) {
			const uint32_t done = hakios_mali_seq_value(client[k], 0);
			if ((int32_t)(done - want[k]) > 0) WRONG("program %d: %u done of %u", k, done, want[k]);
			if (hakios_mali_hung(client[k])) WRONG("program %d hung", k);
			if (hakios_mali_seq_done(client[k], 0, want[k])) { uint64_t t = clock_us - since[k]; if (want[k] && t < 60000000) { if (k == 0 && t > ui_longest) ui_longest = t; if (k != 0 && t > app_longest) app_longest = t; } since[k] = clock_us; }
			else if (clock_us - since[k] > 60000000) { WRONG("program %d waits for a minute: %u of %u, slot %d", k, done, want[k], mali_api.c[client[k]].slot); return 1; }
		}
		unsigned held = 0; for (unsigned s = 0; s < MALI_SLOTS; s++) { const int c = mali_api.slot_client[s]; if (c >= 0) { held++; if (mali_api.c[c].slot != (int)s) WRONG("slot %u and client %d disagree", s, c); } } (void)held;
	}
	for (int i = 0; i < 20000; i++) { sleep_us(1000); hakios_mali_poll(); }
	for (int k = 0; k < PROGRAMS; k++) if (client[k] >= 0 && hakios_mali_seq_value(client[k], 0) != want[k]) WRONG("program %d left at %u of %u", k, hakios_mali_seq_value(client[k], 0), want[k]);
	uint32_t st[4]; hakios_mali_sched_stat(st);
	/* two left: the window server is suspended for the other's sake, the other hangs and is ended -- the first must go on */
	for (int k = 0; k < PROGRAMS; k++) if (client[k] >= 0) { hakios_mali_client_close(client[k]); client[k] = -1; }
	for (int again = 0; again < 20; again++) {
		uint32_t q; const int u = hakios_mali_client_open(1), o = hakios_mali_client_open(0);
		if (u != 0 || o <= 0 || hakios_mali_vm_create(u) || hakios_mali_group_create(u, 1, ~0ull, ~0ull, 0, 0) || hakios_mali_vm_create(o) || hakios_mali_group_create(o, 1, ~0ull, ~0ull, 0, 0)) { WRONG("two alone: not made"); break; }
		hang_pgd = mali_api.c[o].vm.pgd_pa; hang_pgd_set = 1; hakios_mali_group_submit(o, 0, 0x1000, 64, &q);
		for (int i = 0; i < 20; i++) { sleep_us(1000); hakios_mali_poll(); }
		hakios_mali_hang(o); hang_pgd_set = 0; hakios_mali_group_submit(u, 0, 0x1000, 64, &q);
		for (int i = 0; i < 100; i++) { sleep_us(1000); hakios_mali_poll(); }
		if (!hakios_mali_seq_done(u, 0, q)) WRONG("two alone: the window server waits for ever");
		hakios_mali_client_close(o); hakios_mali_client_close(u);
	}
	printf("%lu jobs of %d programs in %u slots, %lu programs ended, %lu hung; %u turns, %u changes of slot; %lu wrong; lines of trouble %lu\n", submits, PROGRAMS, MALI_SLOTS, ends, hangs, st[0], st[1], wrong, stuck_lines);
	return wrong != 0 || st[1] == 0;
}
'''
defs = '\n'.join(re.findall(r'^#define (?:MALI_(?:PAGE_SIZE|AS\w*|MMU_IRQ\w*|CSF_KERNEL_DB0|SHADER_PRESENT_LO|VM_TABLES_MAX|GPU_ID)|CS_\w+|CSF_USER_DB)\b.*$', source, re.M))
defs += '\n' + between('struct mali_vm {', '};') + '};\n'
for n in ('mali_vm_table_new', 'mali_vm_init', 'mali_vm_map_page', 'mali_vm_map_run', 'mali_vm_map_kmem', 'mali_vm_enable', 'mali_as_disable', 'csf_glb_db_toggle', 'csf_g0_ring_cs'):
    defs += function(n)
body = between('#define MALI_API_QUEUES         3U', '/* Has queue `queue` passed sequence number `seq`?')
# registers the test does not have, and the heap (memory only)
body = body.replace('uint32_t hakios_mali_reg(uint32_t offset);', '')
for gone in ('hakios_mali_info', 'hakios_mali_reg'):
    body = body.replace(function(gone), '\n')
tail = ''
tail += 'int hakios_mali_seq_done(unsigned c, unsigned queue, uint32_t seq);\nuint32_t hakios_mali_seq_value(unsigned c, unsigned queue);\nint hakios_mali_hung(unsigned c);\nvoid hakios_mali_poll(void);\n'
tail += 'static int mali_recover_locked(void) { return -1; }\nvoid hakios_mali_heap_destroy(unsigned c) { (void)c; }\nstatic void mali_poll_client(unsigned c) { (void)c; }\n'
for n in ('hakios_mali_seq_done', 'hakios_mali_poll', 'hakios_mali_seq_value', 'hakios_mali_hang', 'hakios_mali_hung'):
    tail += function(n)
C = C.replace('@@DEFS', defs).replace('@@BODY', body + tail)
C = re.sub(r'__asm__ volatile\("[^"]*"[^;"]*("[^"]*")?\);', ';', C)
with tempfile.TemporaryDirectory() as d:
    keep = os.environ.get('KEEP', d)
    open(keep + '/t.c', 'w').write(C)
    subprocess.run([sys.argv[1] if len(sys.argv) > 1 else 'cc', '-O1', '-g', '-std=gnu11', '-fsanitize=address,undefined', '-Wno-unused', '-o', d + '/t', keep + '/t.c'], check=True)
    sys.exit(subprocess.run([d + '/t'] + sys.argv[2:]).returncode)
