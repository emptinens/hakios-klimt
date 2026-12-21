/*
 * The temperature sensors of the MediaTek MT6991 (klimt): the LVTS blocks of phone.dts (lvts@14414000,
 * and the three others in its reg list). Read only, every 5 s, from a thread of the kernel's own, and
 * never written: what LK left the monitors doing is what they keep doing.
 *
 *   MONCTL0 at +0x00            the monitor's control, read as it is (logged once)
 *   MSR0..MSR3 at +0x90 + 4n    the readings: sensor 2n in the low 16 bits, sensor 2n+1 in the high 16
 *
 * The layout is ASSUMED from Linux's drivers/thermal/mediatek/lvts_thermal.c as remembered, not checked
 * against a datasheet or against the phone's own driver. The sensors of the SoC file (thermal-sensors =
 * <lvts n>, n = 0x00..0x1e) are taken as block n / 8, register (n % 8) / 2, half (n % 8) % 2.
 *
 * No calibration yet: the raw codes are logged as they are. A conversion to milli-degrees needs the
 * formula and the efuse cells of the SoC file (data1..data4 at efuse +0x304, +0x350, +0x43c, +0x478),
 * neither of which is here. Compare the raw codes with /sys/class/thermal on Android to fit one.
 *
 * The log: four lines at start (one per block: MONCTL0 and the readings), then one line every 5 s,
 *   lvts: cpu=RAW gpu=RAW soc=RAW
 * where each is the highest raw code of its group (the cpu zones, gpu0-1, soc-top/bot and soc_max).
 * Whether a higher code is a hotter sensor is not known yet: the report to be checked against sysfs.
 * 40 lines at most, then the thread ends. Boot-arg lvts=0 keeps it off.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);

#define LVTS_BLOCKS             4
#define LVTS_BLOCK_SIZE         0x1000U
#define LVTS_SENSORS_PER_BLOCK  8U
#define LVTS_SENSORS            31U                     /* thermal-sensors = <lvts 0x00..0x1e> */
#define LVTS_MONCTL0            0x000U
#define LVTS_MSR0               0x090U
#define LVTS_PERIOD_MS          5000U
#define LVTS_LINES              40U                     /* the whole log: the block lines, then one per period */

/* the four blocks of the SoC file's reg (MT6991), by physical address */
static const uint32_t lvts_pa[LVTS_BLOCKS] = { 0x14414000U, 0x0c230000U, 0x19004000U, 0x4b400000U };

enum lvts_group { GROUP_CPU, GROUP_GPU, GROUP_SOC, GROUP_OTHER, GROUP_COUNT };

/* sensor n's group, from the zone names of phone.dts: cpu-* 0x01..0x10, gpu0-1 0x15..0x16, soc_max 0x00 and soc-* 0x17..0x1e */
static enum lvts_group
group_of(uint32_t n)
{
	if (n >= 0x01U && n <= 0x10U) {
		return GROUP_CPU;
	}
	if (n == 0x15U || n == 0x16U) {
		return GROUP_GPU;
	}
	if (n == 0x00U || (n >= 0x17U && n <= 0x1eU)) {
		return GROUP_SOC;
	}
	return GROUP_OTHER;     /* apu-a0..a3 (0x11..0x14): not logged */
}

static vm_offset_t lvts_base[LVTS_BLOCKS];
static uint32_t lvts_latest[GROUP_COUNT];

/* sensor n's raw code, 16 bits, from the block's readings */
static uint32_t
sensor_raw(uint32_t n)
{
	uint32_t block = n / LVTS_SENSORS_PER_BLOCK, k = n % LVTS_SENSORS_PER_BLOCK;
	uint32_t msr = rd(lvts_base[block] + LVTS_MSR0 + 4U * (k / 2U));

	return (msr >> (16U * (k & 1U))) & 0xffffU;
}

static void
lvts_sample(uint32_t hottest[GROUP_COUNT])
{
	for (unsigned g = 0; g < GROUP_COUNT; g++) {
		hottest[g] = 0;
	}
	for (uint32_t n = 0; n < LVTS_SENSORS; n++) {
		enum lvts_group g = group_of(n);
		uint32_t raw;

		if (g == GROUP_OTHER || lvts_base[n / LVTS_SENSORS_PER_BLOCK] == 0) {
			continue;
		}
		raw = sensor_raw(n);
		/* MTK LVTS raw ADC decreases as temperature rises: minimum non-zero raw is hottest. */
		if (raw > 0U && (hottest[g] == 0U || raw < hottest[g])) {
			hottest[g] = raw;
		}
	}
	for (unsigned g = 0; g < GROUP_COUNT; g++) {
		__atomic_store_n(&lvts_latest[g], hottest[g], __ATOMIC_RELEASE);
	}
}

void hakios_lvts_read(uint32_t *cpu_raw, uint32_t *gpu_raw, uint32_t *soc_raw);
void
hakios_lvts_read(uint32_t *cpu_raw, uint32_t *gpu_raw, uint32_t *soc_raw)
{
	uint32_t c = __atomic_load_n(&lvts_latest[GROUP_CPU], __ATOMIC_ACQUIRE);
	uint32_t g = __atomic_load_n(&lvts_latest[GROUP_GPU], __ATOMIC_ACQUIRE);
	uint32_t s = __atomic_load_n(&lvts_latest[GROUP_SOC], __ATOMIC_ACQUIRE);

	if (c == 0U && s == 0U) {
		uint32_t tmp[GROUP_COUNT];
		lvts_sample(tmp);
		c = tmp[GROUP_CPU];
		g = tmp[GROUP_GPU];
		s = tmp[GROUP_SOC];
	}
	if (cpu_raw != NULL) {
		*cpu_raw = c;
	}
	if (gpu_raw != NULL) {
		*gpu_raw = g;
	}
	if (soc_raw != NULL) {
		*soc_raw = s;
	}
}

static void
log_blocks(void)
{
	for (unsigned b = 0; b < LVTS_BLOCKS; b++) {
		if (lvts_base[b] == 0) {
			hakios_say("lvts: block %#x not mapped\n", lvts_pa[b]);
			continue;
		}
		hakios_say("lvts: block %#x monctl0=%#x msr0..3=%#x %#x %#x %#x\n", lvts_pa[b],
		    rd(lvts_base[b] + LVTS_MONCTL0), rd(lvts_base[b] + LVTS_MSR0), rd(lvts_base[b] + LVTS_MSR0 + 4U),
		    rd(lvts_base[b] + LVTS_MSR0 + 8U), rd(lvts_base[b] + LVTS_MSR0 + 12U));
	}
}

static void
lvts_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t hottest[GROUP_COUNT];
	unsigned lines = LVTS_BLOCKS;   /* the four block lines were said by the caller */
	unsigned tick = 0;

	for (;;) {
		lvts_sample(hottest);
		if (lines < LVTS_LINES && (tick % 5U) == 0U) {
			hakios_say("lvts: cpu=%#x gpu=%#x soc=%#x (raw codes)\n",
			    hottest[GROUP_CPU], hottest[GROUP_GPU], hottest[GROUP_SOC]);
			lines++;
		}
		tick++;
		sleep_ms(1000U);
	}
	thread_terminate(current_thread());
}

/* Started from the driver list: klimt only (the MediaTek GPU's board); boot-arg lvts=0 keeps it off */
void hakios_lvts_init(void);
void
hakios_lvts_init(void)
{
	thread_t thread;
	uint32_t enabled = 1;
	unsigned mapped = 0;

	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI)) {
		return;
	}
	if (PE_parse_boot_argn("lvts", &enabled, sizeof(enabled)) && enabled == 0) {
		hakios_say("lvts: off (lvts=0)\n");
		return;
	}
	for (unsigned b = 0; b < LVTS_BLOCKS; b++) {
		lvts_base[b] = ml_io_map((vm_offset_t)lvts_pa[b], LVTS_BLOCK_SIZE);
		mapped += lvts_base[b] != 0;
	}
	if (mapped == 0) {
		hakios_say("lvts: no block mapped: off\n");
		return;
	}
	log_blocks();
	if (kernel_thread_start(lvts_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
