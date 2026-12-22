/*
 * a64emu_isles.c itself, on the processor: its islands in the gaps of a made-up shared region, seen at two addresses as by two
 * programs, its branches written over the instructions, and what was there run through them. The kernel's calls it makes are
 * stood in for here (a64emu_isles_test.sh gives it empty headers). No libc.
 */
#define test_main one_isle_main
#include "a64emu_isle_test.c"
#undef test_main

typedef int kern_return_t; typedef u64 vm_map_offset_t, vm_offset_t, vm_object_offset_t, pmap_paddr_t, user_addr_t;
typedef struct { int vmp_cs_validated, vmp_wpmapped; } *vm_page_t;
typedef struct object { int fd; u64 size; int references, copy_strategy; } *vm_object_t;
typedef struct map { u64 base; int serial_id; } *vm_map_t;
typedef struct { int vmkf_no_copy_on_read, vmkf_range_id, vmf_permanent, anywhere; } vm_map_kernel_flags_t;
typedef struct region { u64 sr_base_address, sr_size; u32 sr_slide; bool sr_driverkit, sr_64bit, sr_hakios_isles; int sr_cpu_type; } *vm_shared_region_t;
struct shared_file_mapping_slide_np { u64 sms_address, sms_size; };
struct _sr_file_mappings { int fd; u32 mappings_count; struct shared_file_mapping_slide_np *mappings; };
struct task { vm_shared_region_t shared_region; };
#define NULL ((void *)0)
#define __unused __attribute__((unused))
#define TUNABLE(type, name, arg, value) type name = value
#define LCK_GRP_DECLARE(name, text) int name
#define LCK_MTX_DECLARE(name, group) int name
#define lck_mtx_lock(l) (void)(*(l) += 1)
#define lck_mtx_unlock(l) (void)(*(l) -= 1)
#define VM_OBJECT_NULL ((vm_object_t)0)
#define VM_PAGE_NULL ((vm_page_t)0)
#define VM_MAP_KERNEL_FLAGS_ANYWHERE() (vm_map_kernel_flags_t){ .anywhere = 1 }
#define VM_MAP_KERNEL_FLAGS_FIXED() (vm_map_kernel_flags_t){ .anywhere = 0 }
enum { FALSE, TRUE, KERN_SUCCESS = 0, KMEM_RANGE_ID_DATA_SHARED = 1, VM_INHERIT_NONE = 2, VM_INHERIT_DEFAULT = 1, VM_KERN_MEMORY_OSFMK = 1,
    VM_PROT_READ = 1, VM_PROT_WRITE = 2, VM_PROT_EXECUTE = 4, VMP_CS_ALL_TRUE = 0xf, MEMORY_OBJECT_COPY_SYMMETRIC = 0, MEMORY_OBJECT_COPY_NONE = 1, CPU_TYPE_ARM64 = 0x100000c, Z_WAITOK = 0, Z_ZERO = 4, PAGE_SIZE = 4096 };
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define os_atomic_cmpxchg(at, old, new, order) ({ __typeof__(*(at)) o_ = (old); __atomic_compare_exchange_n(at, &o_, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED); })
#define VM_OBJECT_SET_TRUE_SHARE(o, v) (void)(o)
#define VM_PAGE_GET_PHYS_PAGE(p) ((p)->vmp_wpmapped)
#define pmap_find_phys(m, a) (kernel_sees)
#define kernel_pmap 0
#define vm_object_lock(o) (void)(o)
#define vm_object_unlock(o) (void)(o)
#define disable_preemption() (void)0
#define enable_preemption() (void)0
#define isphysmem(a) true
#define phystokv(a) (a)
#define vm_map_pmap(m) (m)
#define mmu_kvtop_wpreflight(a) (a)

static struct map kernel_space, *kernel_map = &kernel_space, user_space;
static struct task me;
static struct { u64 from, to; } mapped[256]; static unsigned mapped_count;
static int fail_at = -1;
static struct task *current_task(void) { return &me; }
static vm_map_t current_map(void) { return &user_space; }
static bool there(u64 a) { for (unsigned i = 0; i < mapped_count; i++) if (a >= mapped[i].from && a < mapped[i].to) return true; return false; }
static int copyin(user_addr_t a, void *to, u64 n) { if (!there(a) || !there(a + n - 1)) return 14; if (n == 4) { if (a & 3) return 14; *(u32 *)to = *(volatile u32 *)a; } else for (u64 i = 0; i < n; i++) ((char *)to)[i] = ((volatile char *)a)[i]; return 0; }
static u64 pmap_find_pa(__unused vm_map_t m, u64 a) { return there(a) ? a : 0; }
static void InvalidatePoU_IcacheRegion(vm_offset_t a, unsigned n) { sync((void *)a, n); }
static void printf(const char *f, ...) { put("  says: "); put(f); }
static u64 map_memory(u64 at, u64 size, int prot, int flags, int fd, u64 from) { return (u64)isle_call(222, (long)at, (long)size, prot, flags, fd, (long)from); }
static void *kalloc_data(u64 n, __unused int how) { return (void *)map_memory(0, n, 3, 0x22, -1, 0); }
static void kfree_data(__unused void *p, __unused u64 n) { }
static void bzero(void *p, u64 n) { for (u64 i = 0; i < n; i += 8) *(volatile u64 *)((u64)p + i) = 0; }
void *memset(void *p, int c, unsigned long n) { for (unsigned long i = 0; i < n; i++) ((volatile char *)p)[i] = (char)c; return p; }
void *memcpy(void *p, const void *q, unsigned long n) { for (unsigned long i = 0; i < n; i++) ((volatile char *)p)[i] = ((const char *)q)[i]; return p; }
static int new_memory(u64 size) { int fd = (int)isle_call(279, (long)"isles", 0, 0, 0, 0, 0); isle_call(46, fd, (long)size, 0, 0, 0, 0); return fd; }
static struct object objects[80]; static unsigned object_count;
static int kernel_sees;                 /* the file behind the kernel's last mapping: its "physical page" */
static vm_object_t vm_object_allocate(u64 size, __unused int serial) { vm_object_t o = &objects[object_count++]; o->fd = new_memory(size); o->size = size; o->references = 1; return o; }
static void vm_object_reference(vm_object_t o) { o->references++; }
static void vm_object_deallocate(vm_object_t o) { o->references--; }
/* as XNU's: an object that may be copied and that another one holds too is exchanged for one of the mapping's own */
static vm_object_t kernel_object;
static kern_return_t vm_map_wire_kernel(__unused vm_map_t m, u64 a, u64 b, int p, __unused int t, __unused int u) {
	if (kernel_object->copy_strategy == MEMORY_OBJECT_COPY_SYMMETRIC && kernel_object->references > 1) {
		kernel_sees = new_memory(b - a); map_memory(a, b - a, p, 0x11, kernel_sees, 0);
	}
	return 0;
}
static void vm_map_remove(__unused vm_map_t m, __unused u64 a, __unused u64 b) { }
static vm_page_t vm_page_lookup(vm_object_t o, __unused u64 at) { static struct { int a, b; } p; p.b = o->fd; return (vm_page_t)&p; }
static kern_return_t vm_map_enter(vm_map_t m, vm_map_offset_t *at, u64 size, __unused u64 mask, vm_map_kernel_flags_t f, vm_object_t o, u64 from,
    __unused int copy, int prot, __unused int most, __unused int inherit) {
	if (f.anywhere) { kernel_object = o; kernel_sees = o->fd; *at = map_memory(0, size, prot, 1, o->fd, from); return (s64)*at < 0 && (s64)*at > -4096 ? 3 : 0; }
	if (fail_at-- == 0) return 3;
	for (u64 a = m->base + *at; a < m->base + *at + size; a += 4096) if (there(a)) return 3;       /* no space */
	mapped[mapped_count].from = m->base + *at; mapped[mapped_count++].to = m->base + *at + size;
	return map_memory(m->base + *at, size, prot, 0x11, o->fd, from) == m->base + *at ? 0 : 3;
}

/* the entry of a mapping: hakios marks it as one the check of signed pages passes by */
typedef struct entry { bool vme_resilient_codesign; } *vm_map_entry_t; static struct entry entries[256]; static int ilk, entry_locks; static bool entry_busy;
#define VM_MAP_ENTRY_NULL ((vm_map_entry_t)0)
static void vm_map_ilk_lock(__unused vm_map_t m) { ilk++; }
static void vm_map_ilk_unlock(__unused vm_map_t m) { ilk--; }
static vm_map_entry_t vm_map_lookup(vm_map_t m, u64 a) { for (unsigned i = 0; i < mapped_count; i++) if (m->base + a >= mapped[i].from && m->base + a < mapped[i].to) return &entries[i]; return 0; }
static bool vm_entry_try_lock_exclusive(__unused vm_map_entry_t e) { if (entry_busy) return false; entry_locks++; return true; }
static void vm_entry_unlock_exclusive(__unused vm_map_t m, __unused vm_map_entry_t e) { entry_locks--; }

#include "../kernel/a64emu_isles.c"

/* ---- the region: FILES files of code, data and links each, MB apart as the shared cache's ---- */
#define FILES 9
#define AT(r) ((r)->sr_base_address + (r)->sr_slide)
static struct region one = { 0x200000000UL, 0x60000000, 0x56b4000, false, true, false, CPU_TYPE_ARM64 };
static struct region two = { 0x300000000UL, 0x60000000, 0x0a1c000, false, true, false, CPU_TYPE_ARM64 };
static struct region three = { 0x400000000UL, 0x60000000, 0, false, true, false, CPU_TYPE_ARM64 };
static u64 code_at[FILES], code_size[FILES];
static void lay_out(vm_shared_region_t r, int fd, bool map) {
	static struct shared_file_mapping_slide_np m[FILES][3]; static struct _sr_file_mappings f[FILES]; u64 at = 0;
	for (int i = 0; i < FILES; i++) {
		u64 size = (u64)(100 + (i * 37) % 44) << 20;
		code_at[i] = at; code_size[i] = size;
		m[i][0].sms_address = AT(r) + at; m[i][0].sms_size = size - 1234; at += size + (i % 3 ? 0x300000 : 0x281000 + 0x3000);
		m[i][1].sms_address = AT(r) + at; m[i][1].sms_size = 0x204000; at += 0x204000 + (i & 1 ? 0x40000 : 0);     /* (a gap with no room) */
		m[i][2].sms_address = AT(r) + at; m[i][2].sms_size = 0x100000; at += 0x100000 + 0x2c0000;
		f[i].mappings_count = 3; f[i].mappings = m[i];
		if (map) for (int k = 0; k < 3; k++) {
			u64 a = m[i][k].sms_address, n = (m[i][k].sms_size + 16383) & ~16383UL;
			map_memory(a, n, 7, 0x4011, fd, a - AT(r)); mapped[mapped_count].from = a; mapped[mapped_count++].to = a + n;
		}
	}
	struct map space = { r->sr_base_address, 0 };
	hakios_isles_map(r, &space, FILES, f);
}
/* x0..x7 and the flags in, code called, x0..x7 and the flags its second instruction read out */
static u64 call(u64 *r, u64 code) {
	register u64 *x19_ __asm__("x19") = r; register u64 x20_ __asm__("x20") = code; register u64 x9_ __asm__("x9");
	__asm__ volatile("ldr x9, [x19, #64]\n msr nzcv, x9\n ldp x0, x1, [x19]\n ldp x2, x3, [x19, #16]\n ldp x4, x5, [x19, #32]\n ldp x6, x7, [x19, #48]\n"
	    "blr x20\n stp x0, x1, [x19]\n stp x2, x3, [x19, #16]\n stp x4, x5, [x19, #32]\n stp x6, x7, [x19, #48]\n" : "=r"(x9_) : "r"(x19_), "r"(x20_)
	    : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x30", "cc", "memory");
	return x9_;
}
static u32 some_instruction(void) {
	u64 p = rnd(); u32 i = (u32)((p & 1) << 31) | (u32)((p >> 1) & 0xe7);   /* (registers 0 to 7) */
	switch ((p >> 12) & 7) {
	case 0: return i | ((p >> 20) & 1 ? 0x5ac01800 : 0x5ac01c00);
	case 1: return i | 0x5ac02000;
	case 2: case 3: case 4: return i | 0x11c00000 | (u32)((p >> 20) & 0x3ff) << 10;
	default: return i | 0x1ac06000 | (u32)((p >> 20) & 3) << 10 | (u32)((p >> 24) & 7) << 16;
	}
}
static u64 bad;
static void wrong(const char *what, u64 at, u64 a, u64 b) { if (bad++ < 12) { put("WRONG: "); put(what); put(" at "); num(at, 16); put(": "); num(a, 16); put(" "); num(b, 16); put("\n"); } }
static void try_it(vm_shared_region_t r, u64 at, u32 instr, bool reads) {
	u64 g[9], w[9], flags = (rnd() & 15) << 28, got;
	for (int k = 0; k < 8; k++) g[k] = w[k] = value();
	g[8] = flags; w[instr & 31] = want(instr, w);
	got = call(g, AT(r) + at);
	for (int k = 0; k < 8; k++) if (g[k] != w[k]) { wrong("a register", at, g[k], w[k]); break; }
	if (reads && got != flags) wrong("the flags", at, got, flags);
}
/* the cache's header and its list of libraries: three of them hash their code, one only looks like it */
static u64 own_from[3], own_to[3];
static bool own(u64 at) { for (int i = 0; i < 3; i++) if (at >= own_from[i] && at < own_to[i]) return true; return false; }
static void list_libraries(void) {
	static const char *const names[] = { "/usr/lib/libobjc.A.dylib", "/usr/lib/system/libcorecrypto.dylib", "/usr/lib/system/libcorecryptic", "/usr/lib/system/libcorecrypto_noasm.dylib",
	    "/System/Library/Frameworks/AVeryLongNameOfAFrameworkThatHasNoEndInSight.framework/It", "/usr/lib/system/libcorecrypto_trace.dylib", "/usr/lib/libcorecrypt.dylib" };
	const int file[] = { 1, 2, 3, 5, 6, 8, 7 }; char *c = (char *)AT(&one); int k = 0;
	*(u64 *)(c + 0x88) = 0x2000; *(u64 *)(c + 0x90) = 7;
	for (int i = 0; i < 7; i++) {
		u64 *e = (u64 *)(c + 0x2000 + i * 32); u64 from = code_at[file[i]] + 0x700000; u32 size = 0x2000000 + (u32)i * 0x14c0; char *p = c + 0x3000 + i * 128;
		e[2] = one.sr_base_address + from; ((u32 *)e)[6] = size; ((u32 *)e)[7] = (u32)(p - c);
		for (int j = 0; (p[j] = names[i][j]) != 0; j++) { }
		if (i == 1 || i == 3 || i == 5) { own_from[k] = from; own_to[k++] = from + size; }
	}
}
#define PLACES 30000
int test_main(void) {
	static u64 place[PLACES]; static u32 instr[PLACES]; u64 left_alone = 0; int fd = new_memory(0x60000000UL);
	lay_out(&one, fd, true); lay_out(&two, fd, true);
	fail_at = 3; lay_out(&three, fd, false); fail_at = -1;
	if (!one.sr_hakios_isles || !two.sr_hakios_isles || three.sr_hakios_isles) wrong("the regions with islands", 0, one.sr_hakios_isles, two.sr_hakios_isles);
	num(isle_count, 10); put(" islands\n");
	{       /* the islands' mappings and no other are out of the check; one that could not be marked is not used */
		static struct region four = { 0x500000000UL, 0x60000000, 0, false, true, false, CPU_TYPE_ARM64 }; unsigned marked = 0;
		for (unsigned i = 0; i < mapped_count; i++) {
			bool isle = false;
			for (unsigned k = 0; k < isle_count; k++) isle |= mapped[i].from == AT(&one) + isles[k].at || mapped[i].from == AT(&two) + isles[k].at || mapped[i].from == AT(&three) + isles[k].at;
			if (isle != entries[i].vme_resilient_codesign) wrong("the mark on a mapping", mapped[i].from, isle, entries[i].vme_resilient_codesign);
			marked += entries[i].vme_resilient_codesign;
		}
		if (marked < 2 * isle_count) wrong("islands without the mark", 0, marked, isle_count);
		entry_busy = true; lay_out(&four, fd, false); entry_busy = false;
		if (four.sr_hakios_isles) wrong("a region used though not marked", 0, 0, 0);
		if (ilk != 0 || entry_locks != 0) wrong("a map lock is held", 0, (u64)ilk, (u64)entry_locks);
	}
	for (int i = 0; i < FILES; i++) for (u64 a = code_at[i]; a < code_at[i] + code_size[i]; a += 1 << 20) {
		s64 near = 1L << 40; for (unsigned k = 0; k < isle_count; k++) { s64 d = (s64)(isles[k].at - a); d = d < 0 ? -d : d; near = d < near ? d : near; }
		if (near > (120 << 20)) wrong("no island near", a, (u64)near, 0);
	}
	me.shared_region = &one;
	{       /* no list, or one without corecrypto: no code is changed; after some tries it is not asked for again */
		u64 at = code_at[1] + 0x40; volatile u32 *here = (u32 *)(AT(&one) + at); here[0] = 0x5ac02000;
		for (int i = 0; i < 12; i++) if (hakios_isles_put(AT(&one) + at, 0x5ac02000) || here[0] != 0x5ac02000) wrong("changed without the list", at, here[0], 0);
		if (isle_own_state != OWN_NONE) wrong("still asking for the list", 0, isle_own_state, 0);
		isle_own_state = OWN_UNKNOWN; isle_own_tries = 0; here[0] = 0; list_libraries();
		if (!isles_read_own(AT(&one), one.sr_base_address) || isle_own_count != 3) wrong("the libraries of the list", 0, isle_own_count, 3);
		for (unsigned i = 0; i < 3; i++) for (int e = 0; e < 4; e++) {  /* the first and last word of each, and the ones next to them */
			u64 a = (e < 2 ? own_from[i] : own_to[i]) - (e & 1 ? 0 : 4); bool in = e == 1 || e == 2;
			volatile u32 *w = (u32 *)(AT(&one) + a); u32 was = w[0]; w[0] = 0x5ac02000;
			if (hakios_isles_put(AT(&one) + a, 0x5ac02000) == in || (w[0] == 0x5ac02000) != in) wrong("the edge of a library", a, w[0], in);
			w[0] = was;
		}
	}
	unsigned kept = 0;
	for (unsigned n = 0; n < PLACES; n++) {
		int f = (int)(rnd() % FILES); u64 at = code_at[f] + (rnd() % (code_size[f] / 16 - 1024)) * 16; bool reads = rnd() & 1;
		volatile u32 *here = (u32 *)(AT(&one) + at); u32 w;
		if (*here != 0) { place[n] = 0; continue; }     /* (there already) */
		instr[n] = some_instruction(); place[n] = at;
		here[0] = instr[n]; here[1] = reads ? 0xd53b4209 : 0xd65f03c0; here[2] = 0xd65f03c0;    /* mrs x9, nzcv; ret */
		sync((void *)here, 16);
		me.shared_region = n & 1 ? &two : &one;         /* (whichever program traps first) */
		if (own(at)) {
			if (hakios_isles_put(AT(me.shared_region) + at, instr[n]) || here[0] != instr[n]) wrong("a library's own code changed", at, here[0], instr[n]);
			here[0] = 0; place[n] = 0; kept++; continue;
		}
		if (!hakios_isles_put(AT(me.shared_region) + at, instr[n])) { wrong("not done", at, instr[n], 0); continue; }
		w = here[0];
		if (w >> 26 != 5) wrong("no branch", at, w, 0);
		if (!hakios_isles_was(AT(me.shared_region) + at, &w) || w != instr[n]) wrong("not what was there", at, w, instr[n]);
		sync((void *)here, 16); sync((void *)(AT(&two) + at), 16);
		for (int k = 0; k < 3; k++) { try_it(&one, at, instr[n], reads); try_it(&two, at, instr[n], reads); }
	}
	if (kept < 1000) wrong("few places in the libraries left alone", 0, kept, 0);
	/* the pages come back from their file: the same branches again, and nothing new on the islands */
	u64 places = hakios_isles_stat[0], words = hakios_isles_stat[2];
	for (unsigned n = 0; n < PLACES; n += 3) if (place[n] != 0) {
		volatile u32 *here = (u32 *)(AT(&one) + place[n]); u32 was = here[0];
		here[0] = instr[n]; me.shared_region = &two;
		if (!hakios_isles_put(AT(&two) + place[n], instr[n]) || here[0] != was) wrong("another branch the second time", place[n], here[0], was);
		sync((void *)here, 16); try_it(&one, place[n], instr[n], false);
	}
	if (hakios_isles_stat[0] != places || hakios_isles_stat[2] != words) wrong("more on the islands", 0, places, words);
	/* a branch of the program's own, a place outside, a region without islands: hands off */
	u32 w = 0x14000001; u64 branch = AT(&one) + code_at[0] + 4;
	if (hakios_isles_was(branch, &w) || hakios_isles_put(0x1000, instr[0])) wrong("a place not ours", 0, 0, 0);
	me.shared_region = &three;
	if (hakios_isles_put(AT(&three) + code_at[1] + 0x80, instr[1])) wrong("a region without islands", 0, 0, 0);
	/* room only where a branch does not reach: left alone */
	me.shared_region = &one;
	{
		static u32 used[ISLES]; u64 at = code_at[4] + 0x80004; volatile u32 *here = (u32 *)(AT(&one) + at); unsigned far = 0;
		for (unsigned k = 0; k < isle_count; k++) {
			s64 d = (s64)(isles[k].at - at); used[k] = isles[k].used;
			if (d < (128L << 20) && d > -(128L << 20)) isles[k].used = ISLE_BYTES / 4; else far++;
		}
		here[0] = 0x5ac02000;
		if (far == 0 || hakios_isles_put(AT(&one) + at, 0x5ac02000) || here[0] != 0x5ac02000) wrong("a branch too far", at, here[0], far);
		here[0] = 0;
		for (unsigned k = 0; k < isle_count; k++) isles[k].used = used[k];
	}
	/* more in one spot than the islands near it have room for: the rest stays, and what was done still works */
	me.shared_region = &one;
	for (u64 k = 0; k < 90000; k++) {
		u64 at = code_at[4] + 0x100000 + k * 16 + 4; volatile u32 *here = (u32 *)(AT(&one) + at); u32 i = 0x5ac02000 | (u32)(k & 7) << 5 | (u32)((k >> 3) & 7);
		if (here[0] != 0 || here[1] != 0) continue;
		here[0] = i; here[1] = 0xd65f03c0;
		if (!hakios_isles_put(AT(&one) + at, i)) { left_alone++; if (here[0] != i) wrong("changed, though left alone", at, here[0], i); }
		else if (k % 16 == 0) { sync((void *)here, 16); try_it(&one, at, i, false); }
	}
	if (left_alone == 0) wrong("no end of room", 0, isle_site_count, 0);
	for (unsigned k = 0; k < isle_count; k++) if (isles[k].used > ISLE_BYTES / 4) wrong("an island too full", isles[k].at, isles[k].used, 0);
	for (unsigned n = 0; n < PLACES; n += 7) if (place[n] != 0) try_it(&two, place[n], instr[n], false);
	if (isles_lock != 0) wrong("the lock is held", 0, 0, 0);
	num(hakios_isles_stat[0], 10); put(" places, "); num(hakios_isles_stat[2], 10); put(" words, "); num(hakios_isles_stat[1], 10); put(" again, ");
	num(left_alone, 10); put(" left alone for want of room, "); num(bad, 10); put(" wrong\n");
	return bad != 0;
}
