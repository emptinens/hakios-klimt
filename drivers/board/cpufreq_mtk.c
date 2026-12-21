/*
 * The clock speed of the MediaTek CPU clusters (klimt, MT6991): the mediatek cpufreq-hw blocks of phone.dts (one per cluster,
 * at 0x0c2c0f20 (cpu0-3), 0x0c2c1040 (cpu4-6) and 0x0c2c1160 (cpu7), 0x120 bytes each) and, where the stock driver uses it, FDVFS.
 *
 *   cpu_opp=0      nothing is written (default: on)
 *
 * Block layout (as Linux's cpufreq-hw): a table of up to 32 rows from +0x0, a word each, the frequency in MHz in [11:0]; the
 * enable at +0x84 (1: the hardware is in charge of the clock); the row wanted at +0x88 (perf_state; written only without FDVFS:
 * with it, it had no effect on the clock); the state at +0x8c (hw_state & 3 == 3: the clock is in charge). A block is written
 * only when its first row is its cluster's top frequency (within 1 MHz) and the table never rises.
 *
 * FDVFS (the stock mediatek-cpufreq-hw.ko, disassembled): when the magic word at 0x0c2c2034 reads 0xABCD0001, each cpu's
 * target word at 0x0c220400 + 4 * cpu (cpu = its physical number, 0..7) takes ceil(target_kHz / 26000). The word at 0x0c220420
 * is the CCI's target: it is never written here.
 *
 * Measurement: the actual clock of every processor that is up, by a chain of dependent adds (one per cycle), each on its own
 * core (hakios_bind_core in osfmk/arm64/psci_smp.c): before the change, ~50 ms after it, and again at 30 s and 60 s (for
 * throttling). Bounded throughout: no loop waits on the hardware longer than its count.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "board.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern processor_t thread_bind(processor_t processor);
extern int hakios_bind_core(unsigned n);                /* osfmk/arm64/psci_smp.c: the n-th processor that is up, bound to */
extern void hakios_lvts_read(uint32_t *cpu_raw, uint32_t *gpu_raw, uint32_t *soc_raw);

#define CPUFREQ_MTK_BLOCK_PA    0x0c2c0000ULL   /* the three blocks lie in this 8 KB */
#define CPUFREQ_MTK_BLOCK_SIZE  0x2000U
#define CPUFREQ_MTK_ROWS        32U
#define CPUFREQ_MTK_LUT         0x00U
#define CPUFREQ_MTK_ENABLE      0x84U
#define CPUFREQ_MTK_PERF        0x88U
#define CPUFREQ_MTK_HW          0x8cU
#define CPUFREQ_MTK_DOMAINS     3U
#define CPUFREQ_MTK_CPUS        8U
#define CPUFREQ_MTK_FDVFS_PA    0x0c220000ULL   /* page of the per-cpu targets at +0x400 (8 words); +0x420 is the CCI's, not written */
#define CPUFREQ_MTK_FDVFS_OFF   0x400U
#define CPUFREQ_MTK_FDVFS_MAGIC_PA 0x0c2c2000ULL   /* the magic word at +0x34 */
#define CPUFREQ_MTK_FDVFS_MAGIC 0xABCD0001U
#define CPUFREQ_MTK_HW_WAIT_MS  50U
#define CPUFREQ_MTK_SETTLE_US   50000U
#define CPUFREQ_MTK_LATER_US    30000000U
#define CPUFREQ_MTK_CHAIN_ADDS  200000U
#define CPUFREQ_MTK_RUNS        3U
#define CPUFREQ_MTK_GOV_MS      100U

struct cpufreq_mtk_domain {
	uint32_t phys;          /* the block */
	uint32_t top_mhz;       /* its cluster's highest frequency: the table's first row must be it */
	uint32_t target_mhz;    /* current requested frequency */
};

static struct cpufreq_mtk_domain domains[CPUFREQ_MTK_DOMAINS] = {
	{ 0x0c2c0f20, 2400, 2400 },     /* cpu0-3 (A720) */
	{ 0x0c2c1040, 3300, 3200 },     /* cpu4-6 (X4) */
	{ 0x0c2c1160, 3730, 3600 },     /* cpu7   (X925) */
};

static const uint32_t cpu_tier_mhz[4][CPUFREQ_MTK_DOMAINS] = {
	{ 2400, 3200, 3600 }, /* Cool */
	{ 2200, 3000, 3300 }, /* Warm */
	{ 2000, 2600, 2900 }, /* Hot */
	{ 1500, 1900, 2100 }, /* Critical */
};

struct cpufreq_mtk_state {
	vm_offset_t reg;                        /* the block, mapped */
	bool usable;                            /* the table is the known one */
	uint32_t n;                             /* its rows */
	uint32_t mhz[CPUFREQ_MTK_ROWS];
};

/* the cluster (index into domains[]) of a physical cpu number */
static unsigned
cluster_of(unsigned cpu)
{
	return cpu < 4 ? 0 : (cpu < 7 ? 1 : 2);
}

/* Logical CPU index in XNU when Core 3 is reserved by the bootloader (cpus=7): 0..2=A720, 3..5=X4, 6=X925 */
static unsigned
logical_cluster_of(unsigned cpu, bool seven_cpus)
{
	if (!seven_cpus) {
		return cluster_of(cpu);
	}
	return cpu < 3 ? 0 : (cpu < 6 ? 1 : 2);
}

/* the table of a block: read, logged, and whether it is the known one */
static void
table_read(struct cpufreq_mtk_state *st, const struct cpufreq_mtk_domain *d, unsigned index)
{
	char line[320];
	unsigned len = 0;

	st->n = 0;
	for (uint32_t i = 0; i < CPUFREQ_MTK_ROWS; i++) {
		uint32_t mhz = rd(st->reg + CPUFREQ_MTK_LUT + 4U * i) & 0xfffU;

		if (mhz == 0U) {
			break;
		}
		st->mhz[st->n++] = mhz;
	}
	st->usable = st->n != 0U && st->mhz[0] + 1U >= d->top_mhz && st->mhz[0] <= d->top_mhz + 1U;
	for (uint32_t i = 1; i < st->n; i++) {
		if (st->mhz[i] > st->mhz[i - 1]) {
			st->usable = false;
		}
	}
	for (uint32_t i = 0; i < st->n && len < sizeof(line) - 16U; i++) {
		len += (unsigned)snprintf(line + len, sizeof(line) - len, "%s%u", i ? " " : "", st->mhz[i]);
	}
	hakios_say("mtk cpufreq: domain %u enable=%u perf_state=%u hw_state=%#x table(%u)%s: %s\n", index,
	    rd(st->reg + CPUFREQ_MTK_ENABLE) & 1U, rd(st->reg + CPUFREQ_MTK_PERF), rd(st->reg + CPUFREQ_MTK_HW), st->n,
	    st->usable ? "" : " not the known one, left alone", line);
}

/* A dependent chain of CPUFREQ_MTK_CHAIN_ADDS adds on the bound core: its time in ns */
static uint64_t
chain_ns(void)
{
	uint64_t t0, t1, ns = 0;
	uint64_t x = 0;

	t0 = mach_absolute_time();
	for (unsigned i = 0; i < CPUFREQ_MTK_CHAIN_ADDS / 1000U; i++) {
		__asm__ volatile(".rept 1000\n\tadd %0, %0, #1\n\t.endr" : "+r"(x));
	}
	t1 = mach_absolute_time();
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	return ns;
}

/* The clock of the core the thread is bound to, in MHz: the mean of the runs (0 if none could be timed) */
static uint32_t
core_mhz(void)
{
	uint64_t sum = 0;
	uint32_t runs = 0;

	for (unsigned i = 0; i < CPUFREQ_MTK_RUNS; i++) {
		uint64_t ns = chain_ns();

		if (ns != 0) {
			sum += (uint64_t)CPUFREQ_MTK_CHAIN_ADDS * 1000ULL / ns;     /* adds per microsecond: MHz */
			runs++;
		}
	}
	return runs != 0U ? (uint32_t)(sum / runs) : 0U;
}

/* The clock of every processor that is up (mhz[cpu], present[cpu]); the thread is unbound at the end */
static void
measure_all(uint32_t mhz[CPUFREQ_MTK_CPUS], bool present[CPUFREQ_MTK_CPUS])
{
	for (unsigned c = 0; c < CPUFREQ_MTK_CPUS; c++) {
		mhz[c] = 0;
		present[c] = false;
	}
	for (unsigned k = 0; k < CPUFREQ_MTK_CPUS; k++) {
		int cpu = hakios_bind_core(k);

		if (cpu < 0) {
			break;
		}
		if ((unsigned)cpu < CPUFREQ_MTK_CPUS) {
			mhz[cpu] = core_mhz();
			present[cpu] = true;
		}
	}
	(void)thread_bind(PROCESSOR_NULL);
}

/* "label cpu0=.. cpu1=.. .." and, with check, ok=1 when every processor measured is at least 85% of its cluster's target */
static void
log_measure(const char *label, const uint32_t mhz[CPUFREQ_MTK_CPUS], const bool present[CPUFREQ_MTK_CPUS], bool check)
{
	char line[256];
	unsigned len = 0;
	bool ok = true;
	bool seven_cpus = !present[7];

	for (unsigned c = 0; c < CPUFREQ_MTK_CPUS; c++) {
		if (!present[c]) {
			continue;
		}
		len += (unsigned)snprintf(line + len, sizeof(line) - len, " cpu%u=%u", c, mhz[c]);
		if (mhz[c] * 100U < domains[logical_cluster_of(c, seven_cpus)].target_mhz * 85U) {
			ok = false;
		}
	}
	if (check) {
		hakios_say("mtk cpufreq: %s%s ok=%u\n", label, line, ok ? 1U : 0U);
	} else {
		hakios_say("mtk cpufreq: %s%s\n", label, line);
	}
}

/* A cpu's FDVFS target word: ceil(target_kHz / 26000) for its cluster's target */
static uint32_t
fdvfs_word(unsigned cpu)
{
	uint32_t khz = domains[cluster_of(cpu)].target_mhz * 1000U;

	return (khz + 26000U - 1U) / 26000U;
}

static void
apply_cpu_targets(struct cpufreq_mtk_state st[CPUFREQ_MTK_DOMAINS], vm_offset_t fdvfs, bool use_fdvfs)
{
	if (use_fdvfs) {
		for (unsigned c = 0; c < CPUFREQ_MTK_CPUS; c++) {
			wr(fdvfs + 4U * c, fdvfs_word(c));
		}
	} else {
		for (unsigned d = 0; d < CPUFREQ_MTK_DOMAINS; d++) {
			uint32_t want = 0;

			if (!st[d].usable) {
				continue;
			}
			while (want + 1U < st[d].n && st[d].mhz[want] > domains[d].target_mhz) {
				want++;
			}
			if (!(rd(st[d].reg + CPUFREQ_MTK_ENABLE) & 1U)) {
				wr(st[d].reg + CPUFREQ_MTK_ENABLE, 1U);
			}
			wr(st[d].reg + CPUFREQ_MTK_PERF, want);
		}
	}
}

/* Compute next thermal tier (0=cool .. 3=critical) with 0x60-count LVTS hysteresis. */
static unsigned
eval_thermal_tier(unsigned cur_tier, uint32_t raw_min)
{
	if (raw_min < 0x1000U) {
		return cur_tier;
	}
	if (raw_min < 0x3500U) {
		return 3U;
	}
	if (raw_min < 0x3640U) {
		return (cur_tier == 3U && raw_min < 0x3500U + 0x60U) ? 3U : 2U;
	}
	if (raw_min < 0x3780U) {
		if (cur_tier >= 2U && raw_min < 0x3640U + 0x60U) {
			return 2U;
		}
		return 1U;
	}
	if (cur_tier >= 1U && raw_min < 0x3780U + 0x60U) {
		return 1U;
	}
	return 0U;
}

static void
cpufreq_mtk_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct cpufreq_mtk_state st[CPUFREQ_MTK_DOMAINS];
	vm_offset_t block = ml_io_map((vm_offset_t)CPUFREQ_MTK_BLOCK_PA, CPUFREQ_MTK_BLOCK_SIZE);
	vm_offset_t fdvfs = ml_io_map((vm_offset_t)CPUFREQ_MTK_FDVFS_PA, 0x1000U) + CPUFREQ_MTK_FDVFS_OFF;
	vm_offset_t magic_page = ml_io_map((vm_offset_t)CPUFREQ_MTK_FDVFS_MAGIC_PA, 0x1000U);
	uint32_t magic = rd(magic_page + 0x34U);
	bool use_fdvfs = magic == CPUFREQ_MTK_FDVFS_MAGIC;
	uint32_t mhz_before[CPUFREQ_MTK_CPUS], mhz_after[CPUFREQ_MTK_CPUS];
	bool present[CPUFREQ_MTK_CPUS];
	bool any = false;
	char line[160];
	unsigned len = 0;

	for (unsigned d = 0; d < CPUFREQ_MTK_DOMAINS; d++) {
		st[d].reg = block + (domains[d].phys - (uint32_t)CPUFREQ_MTK_BLOCK_PA);
		table_read(&st[d], &domains[d], d);
		any = any || st[d].usable;
	}
	for (unsigned c = 0; c < CPUFREQ_MTK_CPUS; c++) {
		len += (unsigned)snprintf(line + len, sizeof(line) - len, "%s%#x", c ? " " : "", rd(fdvfs + 4U * c));
	}
	hakios_say("mtk cpufreq: fdvfs magic=%#x (%s) reg0=[%s]\n", magic, use_fdvfs ? "FDVFS" : "perf_state", line);
	if (!any && !use_fdvfs) {
		hakios_say("mtk cpufreq: no block has the known table and no FDVFS: nothing written\n");
		thread_terminate(current_thread());
		return;
	}

	measure_all(mhz_before, present);
	log_measure("MHz before", mhz_before, present, false);

	if (use_fdvfs) {
		len = 0;
		for (unsigned c = 0; c < CPUFREQ_MTK_CPUS; c++) {
			wr(fdvfs + 4U * c, fdvfs_word(c));
		}
		for (unsigned c = 0; c < CPUFREQ_MTK_CPUS; c++) {
			len += (unsigned)snprintf(line + len, sizeof(line) - len, "%s%u", c ? " " : "", rd(fdvfs + 4U * c));
		}
		hakios_say("mtk cpufreq: fdvfs reg0 written, readback=[%s]\n", line);
		for (unsigned d = 0; d < CPUFREQ_MTK_DOMAINS; d++) {
			uint32_t waited = 0;

			if (!st[d].usable) {
				continue;
			}
			if (!(rd(st[d].reg + CPUFREQ_MTK_ENABLE) & 1U)) {
				wr(st[d].reg + CPUFREQ_MTK_ENABLE, 1U);
			}
			while ((rd(st[d].reg + CPUFREQ_MTK_HW) & 3U) != 3U && waited < CPUFREQ_MTK_HW_WAIT_MS) {
				sleep_us(1000);
				waited++;
			}
			hakios_say("mtk cpufreq: domain %u enable=%u hw_state=%#x (in charge after %u ms)\n", d,
			    rd(st[d].reg + CPUFREQ_MTK_ENABLE) & 1U, rd(st[d].reg + CPUFREQ_MTK_HW), waited);
		}
	} else {
		for (unsigned d = 0; d < CPUFREQ_MTK_DOMAINS; d++) {
			uint32_t want = 0;

			if (!st[d].usable) {
				continue;
			}
			while (want + 1U < st[d].n && st[d].mhz[want] > domains[d].target_mhz) {
				want++;
			}
			if (!(rd(st[d].reg + CPUFREQ_MTK_ENABLE) & 1U)) {
				wr(st[d].reg + CPUFREQ_MTK_ENABLE, 1U);
			}
			wr(st[d].reg + CPUFREQ_MTK_PERF, want);
			hakios_say("mtk cpufreq: domain %u asked row %u (%uMHz): enable=%u perf_state=%u hw_state=%#x\n", d, want,
			    st[d].mhz[want], rd(st[d].reg + CPUFREQ_MTK_ENABLE) & 1U, rd(st[d].reg + CPUFREQ_MTK_PERF),
			    rd(st[d].reg + CPUFREQ_MTK_HW));
		}
	}

	sleep_us(CPUFREQ_MTK_SETTLE_US);
	measure_all(mhz_after, present);
	log_measure("MHz after", mhz_after, present, true);

	unsigned tier = 0U;
	uint32_t ticks = 0U;
	bool logged30 = false, logged60 = false;

	for (;;) {
		uint32_t cpu_raw = 0U, soc_raw = 0U, hottest_raw = 0U;
		unsigned next_tier;

		sleep_ms(CPUFREQ_MTK_GOV_MS);
		ticks++;
		hakios_lvts_read(&cpu_raw, NULL, &soc_raw);
		if (cpu_raw < 0x1000U) {
			cpu_raw = 0U;
		}
		if (soc_raw < 0x1000U) {
			soc_raw = 0U;
		}
		if (cpu_raw != 0U && soc_raw != 0U) {
			hottest_raw = cpu_raw < soc_raw ? cpu_raw : soc_raw;
		} else {
			hottest_raw = cpu_raw != 0U ? cpu_raw : soc_raw;
		}
		next_tier = eval_thermal_tier(tier, hottest_raw);
		if (next_tier != tier) {
			tier = next_tier;
			for (unsigned d = 0; d < CPUFREQ_MTK_DOMAINS; d++) {
				domains[d].target_mhz = cpu_tier_mhz[tier][d];
			}
			apply_cpu_targets(st, fdvfs, use_fdvfs);
			hakios_say("mtk cpufreq: thermal tier %u (%u/%u/%u MHz, lvts cpu=%#x soc=%#x)\n",
			    tier, domains[0].target_mhz, domains[1].target_mhz, domains[2].target_mhz,
			    cpu_raw, soc_raw);
		}
		if (!logged30 && ticks * CPUFREQ_MTK_GOV_MS >= 30000U) {
			logged30 = true;
			measure_all(mhz_after, present);
			log_measure("MHz at 30 s", mhz_after, present, false);
		}
		if (!logged60 && ticks * CPUFREQ_MTK_GOV_MS >= 60000U) {
			logged60 = true;
			measure_all(mhz_after, present);
			log_measure("MHz at 60 s", mhz_after, present, false);
		}
	}
	thread_terminate(current_thread());
}

/* Started from the driver list: the boot-arg cpu_opp=0 keeps it off; a board without the MediaTek GPU has no such blocks */
void hakios_cpufreq_mtk_init(void);
void
hakios_cpufreq_mtk_init(void)
{
	thread_t thread;
	uint32_t enabled = 1;

	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI)) {
		return;
	}
	if (PE_parse_boot_argn("cpu_opp", &enabled, sizeof(enabled)) && enabled == 0) {
		hakios_say("mtk cpufreq: off (cpu_opp=0)\n");
		return;
	}
	if (kernel_thread_start(cpufreq_mtk_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
