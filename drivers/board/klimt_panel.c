/*
 * The panel's refresh, given to Darwin (klimt, MT6991). The panel is a command-mode one with its own memory: the
 * display controller sends it the framebuffer when DSI0 is triggered (the three mutex triggers, then DSI0_START 0 -> 1).
 * The boot shim did that every 8 ms at 120 Hz (hakios-klimt/klimt_display.c, core1_refresh_loop), so a swap that wrote
 * the framebuffer while a transfer was on the wire tore the picture. Now Darwin triggers, between transfers:
 *
 *   hakios_panel_frame_begin(us)  takes the panel's lock and waits, at most us, for the transfer in flight to end;
 *                                 the framebuffer may be written until hakios_panel_frame_end()
 *   hakios_panel_frame_end(held)  triggers the panel with what was written, and releases the lock
 *
 * The timer thread presents every 250 ms when nothing was presented for that long and the panel is idle, so writes
 * made otherwise (the boot logo, the console) show. Its heartbeat tells the shim that Darwin runs: without one for a
 * second the shim triggers again, at 60 Hz, so a panic still shows.
 *
 * A transfer is over when the DSI busy bit (DSI0 status, bit 31) has been seen set and then clears. If it is never
 * seen, a transfer counts as over 8.4 ms after its trigger; after 20 such transfers with no busy bit seen at all, every
 * present is spaced 8.4 ms from the last trigger instead (logged once).
 *
 * Only on klimt (darwin-board "klimt" and /chosen/hakios,refresh-ctl, which the shim publishes); boot-arg panel_sync=0
 * keeps the old behaviour. Statistics every 5 s, at most 24 lines. Every wait is bounded by a count and a deadline.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>

#include "log.h"
#include "time.h"

#define HAKIOS_MMIO_SYNC                /* each write is followed by dsb: the trigger order is the hardware's */
#include "mmio.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void thread_terminate_self(void);        /* the diagnostic thread's exit; not visible through kern/thread.h here */

/* Called by the framebuffer (drivers/iokit/MiniIOMobileFramebuffer.cpp) */
bool hakios_panel_frame_begin(uint32_t us_max);
void hakios_panel_frame_end(bool held);
bool hakios_panel_active(void);
void hakios_panel_init(void);

#define PANEL_CTL_MAGIC         0x48434c4bU     /* the shim's refresh control word: "KLCH" */
#define PANEL_CTL_OWNS          4U              /* offsets in it */
#define PANEL_CTL_BEAT          8U

#define PANEL_DSI0_PA           0x32490000ULL
#define PANEL_DSI0_START        0x00U
#define PANEL_DSI0_STATUS       0x0cU
#define PANEL_DSI0_BUSY         0x80000000U
#define PANEL_TRIGGER_OFF       0x20U           /* the mutex trigger in each of these blocks */
static const uint64_t panel_trigger_block[3] = { 0x32020000ULL, 0x32420000ULL, 0x32820000ULL };

#define PANEL_POLL_US           200U            /* a wait's step: a transfer is about 8 ms */
#define PANEL_PRESENT_POLL_US   100U            /* looked at for the busy bit, after a trigger (up to 1 ms) */
#define PANEL_PRESENT_POLLS     10U
#define PANEL_FALLBACK_US       8400U           /* a transfer's time when the busy bit cannot be used: a 120 Hz frame */
#define PANEL_NEVER_BUSY        20U             /* transfers with no busy bit seen, before the fallback */
#define PANEL_TIMER_MS          250U
#define PANEL_STATS_US          5000000ULL
#define PANEL_STATS_LINES       24U

static LCK_GRP_DECLARE(panel_grp, "hakios-panel");
static LCK_MTX_DECLARE(panel_mtx, &panel_grp);

static struct {
	bool on;                /* Darwin triggers the panel (the shim's kernel_owns is set) */
	bool fallback;          /* the busy bit cannot be used: transfers are timed */
	vm_offset_t ctl;        /* the refresh control word (the shim's), mapped */
	vm_offset_t trigger[3];
	vm_offset_t dsi;
	uint32_t beat;          /* the heartbeat last written */
	bool inflight;          /* a transfer was triggered and is not known to be over */
	bool saw_busy;          /* its busy bit was seen set */
	uint64_t sent_us;       /* when it was triggered */
	uint64_t presented_us;  /* when the last trigger was */
	uint32_t frames;        /* triggers */
	uint32_t seen;          /* transfers whose busy bit was seen */
	uint32_t blind;         /* transfers timed, with no busy bit seen */
	uint32_t never;         /* ... and the count with none seen, for the fallback */
	uint32_t timeouts;      /* waits that ran out before the transfer did */
	uint64_t xfer_sum, xfer_max;    /* transfer times (us), of the seen and the timed */
	uint64_t wait_sum, wait_max;    /* how long frame_begin() waited (us) */
	uint32_t waits;
	uint64_t stats_next_us;
	uint32_t lines;         /* statistics lines said */
} P;

static inline bool
panel_busy(void)
{
	return (rd(P.dsi + PANEL_DSI0_STATUS) & PANEL_DSI0_BUSY) != 0;
}

/* Is the transfer in flight over, `elapsed` us after its trigger? Sets saw_busy when the bit is seen. Lock held. */
static bool
panel_transfer_over(uint64_t elapsed)
{
	if (P.fallback) {
		return elapsed >= PANEL_FALLBACK_US;
	}
	if (panel_busy()) {
		P.saw_busy = true;
		return false;
	}
	return P.saw_busy || elapsed >= PANEL_FALLBACK_US;
}

/* The transfer in flight is over (at `now`): its time counted, and the fallback decided. Lock held. */
static void
panel_transfer_end(uint64_t now)
{
	uint64_t took = now - P.sent_us;

	P.inflight = false;
	P.xfer_sum += took;
	P.xfer_max = took > P.xfer_max ? took : P.xfer_max;
	if (P.saw_busy) {
		P.seen++;
	} else {
		P.blind++;
		P.never++;
		if (P.never >= PANEL_NEVER_BUSY && P.seen == 0 && !P.fallback) {
			P.fallback = true;
			hakios_say("panel: the DSI busy bit was never seen in %u transfers: presents are spaced %u us apart\n",
			    P.never, PANEL_FALLBACK_US);
		}
	}
}

static void
panel_stats(void)
{
	uint64_t now = now_us();
	uint32_t frames = P.frames ? P.frames : 1;
	uint32_t waits = P.waits ? P.waits : 1;

	if (now < P.stats_next_us || P.lines >= PANEL_STATS_LINES) {
		return;
	}
	P.stats_next_us = now + PANEL_STATS_US;
	P.lines++;
	hakios_say("panel: %u frames; transfer avg %u us, max %u us (%u seen, %u timed); waits avg %u us, max %u us; "
	    "%u timeouts%s\n", P.frames, (uint32_t)(P.xfer_sum / frames), (uint32_t)P.xfer_max, P.seen, P.blind,
	    (uint32_t)(P.wait_sum / waits), (uint32_t)P.wait_max, P.timeouts, P.fallback ? "; spaced (no busy bit)" : "");
}

/* Trigger the panel: the transfer of what the framebuffer holds now. Lock held; the previous one is over. */
static void
panel_present(void)
{
	uint64_t now;

	for (unsigned i = 0; i < 3; i++) {
		wr(P.trigger[i], 1);
	}
	wr(P.dsi + PANEL_DSI0_START, 0);
	wr(P.dsi + PANEL_DSI0_START, 1);
	now = now_us();
	P.sent_us = P.presented_us = now;
	P.inflight = true;
	P.saw_busy = false;
	P.frames++;
	/* the busy bit rises a little after the trigger: looked for here, bounded */
	for (unsigned i = 0; i < PANEL_PRESENT_POLLS && !P.saw_busy; i++) {
		if (panel_busy()) {
			P.saw_busy = true;
		} else {
			sleep_us(PANEL_PRESENT_POLL_US);
		}
	}
}

/* Wait, lock held, for the transfer in flight to be over: at most us_max, then carry on regardless. */
static void
panel_wait_locked(uint32_t us_max)
{
	uint64_t began = now_us();
	uint64_t deadline = began + us_max;
	uint32_t polls = us_max / PANEL_POLL_US + 1;

	P.waits++;
	if (P.inflight) {
		for (uint32_t i = 0; i < polls; i++) {
			uint64_t now = now_us();

			if (panel_transfer_over(now - P.sent_us)) {
				panel_transfer_end(now);
				break;
			}
			if (now >= deadline) {
				P.timeouts++;
				panel_transfer_end(now);
				break;
			}
			sleep_us(PANEL_POLL_US);
		}
	}
	{
		uint64_t waited = now_us() - began;

		P.wait_sum += waited;
		P.wait_max = waited > P.wait_max ? waited : P.wait_max;
	}
}

/* Takes the panel's lock and waits for the transfer in flight. The caller then writes the framebuffer and calls
 * hakios_panel_frame_end(true); false (nothing taken, nothing to call) when the panel is not Darwin's to trigger. */
bool
hakios_panel_frame_begin(uint32_t us_max)
{
	if (!P.on) {
		return false;
	}
	lck_mtx_lock(&panel_mtx);
	panel_wait_locked(us_max);
	return true;
}

/* The framebuffer is written: trigger the panel with it, and release the lock taken by hakios_panel_frame_begin(). */
void
hakios_panel_frame_end(bool held)
{
	if (!held) {
		return;
	}
	panel_present();
	panel_stats();
	lck_mtx_unlock(&panel_mtx);
}

bool
hakios_panel_active(void)
{
	return P.on;
}

/* Every 250 ms: the heartbeat, and a present when nothing was for that long and the panel is idle. Bounded: one step a period. */
static void
panel_timer(__unused void *parameter, __unused wait_result_t result)
{
	for (;;) {
		uint64_t now;

		sleep_ms(PANEL_TIMER_MS);
		P.beat++;
		wr(P.ctl + PANEL_CTL_BEAT, P.beat);
		lck_mtx_lock(&panel_mtx);
		now = now_us();
		if (now - P.presented_us >= PANEL_TIMER_MS * 1000ULL &&
		    (!P.inflight || panel_transfer_over(now - P.sent_us))) {
			if (P.inflight) {
				panel_transfer_end(now);
			}
			panel_present();
		}
		panel_stats();
		lck_mtx_unlock(&panel_mtx);
	}
}

/*
 * One-shot TE diagnostic (panel-te:), read-only. Its own thread, so the timer's presents are not delayed. 3 s after
 * init it dumps the non-zero DSI0 words (0x000..0x1ff), then samples the pinctrl gpio page, the eint-w page (the
 * instance GPIO 89 maps to in phone.dts) and DSI0 0x000..0x1ff: TE_SAMPLES reads of each word, TE_STEP_US apart, at
 * most TE_DEADLINE_US. Logged: words whose bits toggled; edges = samples where the word changed; high = samples where a
 * toggled bit read high (rising edges); the last number is the samples taken.
 */
#define TE_START_MS             3000U
#define TE_SAMPLES              400U
#define TE_STEP_US              250U
#define TE_DEADLINE_US          1000000ULL
#define TE_LINES                24U             /* toggled-word lines said, for the pinctrl pages and for DSI0 */
#define TE_GPIO_PA              0x1002d000ULL   /* pinctrl "gpio" page */
#define TE_EINT_PA              0x13080000ULL   /* eint-w */
#define TE_REGIONS              3U
#define TE_DSI_WORDS            128U            /* 0x000..0x1ff */
#define TE_PAGE_WORDS           1024U           /* one 4 KB page */

struct te_region {
	uint64_t pa;
	vm_offset_t va;
	uint32_t words;
	uint32_t prev[TE_PAGE_WORDS];
	uint32_t tog[TE_PAGE_WORDS];    /* bits that toggled, OR over the samples */
	uint32_t edges[TE_PAGE_WORDS];
	uint32_t rise[TE_PAGE_WORDS];
};

static struct te_region te_reg[TE_REGIONS] = {
	{ .pa = TE_GPIO_PA, .words = TE_PAGE_WORDS },
	{ .pa = TE_EINT_PA, .words = TE_PAGE_WORDS },
	{ .pa = PANEL_DSI0_PA, .words = TE_DSI_WORDS },
};

static void
panel_te_diag(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t began;
	uint32_t samples = 0;
	uint32_t lines[TE_REGIONS] = { 0, 0, 0 };

	sleep_ms(TE_START_MS);
	te_reg[0].va = ml_io_map(TE_GPIO_PA, 0x1000);
	te_reg[1].va = ml_io_map(TE_EINT_PA, 0x1000);
	te_reg[2].va = P.dsi;

	/* a. the non-zero DSI0 words */
	for (uint32_t w = 0; w < TE_DSI_WORDS; w++) {
		uint32_t v = rd(P.dsi + w * 4U);

		if (v != 0) {
			hakios_say("panel-te: dsi0 +%#05x = %08x\n", w * 4U, v);
		}
	}

	/* b, c. the words whose bits toggle, over TE_SAMPLES reads */
	began = now_us();
	for (uint32_t i = 0; i < TE_SAMPLES && now_us() - began < TE_DEADLINE_US; i++) {
		for (unsigned r = 0; r < TE_REGIONS; r++) {
			struct te_region *g = &te_reg[r];

			for (uint32_t w = 0; w < g->words; w++) {
				uint32_t cur = rd(g->va + w * 4U);

				if (i > 0) {
					uint32_t d = cur ^ g->prev[w];

					if (d != 0) {
						g->tog[w] |= d;
						g->edges[w]++;
						if ((cur & d) != 0) {
							g->rise[w]++;
						}
					}
				}
				g->prev[w] = cur;
			}
		}
		samples++;
		if (i + 1 < TE_SAMPLES) {
			sleep_us(TE_STEP_US);
		}
	}

	/* d. report */
	for (unsigned r = 0; r < TE_REGIONS; r++) {
		struct te_region *g = &te_reg[r];

		for (uint32_t w = 0; w < g->words && lines[r] < TE_LINES; w++) {
			if (g->tog[w] != 0) {
				lines[r]++;
				hakios_say("panel-te: %#llx bits_toggled=%08x edges=%u high=%u/%u\n",
				    (unsigned long long)(g->pa + w * 4U), g->tog[w], g->edges[w], g->rise[w], samples);
			}
		}
	}
	hakios_say("panel-te: %u samples in %u us\n", samples, (uint32_t)(now_us() - began));
	hakios_say("panel-te: done\n");
	thread_terminate_self();
}

/* Started from the driver list: only on klimt, and not with boot-arg panel_sync=0 */
void
hakios_panel_init(void)
{
	DTEntry chosen;
	const void *value;
	unsigned int size;
	uint64_t pa;
	uint32_t sync = 1;
	thread_t thread;

	if (PE_parse_boot_argn("panel_sync", &sync, sizeof(sync)) && sync == 0) {
		hakios_say("panel: off (panel_sync=0): the shim triggers the panel\n");
		return;
	}
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "darwin-board", &value, &size) != kSuccess ||
	    size != sizeof("klimt") || memcmp(value, "klimt", sizeof("klimt")) != 0) {
		return;
	}
	if (SecureDTGetProperty(chosen, "hakios,refresh-ctl", &value, &size) != kSuccess || size != sizeof(pa)) {
		return;
	}
	memcpy(&pa, value, sizeof(pa));
	P.ctl = ml_io_map(pa & ~0xFFFULL, 0x1000) + (vm_offset_t)(pa & 0xFFFULL);
	if (rd(P.ctl) != PANEL_CTL_MAGIC) {
		hakios_say("panel: no refresh control word at %#llx: the shim triggers the panel\n", (unsigned long long)pa);
		return;
	}
	for (unsigned i = 0; i < 3; i++) {
		P.trigger[i] = ml_io_map(panel_trigger_block[i], 0x1000) + PANEL_TRIGGER_OFF;
	}
	P.dsi = ml_io_map(PANEL_DSI0_PA, 0x1000);
	P.stats_next_us = now_us() + PANEL_STATS_US;
	P.beat = rd(P.ctl + PANEL_CTL_BEAT);
	if (kernel_thread_start(panel_timer, NULL, &thread) != KERN_SUCCESS) {
		hakios_say("panel: no timer thread: the shim triggers the panel\n");
		return;
	}
	thread_deallocate(thread);
	lck_mtx_lock(&panel_mtx);
	/* a transfer the shim started is let finish before the first trigger of ours (bounded: 100 steps of 200 us) */
	for (unsigned i = 0; i < 100 && panel_busy(); i++) {
		sleep_us(PANEL_POLL_US);
	}
	wr(P.ctl + PANEL_CTL_OWNS, 1);
	P.on = true;
	lck_mtx_unlock(&panel_mtx);
	hakios_say("panel: Darwin triggers the panel (the shim kicks the watchdog only)\n");
	if (kernel_thread_start(panel_te_diag, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
