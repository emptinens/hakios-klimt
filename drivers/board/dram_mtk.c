/*
 * The memory's speed on the MediaTek MT6991 (klimt). The SoC's DVFSRC takes requests from everyone who needs memory and
 * core voltage, and its power controller sets the fastest one asked for: 1532 to 8528 MT/s. Linux asks for the GPU, the
 * display and the processors; here nobody did, so the speed is whatever the bootloader left (one core copied 8.5 GB/s at
 * best in boot_perf7, where Android's copies 20 to 22 on the big cores).
 * And nobody listened: a request alone changed nothing, all levels read 0. The secure firmware sets the controller up and
 * starts it, on two calls Linux makes as it boots (mtk_dvfsrc_probe: function 0 with dvfsrc-flag and dvfsrc-vmode, neither of
 * them in this phone's device tree, so 0 and 0; mtk-dvfsrc-start.ko: function 1). They are made here with the request, which
 * goes first: started with no request, the memory would go to its slowest.
 *
 * The registers, read out of the phone's own driver (mtk-dvfsrc.ko: mt6991_regs, mt6983_set_dram_level,
 * mt6989_wait_for_dram_level) and held against /sys/kernel/helio-dvfsrc/dvfsrc_dump on Android:
 *   +0x000  control; +0x018  the processors' request, the memory's level in bits 12..15 (0: none; 1 = 1532 ... 8 = 8528)
 *   +0x5f0  current operating point; +0x6ac  current levels: memory in bits 0..3, core voltage in bits 8..10
 *
 * Boot-args:
 *   dram_level=N     the level asked for, 0 to 8 (default 0: none, only the log)
 *   dram_start=0     no calls to the firmware, only the request
 *   dram_after=S     so many seconds after the start (default 0), so that one run shows both speeds
 *   dram=0           nothing of this
 * The log: the registers every 5 s ("dram:"), and a copy's speed at 20 s, before the request and after it.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define DVFSRC_PA               0x1c013000U
#define DVFSRC_CONTROL          0x000U
#define DVFSRC_SW_REQ           0x018U
#define DVFSRC_VCORE_REQ        0x604U
#define DVFSRC_CURRENT          0x5f0U
#define DVFSRC_LEVELS           0x6acU
#define REQ_DRAM_SHIFT          12
#define REQ_DRAM_MASK           (0xfU << REQ_DRAM_SHIFT)
#define DRAM_LEVEL_MAX          8U

#define SIP_DVFSRC              0xc2000506ULL
#define SIP_DVFSRC_INIT         0U
#define SIP_DVFSRC_START        1U

#define COPY_BYTES              (24U << 20)     /* past the caches */
#define COPY_AT_S               20U
#define DRAM_LINES              36U

static vm_offset_t dvfsrc;
static uint32_t dram_level, dram_after, dram_start = 1;
/* kern.hakios.dram_level: the level asked for, changed while it runs (0 to 8), to measure what the memory's speed costs */
static int dram_live = -1;
SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, dram_level, CTLFLAG_RW | CTLFLAG_LOCKED, &dram_live, 0, "the memory's speed asked for, 1 (slowest) to 8; 0: none");

static void
dram_say(const char *when)
{
	uint32_t levels = rd(dvfsrc + DVFSRC_LEVELS);

	hakios_say("dram: %s level=%u vcore=%u control=%#x req=%#x vcore_req=%#x current=%#x levels=%#x\n", when, levels & 0xfU,
	    (levels >> 8) & 7U, rd(dvfsrc + DVFSRC_CONTROL), rd(dvfsrc + DVFSRC_SW_REQ), rd(dvfsrc + DVFSRC_VCORE_REQ),
	    rd(dvfsrc + DVFSRC_CURRENT), levels);
}

/* The best of a few copies: other work slows one, never speeds it up */
static void
dram_copy(const char *when)
{
	uint8_t *from = kalloc_data(COPY_BYTES, Z_WAITOK | Z_ZERO), *to = kalloc_data(COPY_BYTES, Z_WAITOK | Z_ZERO);
	uint64_t best = 0;

	if (from != NULL && to != NULL) {
		for (int i = 0; i < 5; i++) {
			uint64_t began = now_us(), took;

			memcpy(to, from, COPY_BYTES);
			took = now_us() - began;
			if (best == 0 || took < best) {
				best = took;
			}
		}
		hakios_say("dram: %s: %u MiB copied in %llu us, %llu MB/s\n", when, COPY_BYTES >> 20, best,
		    best != 0 ? COPY_BYTES / best : 0);
	}
	kfree_data(from, COPY_BYTES);
	kfree_data(to, COPY_BYTES);
}

/* A call to the secure firmware (SMCCC 1.1: x0 to x17 are its to change); x0 comes back, and x1 in *second */
static uint64_t
dram_firmware(uint64_t function, uint64_t *second)
{
	register uint64_t x0 __asm__("x0") = SIP_DVFSRC;
	register uint64_t x1 __asm__("x1") = function;
	register uint64_t x2 __asm__("x2") = 0;
	register uint64_t x3 __asm__("x3") = 0;
	register uint64_t x4 __asm__("x4") = 0;
	register uint64_t x5 __asm__("x5") = 0;
	register uint64_t x6 __asm__("x6") = 0;
	register uint64_t x7 __asm__("x7") = 0;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6), "+r" (x7) :
	    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory", "cc");
	*second = x1;
	return x0;
}

static void
dram_request(uint32_t level)
{
	uint32_t was = rd(dvfsrc + DVFSRC_SW_REQ);
	uint64_t began = now_us();

	wr(dvfsrc + DVFSRC_SW_REQ, (was & ~REQ_DRAM_MASK) | level << REQ_DRAM_SHIFT);
	if (dram_start != 0) {
		uint64_t type = 0, none = 0, answer;

		/* (each is said before it is made: if the phone stops here, the log's last line names it) */
		hakios_say("dram: the firmware's init, next\n");
		answer = dram_firmware(SIP_DVFSRC_INIT, &type);
		hakios_say("dram: init answers %#llx, memory type %#llx\n", answer, type);
		if (answer == 0) {
			dram_say("init");
			hakios_say("dram: the firmware's start, next\n");
			answer = dram_firmware(SIP_DVFSRC_START, &none);
			hakios_say("dram: start answers %#llx\n", answer);
		}
	}
	began = now_us();
	while ((rd(dvfsrc + DVFSRC_LEVELS) & 0xfU) < level && now_us() - began < 20000) {
		sleep_ms(1);
	}
	hakios_say("dram: level %u asked for (%#x, was %#x): %s after %llu us\n", level, rd(dvfsrc + DVFSRC_SW_REQ), was,
	    (rd(dvfsrc + DVFSRC_LEVELS) & 0xfU) >= level ? "there" : "NOT there", now_us() - began);
}

static void
dram_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool copied = false, asked = dram_level == 0;

	dram_say("start");
	for (uint32_t second = 0, lines = 0;; second++) {
		if (!copied && second >= COPY_AT_S) {
			copied = true;
			dram_copy("copy");
		}
		if (!asked && second >= dram_after) {
			asked = true;
			dram_copy("before");
			dram_say("before");
			dram_request(dram_level);
			dram_say("after");
			dram_copy("after");
		}
		if (asked && dram_live >= 0 && dram_live <= (int)DRAM_LEVEL_MAX && (uint32_t)dram_live != dram_level) {
			dram_level = (uint32_t)dram_live;
			wr(dvfsrc + DVFSRC_SW_REQ, (rd(dvfsrc + DVFSRC_SW_REQ) & ~REQ_DRAM_MASK) | dram_level << REQ_DRAM_SHIFT);
			dram_say("live");
		}
		if (second % 5 == 0 && lines < DRAM_LINES) {
			dram_say("now");
			lines++;
		}
		sleep_ms(1000);
	}
}

/* Started from the driver list: klimt only (the MediaTek GPU's board) */
void hakios_dram_mtk_init(void);
void
hakios_dram_mtk_init(void)
{
	thread_t thread;
	uint32_t enabled = 1;

	if (!hakios_board_has(HAKIOS_HAS_GPU_MALI) ||
	    (PE_parse_boot_argn("dram", &enabled, sizeof(enabled)) && enabled == 0)) {
		return;
	}
	(void)PE_parse_boot_argn("dram_level", &dram_level, sizeof(dram_level));
	(void)PE_parse_boot_argn("dram_after", &dram_after, sizeof(dram_after));
	(void)PE_parse_boot_argn("dram_start", &dram_start, sizeof(dram_start));
	if (dram_level > DRAM_LEVEL_MAX) {
		hakios_say("dram: dram_level=%u is not 0 to %u: nothing is asked for\n", dram_level, DRAM_LEVEL_MAX);
		dram_level = 0;
	}
	dvfsrc = ml_io_map(DVFSRC_PA, 0x1000);
	if (dvfsrc == 0) {
		hakios_say("dram: not mapped\n");
		return;
	}
	if (kernel_thread_start(dram_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
