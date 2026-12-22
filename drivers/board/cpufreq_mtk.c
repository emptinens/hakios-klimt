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
 * core (hakios_bind_core in osfmk/arm64/psci_smp.c): before the change, ~50 ms after it, and again every 30 s of the first
 * 150 (for throttling), with what the firmware says it limits (log_limits). Bounded throughout: no loop waits on the hardware longer than its count.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "board.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern processor_t thread_bind(processor_t processor);
extern int hakios_bind_core(unsigned n);                /* osfmk/arm64/psci_smp.c: the n-th processor that is up, bound to */
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);               /* osfmk/arm64/machine_routines.c */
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
#define CPUFREQ_MTK_RUNS        8U
#define CPUFREQ_MTK_GOV_MS      20U
#define CPUFREQ_MTK_HEAT_TICKS  5U              /* the sensors every so many looks at the load */

struct cpufreq_mtk_domain {
	uint32_t phys;          /* the block */
	uint32_t top_mhz;       /* its cluster's highest frequency: the table's first row must be it */
	uint32_t target_mhz;    /* current requested frequency */
};

static struct cpufreq_mtk_domain domains[CPUFREQ_MTK_DOMAINS] = {
	{ 0x0c2c0f20, 2400, 2400 },     /* cpu0-3 (A720) */
	{ 0x0c2c1040, 3300, 3000 },     /* cpu4-6 (X4) */
	{ 0x0c2c1160, 3730, 3300 },     /* cpu7   (X925) */
};

static const uint32_t cpu_tier_mhz[4][CPUFREQ_MTK_DOMAINS] = {
	{ 2400, 3000, 3300 }, /* cool */
	{ 2000, 2300, 2600 }, /* 80 C: the sustained clocks */
	{ 1400, 1700, 1900 }, /* 86 C: what Android's own limits are on this phone when it is warm */
	{ 1000, 1200, 1300 }, /* 92 C: below the 95 C at which the MCUPM cuts cores to 450 MHz itself (and, fetch101, dies) */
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

/* The clock of the core the thread is bound to, in MHz: the best run (an interrupt in a run only makes it look slower) */
static uint32_t
core_mhz(void)
{
	uint64_t best = 0;

	for (unsigned i = 0; i < CPUFREQ_MTK_RUNS; i++) {
		uint64_t ns = chain_ns();
		uint64_t mhz = ns != 0 ? (uint64_t)CPUFREQ_MTK_CHAIN_ADDS * 1000ULL / ns : 0;  /* adds per microsecond */

		best = mhz > best ? mhz : best;
	}
	return (uint32_t)best;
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

/*
 * The clock follows the load, within the thermal tier: until perf31 every core was asked for its tier's clock all the time,
 * and a phone at rest took 550 mA and more from the battery with the cable in. Every 20 ms, for each cluster, the busiest of
 * its cores: from CPU_BUSY_TOP % on the tier's clock at once; below, what brings that core to CPU_BUSY_AIM %, but only after
 * CPU_HOLD_LOOKS looks in a row that wanted less (a frame's work comes in bursts), and never less than cpu_rest_mhz.
 * kern.hakios.cpu_follow=0: the tier's clock always, to measure the difference.
 */
#define CPU_BUSY_TOP            60U
#define CPU_BUSY_AIM            45U
#define CPU_HOLD_LOOKS          8U
static const uint32_t cpu_rest_mhz[CPUFREQ_MTK_DOMAINS] = { 1000, 1100, 1200 };
static uint32_t asked_mhz[CPUFREQ_MTK_DOMAINS] = { 2400, 3000, 3300 };
static int cpu_follow = 1;
SYSCTL_DECL(_kern_hakios);
/* The chip's own temperatures, every 100 ms, -273 before the first (the battery's says little of them: 44 C beside 83) */
static int chip_cpu_c = -273, chip_soc_c = -273;
SYSCTL_INT(_kern_hakios, OID_AUTO, chip_cpu_c, CTLFLAG_RD | CTLFLAG_LOCKED, &chip_cpu_c, 0, "the hottest processor sensor, C");
SYSCTL_INT(_kern_hakios, OID_AUTO, chip_soc_c, CTLFLAG_RD | CTLFLAG_LOCKED, &chip_soc_c, 0, "the hottest sensor of the rest of the chip, C");
SYSCTL_INT(_kern_hakios, OID_AUTO, cpu_follow, CTLFLAG_RW | CTLFLAG_LOCKED, &cpu_follow, 0, "the CPU clocks follow the load");

/* The next clock of a cluster asked for CUR MHz, at most CAP, whose busiest core was BUSY % busy; *held counts the calm looks */
static uint32_t
follow_load(uint32_t cur, uint32_t cap, uint32_t rest, uint32_t busy, uint32_t *held)
{
	uint32_t want;

	rest = rest < cap ? rest : cap;
	want = busy >= CPU_BUSY_TOP ? cap : cur * busy / CPU_BUSY_AIM;
	want = want < rest ? rest : (want > cap ? cap : want);
	if (want >= cur || cur > cap) {
		*held = 0;
		return want;
	}
	if (++*held < CPU_HOLD_LOOKS) {
		return cur;
	}
	*held = 0;
	return want;
}

/* A cpu's FDVFS target word: ceil(target_kHz / 26000) for its cluster's target */
static uint32_t
fdvfs_word(unsigned cpu)
{
	/* (cpu 3 is the bootloader's display loop: asleep but for a few microseconds a millisecond, it asks for the least) */
	uint32_t khz = (cpu == 3U ? 400U : asked_mhz[cluster_of(cpu)]) * 1000U;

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
			while (want + 1U < st[d].n && st[d].mhz[want] > asked_mhz[d]) {
				want++;
			}
			if (!(rd(st[d].reg + CPUFREQ_MTK_ENABLE) & 1U)) {
				wr(st[d].reg + CPUFREQ_MTK_ENABLE, 1U);
			}
			wr(st[d].reg + CPUFREQ_MTK_PERF, want);
		}
	}
}

/*
 * The LVTS code of a temperature: T = 204650 * 16384 / code - 144500 mC (a hotter sensor reads a smaller code). Fitted to the
 * MCUPM's own per-cpu temperatures in the same second: 0x36c5 is 94.6 C there and here, 0x36bb 95.5 there and 94.8 here.
 */
#define LVTS_CODE(c)            ((uint32_t)(204650ULL * 16384ULL / ((c) * 1000ULL + 144500ULL)))
#define LVTS_C(code)            ((int)(204650ULL * 16384ULL / (code) / 1000ULL) - 144)

/* From these on a warmer tier (1..3) holds, until it is CPU_TIER_BACK degrees cooler again */
static const uint32_t cpu_tier_c[4] = { 0, 80, 86, 92 };
#define CPU_TIER_BACK           4U

/* The next thermal tier (0 cool .. 3 critical) from the hottest sensor's code: up at once, down one tier at a time */
static unsigned
eval_thermal_tier(unsigned cur_tier, uint32_t raw_min)
{
	if (raw_min < 0x1000U) {
		return cur_tier;
	}
	for (unsigned t = 3U; t > cur_tier; t--) {
		if (raw_min <= LVTS_CODE(cpu_tier_c[t])) {
			return t;
		}
	}
	if (cur_tier > 0U && raw_min > LVTS_CODE(cpu_tier_c[cur_tier] - CPU_TIER_BACK)) {
		return cur_tier - 1U;
	}
	return cur_tier;
}

/*
 * What the firmware (MCUPM) limits the clusters to. In every run so far the cores were at about half of what was asked by 30 s
 * and the X925 at its lowest clock by 60 s. The stock thermal_interface.ko (disassembled) shares two memories with it,
 * phone.dts's therm-intf: SRAM at 0x114000 and the MCUPM's own at 0x0c2cd450, which it reads where SRAM +0xc8 is 1.
 *   SRAM  +0x100 the CPU's temperature target in mC (+0x104 GPU, +0x108 APU), +0x110 CPU's power budget in mW (+0x114, +0x118),
 *         +0x14c lowest clock of a throttled cluster (3), +0x184 GPU's limit, +0x200 a cluster's highest clock now (3), +0x260 a cpu's (8)
 *   MCUPM +0x20 a cpu's headroom to the target in degrees (8), +0xa0 target, +0xa4 budget, +0xd4 highest clock now (3), +0x124 a cpu's (8)
 * mtk_peak_power_budget.ko's part is SRAM 0x117700, 0x100 bytes; its words that are not 0 are said once.
 */
#define MTK_SRAM_PA             0x00114000ULL
#define MTK_SRAM_SIZE           0x4000U
#define MTK_SRAM_PPB            0x3700U
#define MTK_TCM_PA              0x0c2cc000ULL
#define MTK_TCM_THERM           0x1450U
#define MTK_TTJ_STOCK           95000U          /* the stock driver's own default */

static vm_offset_t mtk_sram, mtk_tcm;

static unsigned
put_words(char *line, unsigned len, unsigned size, const char *name, vm_offset_t at, unsigned n)
{
	for (unsigned i = 0; i < n && len + 14U < size; i++) {
		len += (unsigned)snprintf(line + len, size - len, "%s%d", i ? "/" : name, (int)rd(at + 4U * i));
	}
	return len;
}

static void
log_limits(void)
{
	static bool ppb_said;
	vm_offset_t t = mtk_tcm + MTK_TCM_THERM;
	char line[340];
	unsigned len = 0;

	len = put_words(line, len, sizeof(line), " ttj=", mtk_sram + 0x100U, 3);
	len = put_words(line, len, sizeof(line), " budget=", mtk_sram + 0x110U, 3);
	len = put_words(line, len, sizeof(line), " least=", mtk_sram + 0x14cU, 3);
	len = put_words(line, len, sizeof(line), " gpu=", mtk_sram + 0x184U, 1);
	len = put_words(line, len, sizeof(line), " most=", mtk_sram + 0x200U, 3);
	len = put_words(line, len, sizeof(line), " cpu=", mtk_sram + 0x260U, 8);
	hakios_say("mtk limits: sram, mcupm's own %d:%s\n", (int)rd(mtk_sram + 0xc8U), line);
	len = put_words(line, 0, sizeof(line), " ttj,budget=", t + 0xa0U, 2);
	len = put_words(line, len, sizeof(line), " least=", t + 0xc0U, 3);
	len = put_words(line, len, sizeof(line), " most=", t + 0xd4U, 3);
	len = put_words(line, len, sizeof(line), " cpu=", t + 0x124U, 8);
	len = put_words(line, len, sizeof(line), " headroom=", t + 0x20U, 8);
	hakios_say("mtk limits: mcupm:%s\n", line);
	if (!ppb_said) {
		ppb_said = true;
		len = 0;
		line[0] = 0;
		for (unsigned i = 0; i < 0x100U && len + 20U < sizeof(line); i += 4U) {
			uint32_t v = rd(mtk_sram + MTK_SRAM_PPB + i);

			if (v != 0U) {
				len += (unsigned)snprintf(line + len, sizeof(line) - len, " %x:%u", i, v);
			}
		}
		hakios_say("mtk limits: power budget:%s\n", len ? line : " all 0");
	}
}

/* A temperature target lower than the stock default is set to that default, never higher. True: one was changed */
static bool
raise_ttj(void)
{
	vm_offset_t at[2] = { mtk_sram + 0x100U, mtk_tcm + MTK_TCM_THERM + 0xa0U };
	bool changed = false;

	for (unsigned i = 0; i < 2U; i++) {
		uint32_t was = rd(at[i]);

		if (was < MTK_TTJ_STOCK) {
			wr(at[i], MTK_TTJ_STOCK);
			hakios_say("mtk limits: %s's temperature target %u -> %u mC (the stock default)\n", i ? "mcupm" : "sram", was,
			    rd(at[i]));
			changed = true;
		}
	}
	return changed;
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

	mtk_sram = ml_io_map((vm_offset_t)MTK_SRAM_PA, MTK_SRAM_SIZE);
	mtk_tcm = ml_io_map((vm_offset_t)MTK_TCM_PA, 0x4000U);
	unsigned logged = 0, tier_said = 0;
	uint32_t in_tier[4] = { 0, 0, 0, 0 };
	uint32_t held[CPUFREQ_MTK_DOMAINS] = { 0 }, cpu_raw = 0U, soc_raw = 0U, hottest_raw = 0U;
	uint64_t idle_was[CPUFREQ_MTK_CPUS] = { 0 }, asked_sum[CPUFREQ_MTK_DOMAINS] = { 0 }, then = mach_absolute_time();
	char label[24];

	for (;;) {
		uint32_t busy[CPUFREQ_MTK_DOMAINS] = { 0 };
		uint64_t now;
		bool changed = false;
		unsigned next_tier;

		sleep_ms(CPUFREQ_MTK_GOV_MS);
		ticks++;
		now = mach_absolute_time();
		for (unsigned c = 0; c < CPUFREQ_MTK_CPUS; c++) {
			uint64_t idle = 0, was = idle_was[c];

			if (!present[c] || !ml_cpu_idle_time((int)c, &idle)) {
				continue;
			}
			idle_was[c] = idle;
			if (was != 0 && idle >= was && now > then) {
				uint64_t rested = idle - was;
				uint32_t b = rested >= now - then ? 0U : (uint32_t)(100U - 100U * rested / (now - then));
				unsigned d = logical_cluster_of(c, !present[7]);

				busy[d] = b > busy[d] ? b : busy[d];
			}
		}
		then = now;
		for (unsigned d = 0; d < CPUFREQ_MTK_DOMAINS; d++) {
			uint32_t next = cpu_follow ? follow_load(asked_mhz[d], domains[d].target_mhz, cpu_rest_mhz[d], busy[d], &held[d]) :
			    domains[d].target_mhz;

			changed = changed || next != asked_mhz[d];
			asked_mhz[d] = next;
			asked_sum[d] += next;
		}
		if (changed) {
			apply_cpu_targets(st, fdvfs, use_fdvfs);
		}
		if (ticks % CPUFREQ_MTK_HEAT_TICKS != 0U) {
			continue;
		}
		cpu_raw = soc_raw = 0U;
		hakios_lvts_read(&cpu_raw, NULL, &soc_raw);
		chip_cpu_c = cpu_raw ? LVTS_C(cpu_raw) : -273;
		chip_soc_c = soc_raw ? LVTS_C(soc_raw) : -273;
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
		in_tier[tier]++;
		if (ticks % (10000U / CPUFREQ_MTK_GOV_MS) == 0U) {
			hakios_say("mtk cpufreq: 10 s: cool %u%% sustained %u%% hot %u%% critical %u%%; asked for %llu/%llu/%llu MHz on average; "
			    "cpu %d C, soc %d C now\n", in_tier[0], in_tier[1], in_tier[2], in_tier[3],
			    asked_sum[0] / (10000U / CPUFREQ_MTK_GOV_MS), asked_sum[1] / (10000U / CPUFREQ_MTK_GOV_MS),
			    asked_sum[2] / (10000U / CPUFREQ_MTK_GOV_MS), cpu_raw ? LVTS_C(cpu_raw) : 0, soc_raw ? LVTS_C(soc_raw) : 0);
			asked_sum[0] = asked_sum[1] = asked_sum[2] = 0U;
			in_tier[0] = in_tier[1] = in_tier[2] = in_tier[3] = 0U;
		}
		next_tier = eval_thermal_tier(tier, hottest_raw);
		if (next_tier != tier) {
			tier = next_tier;
			for (unsigned d = 0; d < CPUFREQ_MTK_DOMAINS; d++) {
				domains[d].target_mhz = cpu_tier_mhz[tier][d];         /* (asked for at the next look, 20 ms) */
			}
			if (tier_said++ < 40U) {
				hakios_say("mtk cpufreq: thermal tier %u (%u/%u/%u MHz, cpu %d C, soc %d C)\n",
				    tier, domains[0].target_mhz, domains[1].target_mhz, domains[2].target_mhz,
				    cpu_raw ? LVTS_C(cpu_raw) : 0, soc_raw ? LVTS_C(soc_raw) : 0);
			}
		}
		if (logged < 5U && ticks * CPUFREQ_MTK_GOV_MS >= 30000U * (logged + 1U)) {
			logged++;
			snprintf(label, sizeof(label), "MHz at %u s", 30U * logged);
			measure_all(mhz_after, present);
			log_measure(label, mhz_after, present, false);
			if (mtk_sram != 0 && mtk_tcm != 0) {
				log_limits();
				if (logged == 1U && raise_ttj()) {
					sleep_ms(1000U);
					measure_all(mhz_after, present);
					log_measure("MHz 1 s after that", mhz_after, present, false);
				}
			}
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
