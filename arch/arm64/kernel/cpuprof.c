/*
 * Where a program spends its CPU time, for a phone that has no profiler: boot-args
 *
 *   cpuprof=NAME[,NAME]        the programs, by the names cputop= shows (up to PROF_NAMES)
 *   cpuprof_at=S               from so many seconds after boot (45)
 *   cpuprof_s=S                for so long, then what was seen is said (52)
 *   cpuprof_n=N                so many times (2)
 *   cpuprof_us=US              a look every so often (2000)
 *
 * A thread of ours wakes that often and interrupts each processor that is running something. There the interrupted
 * thread's registers are what it was doing at that moment (those of a thread that is looked at from another processor are
 * only from when it last came into the kernel). When it is one of the programs' threads its pc and the return addresses up
 * its stack are kept; the stack is read through the translation the processor has, so nothing is paged in and no lock taken.
 *
 * (prof.c, boot-arg hakios_prof=, looks the same way at one program and says its commonest pcs, without who called them.)
 *
 * Said at the end, for each program: the places with the most time (self), the places that had something else running below
 * them (under: each at most once a sample), the kernel's own, and some whole stacks. Addresses are as they were, words are
 * hexadecimal; tools/cpuprof.py makes names of them.
 */
#include <mach/mach_types.h>
#include <mach/mach_vm.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_routines.h>
#include <arm64/proc_reg.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/qsort.h>
#include <kern/startup.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <machine/atomic.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <vm/pmap.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_shared_region.h>
#include <vm/vm_shared_region_xnu.h>

#define PROF_NAMES      4
#define PROF_FRAMES     26
#define PROF_SAMPLES    60000u
#define PROF_SELF       360             /* places said of each kind */
#define PROF_UNDER      420
#define PROF_KERNEL     90
#define PROF_STACKS     110
#define PROF_SELF_SHIFT 4               /* a self place is 16 bytes of code */

struct prof_sample {
	uint32_t        kernel;         /* its pc from the kernel's start, when it was in the kernel; or 0 */
	uint16_t        thread;         /* low bits of its number */
	uint8_t         which, depth;
	uint32_t        at[PROF_FRAMES];        /* pc, lr, and up the stack: addresses >> 2 */
};
struct prof_place {
	uint32_t        at, count;
};

extern void loader_log_line(const char *line);
extern queue_head_t tasks;
extern lck_mtx_t tasks_threads_lock;

static char prof_names[PROF_NAMES][32];
static task_t prof_task[PROF_NAMES];            /* compared with only, never followed: one that has ended matches nobody */
static struct prof_sample *prof_samples;
static struct prof_place *prof_places;
static uint32_t prof_count, prof_lost;
static uint32_t prof_pending[MAX_CPUS];
static uint32_t prof_at = 45, prof_seconds = 52, prof_times = 2, prof_us = 2000;

#define PROF_PLACES     (PROF_SAMPLES * 4)

/* sixteen bytes of the interrupted program's stack, if they are there */
static bool
prof_read(uint64_t address, uint64_t frame[2])
{
	if (address < 0x100000000ULL || address >= 0x400000000000ULL || (address & 15) != 0) {
		return false;                   /* (aligned to 16, so on one page) */
	}
	const uint64_t physical = mmu_uvtop(address);
	if (physical == 0 || !isphysmem(physical)) {
		return false;
	}
	const uint64_t *from = (const uint64_t *)phystokv(physical);
	frame[0] = from[0];
	frame[1] = from[1];
	return true;
}

/* on each processor, from the interrupt: what it was doing */
static void
prof_look(void *pending)
{
	const thread_t thread = current_thread();
	const task_t task = get_threadtask(thread);
	const struct arm_saved_state *was = getCpuDatap()->cpu_int_state;
	const struct arm_saved_state *user;
	unsigned which = 0;

	while (which < PROF_NAMES && (prof_task[which] == TASK_NULL || prof_task[which] != task)) {
		which++;
	}
	if (which == PROF_NAMES || was == NULL || (user = get_user_regs(thread)) == NULL || !is_saved_state64(user)) {
		goto out;
	}
	const uint32_t n = os_atomic_inc_orig(&prof_count, relaxed);
	if (n >= PROF_SAMPLES) {
		os_atomic_store(&prof_count, PROF_SAMPLES, relaxed);
		os_atomic_inc(&prof_lost, relaxed);
		goto out;
	}
	struct prof_sample *one = &prof_samples[n];
	uint64_t frame[2], fp = get_saved_state_fp(user);

	one->kernel = PSR64_IS_USER(get_saved_state_cpsr(was)) ? 0 :
	    (uint32_t)(VM_KERNEL_UNSLIDE(get_saved_state_pc(was)) - 0xfffffff007004000ULL);
	one->thread = (uint16_t)thread_tid(thread);
	one->which = (uint8_t)which;
	one->at[0] = (uint32_t)(get_saved_state_pc(user) >> 2);
	one->at[1] = (uint32_t)((get_saved_state_lr(user) & 0xffffffffffULL) >> 2);
	unsigned depth = 2;
	while (depth < PROF_FRAMES && prof_read(fp, frame)) {
		one->at[depth++] = (uint32_t)((frame[1] & 0xffffffffffULL) >> 2);
		if (frame[0] <= fp) {
			break;
		}
		fp = frame[0];
	}
	one->depth = (uint8_t)depth;
out:
	os_atomic_store((uint32_t *)pending, 0, release);
}

static int
prof_by_place(const void *a, const void *b)
{
	const uint32_t x = ((const struct prof_place *)a)->at, y = ((const struct prof_place *)b)->at;
	return x < y ? -1 : x > y;
}
static int
prof_by_count(const void *a, const void *b)
{
	const uint32_t x = ((const struct prof_place *)a)->count, y = ((const struct prof_place *)b)->count;
	return x > y ? -1 : x < y;
}

/* the n places in prof_places (each once for every time it was seen) counted, and the most frequent ones said */
static void
prof_say(const char *kind, uint32_t n, unsigned most)
{
	
	char line[200];
	uint32_t places = 0;
	int at = 0;

	qsort(prof_places, n, sizeof(*prof_places), prof_by_place);
	for (uint32_t i = 0; i < n; i++) {
		if (places != 0 && prof_places[places - 1].at == prof_places[i].at) {
			prof_places[places - 1].count++;
		} else {
			prof_places[places].at = prof_places[i].at;
			prof_places[places++].count = 1;
		}
	}
	qsort(prof_places, places, sizeof(*prof_places), prof_by_count);
	for (uint32_t i = 0; i < places && i < most; i++) {
		if (at == 0) {
			at = snprintf(line, sizeof(line), "cpuprof: %s", kind);
		}
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %x*%u", prof_places[i].at, prof_places[i].count);
		if (at > 170 || i + 1 == places || i + 1 == most) {
			snprintf(line + at, sizeof(line) - (size_t)at, "\n");
			loader_log_line(line);
			at = 0;
		}
	}
}

static void
prof_report(unsigned which, uint32_t samples, uint32_t looks)
{
	uint32_t mine = 0, kernel = 0, n = 0, said = 0;
	char line[300];

	for (uint32_t i = 0; i < samples; i++) {
		mine += prof_samples[i].which == which;
		kernel += prof_samples[i].which == which && prof_samples[i].kernel != 0;
	}
	snprintf(line, sizeof(line), "cpuprof: %s: %u samples, %u of them in the kernel, in %u looks of %u us; %u lost\n",
	    prof_names[which], mine, kernel, looks, prof_us, prof_lost);
	loader_log_line(line);
	if (mine == 0) {
		return;
	}
	for (uint32_t i = 0; i < samples; i++) {
		if (prof_samples[i].which == which && prof_samples[i].kernel == 0) {
			prof_places[n++].at = prof_samples[i].at[0] >> (PROF_SELF_SHIFT - 2);
		}
	}
	prof_say("self", n, PROF_SELF);
	n = 0;
	for (uint32_t i = 0; i < samples; i++) {
		const struct prof_sample *one = &prof_samples[i];

		for (unsigned k = 2; one->which == which && k < one->depth && n < PROF_PLACES; k++) {
			unsigned before = 2;

			while (before < k && one->at[before] != one->at[k]) {
				before++;
			}
			if (before == k) {
				prof_places[n++].at = one->at[k];
			}
		}
	}
	prof_say("under", n, PROF_UNDER);
	n = 0;
	for (uint32_t i = 0; i < samples; i++) {
		if (prof_samples[i].which == which && prof_samples[i].kernel != 0) {
			prof_places[n++].at = prof_samples[i].kernel >> 4;
		}
	}
	prof_say("kernel", n, PROF_KERNEL);
	for (uint32_t i = 0, k = 0; i < samples && said < PROF_STACKS; i++) {
		const struct prof_sample *one = &prof_samples[i];

		if (one->which != which || k++ % (mine / PROF_STACKS + 1) != 0) {
			continue;
		}
		int at = snprintf(line, sizeof(line), "cpuprof: stack %x %x:", one->thread, one->kernel);
		for (unsigned f = 0; f < one->depth && at < (int)sizeof(line) - 12; f++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %x", one->at[f]);
		}
		snprintf(line + at, sizeof(line) - (size_t)at, "\n");
		loader_log_line(line);
		said++;
	}
}

/* the programs' tasks by name, and, when said, where their code is: the shared cache's slide and what else is executable */
static void
prof_find(bool say)
{
	extern kern_return_t mach_vm_region(vm_map_t, mach_vm_offset_t *, mach_vm_size_t *, vm_region_flavor_t, vm_region_info_t,
	    mach_msg_type_number_t *, mach_port_t *);
	task_t task, found[PROF_NAMES] = { TASK_NULL };

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, task, task_t, tasks) {
		struct proc *proc = get_bsdtask_info(task);

		for (unsigned i = 0; proc != NULL && i < PROF_NAMES; i++) {
			if (prof_names[i][0] != 0 && strncmp(proc_best_name(proc), prof_names[i], 31) == 0 && found[i] == TASK_NULL) {
				found[i] = task;
				if (say) {
					task_reference(task);
				}
			}
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	for (unsigned i = 0; i < PROF_NAMES; i++) {
		prof_task[i] = found[i];
		if (!say || found[i] == TASK_NULL) {
			continue;
		}
		vm_shared_region_t region = vm_shared_region_get(found[i]);
		vm_map_t map = get_task_map_reference(found[i]);
		char line[200];

		snprintf(line, sizeof(line), "cpuprof: %s: shared cache slide %#x, kernel text from 0xfffffff007004000\n", prof_names[i],
		    region != NULL ? region->sr_slide : 0);
		loader_log_line(line);
		if (region != NULL) {
			vm_shared_region_deallocate(region);
		}
		if (map != VM_MAP_NULL) {
			mach_vm_offset_t at = 0x100000000ULL;
			mach_vm_size_t size = 0;

			for (unsigned k = 0; k < 4000 && at < SHARED_REGION_BASE_ARM64; k++, at += size) {
				vm_region_basic_info_data_64_t info;
				mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
				mach_port_t name = MACH_PORT_NULL;

				if (mach_vm_region(map, &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &name) !=
				    KERN_SUCCESS || at >= SHARED_REGION_BASE_ARM64) {
					break;
				}
				if (info.protection & VM_PROT_EXECUTE) {
					snprintf(line, sizeof(line), "cpuprof: %s: code at %#llx, %#llx bytes\n", prof_names[i],
					    (unsigned long long)at, (unsigned long long)size);
					loader_log_line(line);
				}
			}
			vm_map_deallocate(map);
		}
		task_deallocate(found[i]);
	}
}

static void
prof_thread(__unused void *arg, __unused wait_result_t w)
{
	const int cpus = ml_get_max_cpu_number() + 1;

	delay_for_interval(prof_at * 1000, NSEC_PER_MSEC);
	prof_samples = kalloc_data(PROF_SAMPLES * sizeof(*prof_samples), Z_WAITOK | Z_ZERO);
	prof_places = kalloc_data(PROF_PLACES * sizeof(*prof_places), Z_WAITOK | Z_ZERO);
	if (prof_samples == NULL || prof_places == NULL) {
		loader_log_line("cpuprof: no memory for the samples\n");
		return;
	}
	for (uint32_t time = 0; time < prof_times; time++) {
		uint64_t end;
		uint32_t looks = 0;

		os_atomic_store(&prof_count, 0, relaxed);
		prof_lost = 0;
		clock_interval_to_deadline(prof_seconds, NSEC_PER_SEC, &end);
		for (; mach_absolute_time() < end; looks++) {
			if (looks % 256 == 0) {
				prof_find(false);       /* (they may have started, or started again) */
			}
			for (int cpu = 0; cpu < cpus && cpu < MAX_CPUS; cpu++) {
				const processor_t processor = cpu_to_processor(cpu);

				/* (one that has not answered the last time is not asked again: nothing here waits for another processor) */
				if (processor == PROCESSOR_NULL || processor->state != PROCESSOR_RUNNING || cpu == cpu_number() ||
				    !os_atomic_cmpxchg(&prof_pending[cpu], 0, 1, acquire)) {
					continue;
				}
				if (cpu_xcall(cpu, prof_look, &prof_pending[cpu]) != KERN_SUCCESS) {
					os_atomic_store(&prof_pending[cpu], 0, release);
				}
			}
			delay_for_interval(prof_us, NSEC_PER_USEC);
		}
		delay_for_interval(20, NSEC_PER_MSEC);  /* (the last ones to answer) */
		const uint32_t samples = MIN(os_atomic_load(&prof_count, relaxed), PROF_SAMPLES);

		prof_find(true);
		for (unsigned i = 0; i < PROF_NAMES; i++) {
			if (prof_names[i][0] != 0) {
				prof_report(i, samples, looks);
			}
		}
	}
	for (unsigned i = 0; i < PROF_NAMES; i++) {
		prof_task[i] = TASK_NULL;       /* (a processor that answers late finds nobody to look at, and writes nothing) */
	}
	delay_for_interval(200, NSEC_PER_MSEC);
	kfree_data(prof_samples, PROF_SAMPLES * sizeof(*prof_samples));
	kfree_data(prof_places, PROF_PLACES * sizeof(*prof_places));
}

static void
prof_init(void)
{
	char names[PROF_NAMES * 32] = "";
	thread_t thread;

	if (!PE_parse_boot_argn("cpuprof", names, sizeof(names)) || names[0] == 0) {
		return;
	}
	PE_parse_boot_argn("cpuprof_at", &prof_at, sizeof(prof_at));
	PE_parse_boot_argn("cpuprof_s", &prof_seconds, sizeof(prof_seconds));
	PE_parse_boot_argn("cpuprof_n", &prof_times, sizeof(prof_times));
	PE_parse_boot_argn("cpuprof_us", &prof_us, sizeof(prof_us));
	prof_us = MAX(prof_us, 500);
	prof_at = MIN(prof_at, 3600);
	for (unsigned i = 0, k = 0, n = 0; names[k] != 0 && i < PROF_NAMES; k++) {
		if (names[k] == ',') {
			i++;
			n = 0;
		} else if (n < sizeof(prof_names[0]) - 1) {
			prof_names[i][n++] = names[k];
		}
	}
	if (kernel_thread_start_priority(prof_thread, NULL, MAXPRI_KERNEL - 1, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, prof_init);
