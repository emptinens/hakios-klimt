/*
 * The instructions of FEAT_CSSC in the dyld shared cache, replaced where they stand.
 *
 * iOS 27's shared cache has 664 thousand of them and this processor none: each one executed was an undefined instruction
 * trap, 1550 million in the first 170 s of a boot, at a kernel entry each even with the vector doing them by itself
 * (a64emu_fast.h). Here one that trapped is overwritten with a branch to a few instructions that do the same
 * (a64emu_isle.h), and never traps again.
 *
 * Those stand in the gaps the cache leaves between its files' mappings, of which there is one within a branch's reach of
 * any code: ISLE_BYTES of each gap are an island, memory of ours that is mapped there, for reading and executing, in every
 * shared region that is made (hakios_isles_map). A region in which that cannot be done keeps its code as it is.
 *
 * The code's page is the file's own, seen by every process with the region: it is written through the kernel's view of
 * physical memory, with a compare and exchange that takes nothing but the very instruction that trapped. The page is not
 * marked as changed, so one that is thrown out comes back from the file with the instruction in it, traps, and gets
 * the branch again.
 *
 * Code that is hashed by its own library is left as it is (isles_see_own): corecrypto's, whose check at the start of iOS
 * ends in a panic when one word of it is another.
 *
 * boot-arg cssc_isles=0: off, everything as before.
 */
#include <mach/mach_types.h>
#include <mach/shared_region.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <machine/atomic.h>
#include <vm/pmap.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_entry_lock_internal.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_shared_region.h>
#include <vm/vm_shared_region_internal.h>
#include <arm/caches_internal.h>
#include <arm/misc_protos.h>
#include <arm64/a64emu_isle.h>

#define ISLE_BYTES      (256UL << 10)
#define ISLE_ALIGN      16384UL                         /* a page of the region's, whatever the kernel's is */
#define ISLES           64
#define ISLE_REACH      ((128LL << 20) - 65536)         /* a B's, less a little */
#define SITES           131072u                         /* places remembered; three quarters of them are used at most */
#define MAPPINGS        256

struct isle {
	uint64_t        at;             /* from the region's base, without the slide */
	uint32_t       *words;          /* the kernel's own mapping, written */
	uint32_t        used;           /* words */
	vm_object_t     object;
};
struct isle_site {
	uint32_t        place;          /* the instruction's, in words from the region's base, plus 1; 0: free */
	uint32_t        instr;          /* what stood there */
	uint32_t        where;          /* what stands in for it: the island << 16 | its word */
};

static TUNABLE(uint32_t, hakios_isles_on, "cssc_isles", 1);
static LCK_GRP_DECLARE(isles_grp, "hakios_isles");
static LCK_MTX_DECLARE(isles_lock, &isles_grp);         /* all of these */
static struct isle isles[ISLES];
static unsigned isle_count;
static struct isle_site *isle_sites;
static uint32_t isle_site_count;
uint64_t hakios_isles_stat[5];                          /* places, written again, words, places left as they are, branches written */
uint64_t hakios_isles_why[6];                           /* why left: enum isle_why */
uint32_t hakios_isles_last[2];                          /* the last one left: the instruction, its place (words from the base) */
enum isle_why { WHY_FORM, WHY_FULL, WHY_FAR, WHY_UNSEEN, WHY_PAGE, WHY_OTHER };

/*
 * The libraries whose code is not touched, from the cache's own list of its images: corecrypto compares its __TEXT with the
 * HMAC it was built with, and launchd panics when cc_fips_test says it is not the same (fetch91, the first boot in which
 * branches were written).
 */
#define OWN             8
#define OWN_TRIES       8
static struct { uint64_t from, to; } isle_own[OWN];     /* from the region's base */
static unsigned isle_own_count, isle_own_tries;
static enum { OWN_UNKNOWN, OWN_KNOWN, OWN_NONE } isle_own_state;
struct cache_image_text {                               /* dyld_cache_image_text_info */
	uint8_t         uuid[16];
	uint64_t        address;        /* without the slide */
	uint32_t        size;           /* of __TEXT */
	uint32_t        path;           /* from the cache's start */
};
#define CACHE_IMAGES_TEXT       0x88                    /* dyld_cache_header: imagesTextOffset, imagesTextCount */

void hakios_isles_map(vm_shared_region_t region, vm_map_t map, int count, struct _sr_file_mappings *files);
bool hakios_isles_put(uint64_t pc, uint32_t instr);
bool hakios_isles_was(uint64_t pc, uint32_t *instr);

/* one island: its memory, wired, and the kernel's mapping of it */
static bool
isle_make(struct isle *isle, uint64_t at)
{
	vm_map_kernel_flags_t flags = VM_MAP_KERNEL_FLAGS_ANYWHERE();
	vm_object_t object = vm_object_allocate(ISLE_BYTES, kernel_map->serial_id);
	vm_map_offset_t address = 0;

	if (object == VM_OBJECT_NULL) {
		return false;
	}
	/*
	 * One memory for all who map it. vm_map_wire_kernel() gives a mapping whose object may still be copied, and that
	 * somebody else holds too, an object of its own (vm_map_wire_stabilize_entry_object): the kernel wrote the islands
	 * into that one, the programs saw the first one, empty, and not one branch was ever written (fetch87 to fetch90).
	 */
	vm_object_lock(object);
	object->copy_strategy = MEMORY_OBJECT_COPY_NONE;
	VM_OBJECT_SET_TRUE_SHARE(object, TRUE);
	vm_object_unlock(object);
	flags.vmkf_no_copy_on_read = 1;
	flags.vmkf_range_id = KMEM_RANGE_ID_DATA_SHARED;
	if (vm_map_enter(kernel_map, &address, ISLE_BYTES, 0, flags, object, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
	    VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE) != KERN_SUCCESS) {
		vm_object_deallocate(object);
		return false;
	}
	vm_object_reference(object);                    /* (the mapping took the one it was made with; this one is ours) */
	if (vm_map_wire_kernel(kernel_map, address, address + ISLE_BYTES, VM_PROT_READ | VM_PROT_WRITE, VM_KERN_MEMORY_OSFMK,
	    FALSE) != KERN_SUCCESS) {
		vm_map_remove(kernel_map, address, address + ISLE_BYTES);
		vm_object_deallocate(object);
		return false;
	}
	bzero((void *)address, ISLE_BYTES);             /* (0 is an undefined instruction) */
	vm_object_lock(object);
	vm_page_t page = vm_page_lookup(object, 0);
	const bool same = page != VM_PAGE_NULL && VM_PAGE_GET_PHYS_PAGE(page) == pmap_find_phys(kernel_pmap, address);
	vm_object_unlock(object);
	if (!same) {
		printf("a64emu: islands: the kernel's mapping has another memory than the programs' will: none\n");
		return false;                           /* (left as it is, wired: once in a boot, and it cannot happen) */
	}
	isle->at = at;
	isle->words = (uint32_t *)address;
	isle->used = 0;
	isle->object = object;
	return true;
}

/* the islands, one at the end of each gap between the files' mappings that has room for it. The lock is held. */
static void
isles_make(vm_shared_region_t region, int count, struct _sr_file_mappings *files)
{
	const uint64_t base = region->sr_base_address + region->sr_slide;
	struct { uint64_t from, to; } *map = kalloc_data(MAPPINGS * sizeof(*map), Z_WAITOK);
	unsigned mappings = 0;

	isle_sites = kalloc_data(SITES * sizeof(*isle_sites), Z_WAITOK | Z_ZERO);
	if (map == NULL || isle_sites == NULL) {
		goto out;
	}
	for (int f = 0; f < count; f++) {
		for (uint32_t m = 0; m < files[f].mappings_count; m++) {
			const struct shared_file_mapping_slide_np *one = &files[f].mappings[m];

			if (mappings == MAPPINGS) {
				printf("a64emu: islands: too many mappings: none\n");
				goto out;
			}
			if (one->sms_address + one->sms_size <= base) {
				continue;               /* (one that is not slid, below the others) */
			}
			map[mappings].from = one->sms_address > base ? (one->sms_address - base) & ~(ISLE_ALIGN - 1) : 0;
			map[mappings++].to = (one->sms_address + one->sms_size - base + ISLE_ALIGN - 1) & ~(ISLE_ALIGN - 1);
		}
	}
	for (unsigned m = 0; m < mappings && isle_count < ISLES; m++) {
		uint64_t end = map[m].to, next = UINT64_MAX;

		for (unsigned n = 0; n < mappings; n++) {
			if (map[n].to > end) {
				next = MIN(next, MAX(map[n].from, end));
			}
		}
		if (next == UINT64_MAX || next - end < ISLE_BYTES + 2 * ISLE_ALIGN) {
			continue;
		}
		bool there = false;                     /* (two mappings may end at one place) */
		for (unsigned i = 0; i < isle_count; i++) {
			there |= isles[i].at == next - ISLE_ALIGN - ISLE_BYTES;
		}
		if (!there && isle_make(&isles[isle_count], next - ISLE_ALIGN - ISLE_BYTES)) {
			isle_count++;
		}
	}
	printf("a64emu: islands: %u of %lu KB in the gaps of %u mappings, slide %#x\n", isle_count, ISLE_BYTES >> 10, mappings,
	    region->sr_slide);
out:
	if (map != NULL) {
		kfree_data(map, MAPPINGS * sizeof(*map));
	}
}

/*
 * The mapping of an island in a shared region that nobody runs with yet: the check of signed pages passes it by, as it
 * does code made at run time. Checked, the islands (memory that is written to and run) cost each process that touched one
 * its CS_VALID, and with that its entitlements: backboardd was refused its touch screen (fetch88, fetch89), and a process
 * with CS_HARD did not get the page at all. vm_map_enter() takes the flag for this only for what is not run.
 */
static bool
isle_unchecked(vm_map_t map, vm_map_offset_t address)
{
	bool done = false;

	vm_map_ilk_lock(map);
	vm_map_entry_t entry = vm_map_lookup(map, address);
	if (entry != VM_MAP_ENTRY_NULL && vm_entry_try_lock_exclusive(entry)) {
		entry->vme_resilient_codesign = TRUE;
		vm_entry_unlock_exclusive(map, entry);
		done = true;
	}
	vm_map_ilk_unlock(map);
	return done;
}

/*
 * From vm_shared_region_map_file(): region's files are mapped into map and nobody runs with it yet. The first one's gaps
 * say where the islands are; every later one of the same cache has the same.
 */
void
hakios_isles_map(vm_shared_region_t region, vm_map_t map, int count, struct _sr_file_mappings *files)
{
	unsigned bad = 0;

	if (!hakios_isles_on || region->sr_driverkit || !region->sr_64bit || region->sr_cpu_type != CPU_TYPE_ARM64) {
		return;
	}
	lck_mtx_lock(&isles_lock);
	if (isle_count == 0 && isle_sites == NULL) {
		isles_make(region, count, files);
	}
	for (unsigned i = 0; i < isle_count; i++) {
		vm_map_offset_t address = isles[i].at + region->sr_slide;       /* (the map begins at the region's base) */
		vm_map_kernel_flags_t flags = VM_MAP_KERNEL_FLAGS_FIXED();
		kern_return_t kr;

		flags.vmkf_no_copy_on_read = 1;
		flags.vmf_permanent = true;
		vm_object_reference(isles[i].object);
		kr = vm_map_enter(map, &address, ISLE_BYTES, 0, flags, isles[i].object, 0, FALSE, VM_PROT_READ | VM_PROT_EXECUTE,
		    VM_PROT_READ | VM_PROT_EXECUTE, VM_INHERIT_DEFAULT);
		if (kr != KERN_SUCCESS) {
			vm_object_deallocate(isles[i].object);
			if (bad++ == 0) {
				printf("a64emu: islands: no room at %#llx in a shared region (%d)\n", (unsigned long long)isles[i].at, kr);
			}
		} else if (!isle_unchecked(map, address)) {
			if (bad++ == 0) {
				printf("a64emu: islands: the one at %#llx stays under the check of signed pages: not used\n",
				    (unsigned long long)isles[i].at);
			}
		}
	}
	region->sr_hakios_isles = isle_count != 0 && bad == 0;
	if (isle_count != 0) {
		printf("a64emu: islands: a shared region %s them (slide %#x)\n", bad == 0 ? "has" : "is WITHOUT", region->sr_slide);
	}
	lck_mtx_unlock(&isles_lock);
}

/* the caller's shared region with islands that pc is in, and pc's place in it */
static vm_shared_region_t
isle_region(uint64_t pc, uint64_t *start)
{
	vm_shared_region_t region = current_task()->shared_region;

	if (region == NULL || !region->sr_hakios_isles) {
		return NULL;
	}
	*start = region->sr_base_address + region->sr_slide;
	return pc >= *start && pc - *start < region->sr_size ? region : NULL;
}

/* the place's entry, or the free one where it would go. The lock is held. */
static struct isle_site *
isle_find(uint64_t offset)
{
	const uint32_t place = (uint32_t)(offset >> 2) + 1;
	uint32_t i = (uint32_t)((place * 0x9e3779b97f4a7c15ULL) >> 40) & (SITES - 1);

	while (isle_sites[i].place != 0 && isle_sites[i].place != place) {
		i = (i + 1) & (SITES - 1);
	}
	return &isle_sites[i];
}

static bool
isle_read(__unused void *context, uint64_t pc, uint32_t *instr)
{
	return copyin((user_addr_t)pc, instr, sizeof(*instr)) == 0;
}

/* the list read, in the caller's memory: false when it cannot be, or has no corecrypto. The lock is held. */
static bool
isles_read_own(uint64_t start, uint64_t base)
{
	static const char name[] = "/libcorecrypto";
	uint64_t list[2];

	isle_own_count = 0;
	if (copyin((user_addr_t)(start + CACHE_IMAGES_TEXT), list, sizeof(list)) != 0 || list[0] == 0 || list[0] >= (1ULL << 32) ||
	    list[1] == 0 || list[1] > 65536) {
		return false;
	}
	for (uint64_t i = 0; i < list[1]; i++) {
		struct cache_image_text image;
		char path[64];

		if (copyin((user_addr_t)(start + list[0] + i * sizeof(image)), &image, sizeof(image)) != 0 ||
		    copyin((user_addr_t)(start + image.path), path, sizeof(path)) != 0) {
			return false;
		}
		unsigned at = 0, same = 0;
		while (at + sizeof(name) - 1 <= sizeof(path) && path[at] != 0 && same != sizeof(name) - 1) {
			for (same = 0; same < sizeof(name) - 1 && path[at + same] == name[same]; same++) {
			}
			at++;
		}
		if (same != sizeof(name) - 1) {
			continue;
		}
		if (isle_own_count == OWN || image.address < base || image.size == 0) {
			return false;
		}
		isle_own[isle_own_count].from = image.address - base;
		isle_own[isle_own_count++].to = image.address - base + image.size;
	}
	return isle_own_count != 0;
}

/* may the code at offset be written to? Not before it is known which may not. The lock is held. */
static bool
isle_free(vm_shared_region_t region, uint64_t start, uint64_t offset)
{
	if (isle_own_state == OWN_UNKNOWN) {
		if (isles_read_own(start, region->sr_base_address)) {
			isle_own_state = OWN_KNOWN;
			printf("a64emu: islands: %u libraries that hash their own code are left as they are\n", isle_own_count);
		} else if (++isle_own_tries == OWN_TRIES) {
			isle_own_state = OWN_NONE;
			printf("a64emu: islands: the cache's list of libraries cannot be read: no code is changed\n");
		}
	}
	if (isle_own_state != OWN_KNOWN) {
		return false;
	}
	for (unsigned i = 0; i < isle_own_count; i++) {
		if (offset >= isle_own[i].from && offset < isle_own[i].to) {
			return false;
		}
	}
	return true;
}

static uint32_t
isle_branch(uint64_t from, uint64_t to)
{
	return 0x14000000U | ((uint32_t)((int64_t)(to - from) >> 2) & 0x3ffffffU);
}

/* what stands in for instr at offset, made and put on the nearest island with room. The lock is held. */
static bool
isle_place(struct isle_site *site, uint64_t offset, uint32_t instr, bool dead)
{
	uint32_t words[A64EMU_ISLE_WORDS + 1];
	unsigned count = isle_build(instr, dead, words), best = ISLES;
	int64_t nearest = ISLE_REACH;

	if (count == 0 || isle_site_count >= SITES / 4 * 3) {
		hakios_isles_why[count == 0 ? WHY_FORM : WHY_FULL]++;
		return false;
	}
	for (unsigned i = 0; i < isle_count; i++) {
		int64_t away = (int64_t)(isles[i].at + isles[i].used * 4 - offset);

		away = away < 0 ? -away : away;
		if (isles[i].used + count + 1 <= ISLE_BYTES / 4 && away < nearest) {
			nearest = away;
			best = i;
		}
	}
	if (best == ISLES) {
		hakios_isles_why[WHY_FAR]++;
		return false;
	}
	struct isle *isle = &isles[best];
	uint32_t *to = isle->words + isle->used;

	words[count] = isle_branch(isle->at + (isle->used + count) * 4, offset + 4);
	for (unsigned k = 0; k <= count; k++) {
		to[k] = words[k];
	}
	InvalidatePoU_IcacheRegion((vm_offset_t)to, (count + 1) * 4);
	site->instr = instr;
	site->where = best << 16 | isle->used;
	site->place = (uint32_t)(offset >> 2) + 1;
	isle->used += count + 1;
	isle_site_count++;
	hakios_isles_stat[0]++;
	hakios_isles_stat[2] += count + 1;
	return true;
}

/* the instruction at pc, in the page of the caller's memory that holds it, exchanged */
static bool
isle_exchange(uint64_t pc, uint32_t instr, uint32_t branch)
{
	bool done = false, seen = false;

	disable_preemption();
	pmap_paddr_t physical = pmap_find_pa(vm_map_pmap(current_map()), pc);
	if (physical != 0 && isphysmem(physical)) {
		uint32_t *word = (uint32_t *)phystokv(physical);

		/* (should the page have become another one meanwhile, it does not have this instruction at this place) */
		seen = mmu_kvtop_wpreflight((vm_offset_t)word) != 0;
		if (seen && os_atomic_cmpxchg(word, instr, branch, release)) {
			InvalidatePoU_IcacheRegion((vm_offset_t)word, sizeof(*word));
			done = true;
		}
	}
	enable_preemption();
	if (!done) {
		hakios_isles_why[seen ? WHY_OTHER : WHY_PAGE]++;        /* (the lock is held) */
	}
	return done;
}

/*
 * From hakios_a64emu(), which has just done instr, of the shared region, for the caller: from now on it is done without
 * the kernel. False when it stays as it is.
 */
bool
hakios_isles_put(uint64_t pc, uint32_t instr)
{
	unsigned left = A64EMU_ISLE_LOOK;
	uint64_t start;
	bool done = false;

	vm_shared_region_t region = isle_region(pc, &start);
	if (region == NULL) {
		return false;
	}
	const uint64_t offset = pc - start;
	lck_mtx_lock(&isles_lock);
	const bool free = isle_free(region, start, offset);
	lck_mtx_unlock(&isles_lock);
	if (!free) {
		return false;
	}
	const bool dead = isle_flags_dead(isle_read, NULL, pc, 2, &left);

	lck_mtx_lock(&isles_lock);
	struct isle_site *site = isle_find(offset);
	const bool known = site->place != 0;

	if (known ? site->instr == instr : isle_place(site, offset, instr, dead)) {
		const struct isle *isle = &isles[site->where >> 16];
		const uint64_t to = isle->at + (site->where & 0xffffU) * 4;
		uint32_t first = 0;

		/* (the branch goes nowhere the caller cannot follow it) */
		if (copyin((user_addr_t)(start + to), &first, sizeof(first)) == 0 && first == isle->words[site->where & 0xffffU]) {
			done = isle_exchange(pc, instr, isle_branch(offset, to));
		} else {
			hakios_isles_why[WHY_UNSEEN]++;
		}
		hakios_isles_stat[1] += known && done;
		hakios_isles_stat[4] += done;
	}
	if (!done) {
		hakios_isles_stat[3]++;
		hakios_isles_last[0] = instr;
		hakios_isles_last[1] = (uint32_t)(offset >> 2);
	}
	lck_mtx_unlock(&isles_lock);
	return done;
}

/* An undefined instruction trap at pc, where a branch of ours is by now: another processor put it there meanwhile. What stood there. */
bool
hakios_isles_was(uint64_t pc, uint32_t *instr)
{
	uint64_t start;
	bool found = false;

	if ((*instr & 0xfc000000U) != 0x14000000U || isle_region(pc, &start) == NULL) {
		return false;
	}
	lck_mtx_lock(&isles_lock);
	const struct isle_site *site = isle_find(pc - start);
	if (site->place != 0) {
		*instr = site->instr;
		found = true;
	}
	lck_mtx_unlock(&isles_lock);
	return found;
}
