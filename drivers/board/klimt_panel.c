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
 * Tearing: each trigger waits for the panel's TE line (GPIO 89, bit 25 of the word at 0x1002d220) to rise, so the
 * transfer starts at the beginning of the panel's refresh, not in the middle of one. The line rises every 8316 us and
 * stays high for about 163 us. The wait is bounded (10 ms); on timeout the trigger goes anyway and te_misses counts it.
 * Boot-arg panel_te=0 turns the wait off.
 *
 * Only on klimt (darwin-board "klimt" and /chosen/hakios,refresh-ctl, which the shim publishes); boot-arg panel_sync=0
 * keeps the old behaviour. Statistics every 5 s, at most 24 lines. Every wait is bounded by a count and a deadline.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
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
extern void thread_set_thread_name(thread_t thread, const char *name);

/* Called by the framebuffer (drivers/iokit/MiniIOMobileFramebuffer.cpp) */
bool hakios_panel_frame_begin(uint32_t us_max);
void hakios_panel_frame_end(bool held);
bool hakios_panel_active(void);
void hakios_panel_init(void);
bool hakios_panel_db_wanted(void);
void hakios_panel_db_attach(uint8_t * front, uint8_t * back, uint64_t back_pa);
uint8_t * hakios_panel_back_buffer(void);
uint64_t hakios_panel_back_pa(void);
bool hakios_panel_te_ticks(uint64_t *last_rise_abs, uint64_t *period_us);
uint8_t * hakios_panel_async_wait_back(uint32_t us_max);
void hakios_panel_async_commit(void);
bool hakios_panel_show_direct(uint64_t pa, const void * pixels, size_t bytes, bool force);
bool hakios_panel_direct_proven(void);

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
#define PANEL_XFER_US           7600ULL         /* frame_begin() takes a transfer as over this long after its trigger (measured 7.2-7.45 ms) */
#define PANEL_BUSY_DIAG_US      30000ULL        /* the one-shot busy-spin diagnostic's window after a trigger */
#define PANEL_BUSY_DIAG_READS   1000000U        /* ... and its read bound */
#define PANEL_NEVER_BUSY        20U             /* transfers with no busy bit seen, before the fallback */
#define PANEL_TIMER_MS          250U
#define PANEL_TEXT_MS           30U             /* the timer's step, and its period while the text console draws */
extern uint32_t hakios_vc_text_drawn;
#define PANEL_STATS_US          5000000ULL
#define PANEL_STATS_LINES       24U
#define PANEL_TE_OFF            0x220U          /* the TE word in the pinctrl "gpio" page (0x1002d000) */
#define PANEL_TE_BIT            25U             /* GPIO 89 = word bit 89 - 64 */
#define PANEL_TE_PERIOD_US      8316ULL         /* 120.25 Hz */
#define PANEL_TE_LEAD_US        300ULL          /* the sleep before the predicted edge ends this far before it */
#define PANEL_TE_DEADLINE_US    10000ULL        /* a wait for the edge gives up after this */
#define PANEL_TE_MAX_READS      4000000U        /* ... or after this many reads */
#define PANEL_ASYNC_WAIT_US     16000U          /* transfer wait budget inside async presenter thread */

static LCK_GRP_DECLARE(panel_grp, "hakios-panel");
static LCK_MTX_DECLARE(panel_mtx, &panel_grp);
static LCK_MTX_DECLARE(panel_async_mtx, &panel_grp);    /* never nested with panel_mtx */

/*
 * Double buffering (boot-arg panel_db, default on): the display engine scans out the address held in one register. The
 * scan reads the first page of each display block below (the OVL, RDMA, MUTEX and WDMA units of the MT6991 display; the
 * addresses are from hakios-klimt/dumps/phone.dts) for the boot framebuffer's address. Exactly one hit: that register
 * (LSB) and the one with its bits 32..35 (MSB, PANEL_DB_MSB_OFF on) get the second framebuffer's address at each flip, MSB first. The
 * second framebuffer is below 4 GB (PANEL_DB_BACK_PA), so the MSB register is written as 0. Read-only scan: 24 pages,
 * 1024 words a page, and a deadline.
 */
#define PANEL_DB_FB_PA          0xFC990000U     /* the boot framebuffer, the address scanned out at boot */
#define PANEL_DB_PITCH          0x1400U         /* its row: 1280 pixels of 4 bytes */
#define PANEL_DB_PAGES          24U
#define PANEL_DB_WORDS          1024U           /* a page of 32-bit registers */
#define PANEL_DB_NEAR           16U             /* words either side of a hit looked at for the row pitch */
#define PANEL_DB_LOGS           16U             /* hits said, at most */
#define PANEL_DB_DEADLINE_US    50000ULL
/*
 * MediaTek's own driver for this chip (mediatek_v2/mtk_disp_ovl_exdma.c, is_support_34bits): a layer's address is at 0xf40,
 * its compressed header's at 0xf44, and the high bits of both at 0xf4c, the address's in bits 0..3, the header's in 8..11.
 * (The high bits went to 0xf44 once: with fb_direct the panel read another 4 GB, all black.)
 */
#define PANEL_DB_MSB_OFF        0xCU
#define PANEL_DB_MSB_MASK       0xFU
#define PANEL_DB_PA_LIMIT       (1ULL << 36)    /* the second framebuffer's address must be below this */
#define PANEL_DB_TRIAL_US       2000000ULL      /* the first 2 s from the first flip: a timeout or a readback mismatch switches db off */
/*
 * The second framebuffer: 16 MB at 0xC0200000 (2 MB aligned, below 4 GB, so the MSB register is 0). Chosen from the
 * phone's /proc/iomem (System RAM 0xc0200000-0xe4ffffff) and hakios-klimt/dumps/phone.dts: the only reserved-memory
 * entries near it are mm_ccu at 0xc0000000-0xc01fffff (below) and consys at 0xe5000000 (above). XNU's RAM is
 * 0x202000000 and up, so XNU never allocates it. The framebuffer needs 14192640 bytes (1280 * 2772 * 4).
 */
#define PANEL_DB_BACK_PA        0xC0200000ULL
#define PANEL_DB_BACK_SIZE      0x1000000ULL
static const uint64_t panel_db_block[PANEL_DB_PAGES] = {
	0x32800000ULL,                                  /* ovlsys_config */
	0x32830000ULL, 0x32850000ULL, 0x32860000ULL, 0x32870000ULL, 0x32880000ULL,      /* ovl0 exdma0, 2..9 */
	0x32890000ULL, 0x328a0000ULL, 0x328b0000ULL, 0x328c0000ULL,
	0x32970000ULL, 0x32980000ULL, 0x32990000ULL, 0x329a0000ULL, 0x329b0000ULL, 0x329c0000ULL,  /* ovl0 outproc0..5 */
	0x32170000ULL,                                  /* mdp_rdma0 */
	0x329d0000ULL,                                  /* ovl0 rsz0 */
	0x325a0000ULL, 0x325d0000ULL, 0x329f0000ULL,    /* wdma1, wdma4, wdma0 */
	0x32020000ULL, 0x32420000ULL, 0x32820000ULL,    /* mutex0 (the three mutexes) */
};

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
	bool te_on;             /* triggers wait for the TE rising edge (boot-arg panel_te, default on) */
	vm_offset_t te;         /* the TE word, mapped */
	uint64_t te_last_us;    /* when the last rising edge was seen (0: none yet) */
	uint64_t te_last_abs;   /* mach_absolute_time() of the last TE rising edge (atomic release/acquire) */
	uint64_t te_wait_sum, te_wait_max;      /* how long a trigger waited for the edge (us) */
	uint32_t te_waits;
	uint32_t te_misses;     /* waits that ran out before the edge */
	uint32_t ended_busy;    /* frame_begin() waits that ended with the busy bit seen clear */
	uint32_t ended_time;    /* ... that ended PANEL_XFER_US after their trigger, busy bit or not */
	bool busy_diag;         /* the one-shot busy-bit diagnostic is armed (boot-arg panel_te_diag=1) */
	bool probed;            /* panel_enabled_locked() ran: P.ctl is set when the panel is enabled */
	bool db_scanned;        /* panel_db_once_locked() ran: the scan happens once, from whichever caller asks first */
	bool db_hit;            /* the scan found exactly one register holding the boot framebuffer's address (boot-arg panel_db) */
	vm_offset_t db_reg;     /* that register (the address LSB, bits 0..31), mapped */
	vm_offset_t db_msb;     /* the register with bits 32..35 of it (its bits 0..3), mapped: 0 while the boot framebuffer is shown */
	bool db_on;             /* two framebuffers attached: each present flips the panel to the one not read so far */
	uint64_t db_trial_until_us;     /* 0 until the first flip; then first flip + PANEL_DB_TRIAL_US: until then a timeout or a readback mismatch switches db off */
	uint8_t * db_va[2];     /* the two framebuffers, [0] the boot one (scanned at init), [1] the second */
	uint64_t db_pa[2];      /* their physical addresses (the second one below 2^36, 4 KB aligned) */
	uint32_t db_cur;        /* the one the panel reads: index into db_va and db_pa */
	bool clear;             /* the last frame_begin() ended with the transfer in flight over (not timed out) */
	bool async_on;          /* async double-buffer presenter thread active (boot-arg panel_async, default on) */
	bool pending_flip;      /* guarded by panel_async_mtx (atomic mirror for panel_timer) */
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
	    "ended busy=%u time=%u timeout=%u%s; db=%s; te_waits avg %u max %u us, te_misses %u%s\n", P.frames,
	    (uint32_t)(P.xfer_sum / frames), (uint32_t)P.xfer_max, P.seen, P.blind, (uint32_t)(P.wait_sum / waits),
	    (uint32_t)P.wait_max, P.ended_busy, P.ended_time, P.timeouts,
	    P.fallback ? "; spaced (no busy bit)" : "", P.db_on ? "on" : "off",
	    (uint32_t)(P.te_wait_sum / (P.te_waits ? P.te_waits : 1)),
	    (uint32_t)P.te_wait_max, P.te_misses, P.te_on ? "" : " (te off)");
}

/*
 * Waits, lock held, for the TE line's rising edge (at most PANEL_TE_DEADLINE_US and PANEL_TE_MAX_READS reads). The
 * next edge is predicted from the last one seen; the wait sleeps until just before it, then spins. The spin needs the
 * line low before it counts a rise, so a start in the high pulse waits for the next one. On timeout the trigger
 * goes anyway and te_misses counts it.
 */
static void
panel_te_wait_locked(void)
{
	uint64_t began = now_us();
	uint64_t deadline = began + PANEL_TE_DEADLINE_US;
	uint64_t predicted = 0;
	uint64_t rise = 0;
	uint64_t rise_abs = 0;
	uint32_t reads = 0;
	bool armed = false;

	P.te_waits++;
	if (P.te_last_us != 0) {
		/* move the prediction on by whole periods to the first edge at or after the start of this wait */
		predicted = P.te_last_us + PANEL_TE_PERIOD_US;
		if (predicted < began) {
			predicted += ((began - predicted) / PANEL_TE_PERIOD_US) * PANEL_TE_PERIOD_US;
		}
		if (predicted > began + PANEL_TE_LEAD_US) {
			sleep_us((uint32_t)(predicted - PANEL_TE_LEAD_US - began));
		}
	}
	for (;;) {
		uint64_t now = now_us();
		uint32_t v;

		if (now >= deadline || reads >= PANEL_TE_MAX_READS) {
			break;
		}
		v = rd(P.te);
		reads++;
		if (((v >> PANEL_TE_BIT) & 1U) == 0) {
			armed = true;
		} else if (armed) {
			rise_abs = mach_absolute_time();
			rise = now;
			break;
		}
	}
	{
		uint64_t waited = now_us() - began;

		P.te_wait_sum += waited;
		P.te_wait_max = waited > P.te_wait_max ? waited : P.te_wait_max;
	}
	if (rise != 0) {
		P.te_last_us = rise;
		__atomic_store_n(&P.te_last_abs, rise_abs, __ATOMIC_RELEASE);
	} else {
		P.te_misses++;
	}
}

/*
 * One-shot diagnostic (boot-arg panel_te_diag=1): busy-spins DSI0 bit 31 for 30 ms after a trigger and logs when it went
 * high and when it went low, relative to the trigger (panel-busy:). Sets saw_busy if it sees the bit high. Lock held.
 */
static void
panel_busy_diag(uint64_t sent)
{
	uint64_t rise_us = 0, fall_us = 0;
	uint32_t reads = 0, changes = 0;
	bool high = false, rose = false, fell = false;

	for (;;) {
		uint64_t now = now_us();
		bool b;

		if (now - sent >= PANEL_BUSY_DIAG_US || reads >= PANEL_BUSY_DIAG_READS) {
			break;
		}
		b = panel_busy();
		reads++;
		if (b != high) {
			changes++;
			high = b;
			if (b && !rose) {
				rose = true;
				rise_us = now - sent;
				P.saw_busy = true;
			} else if (!b && rose && !fell) {
				fell = true;
				fall_us = now - sent;
			}
		}
	}
	if (fell) {
		hakios_say("panel-busy: bit31 high at %u us, low at %u us after the trigger (%u reads, %u changes)\n",
		    (uint32_t)rise_us, (uint32_t)fall_us, reads, changes);
	} else if (rose) {
		hakios_say("panel-busy: bit31 high at %u us, still high at %u us (%u reads)\n",
		    (uint32_t)rise_us, (uint32_t)PANEL_BUSY_DIAG_US, reads);
	} else {
		hakios_say("panel-busy: bit31 never high in %u us (%u reads)\n", (uint32_t)PANEL_BUSY_DIAG_US, reads);
	}
}

/* Trigger the panel: the transfer of what the framebuffer holds now. Lock held; the previous one is over. */
static void
panel_present(void)
{
	uint64_t now;

	if (P.te_on) {
		panel_te_wait_locked();
	}
	for (unsigned i = 0; i < 3; i++) {
		wr(P.trigger[i], 1);
	}
	wr(P.dsi + PANEL_DSI0_START, 0);
	wr(P.dsi + PANEL_DSI0_START, 1);
	now = now_us();
	/* the trigger time: frame_begin() measures the transfer in flight from here */
	P.sent_us = P.presented_us = now;
	P.inflight = true;
	P.saw_busy = false;
	P.frames++;
	if (P.busy_diag) {
		P.busy_diag = false;
		panel_busy_diag(now);
	}
	/* the busy bit rises a little after the trigger: looked for here, bounded */
	for (unsigned i = 0; i < PANEL_PRESENT_POLLS && !P.saw_busy; i++) {
		if (panel_busy()) {
			P.saw_busy = true;
		} else {
			sleep_us(PANEL_PRESENT_POLL_US);
		}
	}
}

/*
 * Wait, lock held, for the transfer in flight to be over: at most us_max, then carry on regardless. It is over when the
 * busy bit has been seen and reads clear, or PANEL_XFER_US (PANEL_FALLBACK_US when the busy bit is not used) after its
 * trigger, whichever is first. The wait sleeps in steps of PANEL_POLL_US between checks and never polls to the timeout
 * once the transfer's time has passed.
 */
static void
panel_wait_locked(uint32_t us_max)
{
	uint64_t began = now_us();
	uint64_t deadline = began + us_max;
	uint32_t polls = us_max / PANEL_POLL_US + 1;
	bool clear = true;

	P.waits++;
	if (P.inflight) {
		uint64_t xfer_us = P.fallback ? PANEL_FALLBACK_US : PANEL_XFER_US;
		uint64_t target = P.sent_us + xfer_us;
		enum { END_BUSY, END_TIME, END_TIMEOUT } how = END_TIMEOUT;
		uint64_t now = began;

		for (uint32_t i = 0; i < polls; i++) {
			uint64_t step = PANEL_POLL_US;

			now = now_us();
			if (P.saw_busy && !panel_busy()) {
				how = END_BUSY;
				break;
			}
			if (now >= target) {
				how = END_TIME;
				break;
			}
			if (now >= deadline) {
				break;
			}
			/* sleep no longer than the step, the time left to the transfer's end, or the outer deadline */
			if (target - now < step) {
				step = target - now;
			}
			if (deadline - now < step) {
				step = deadline - now;
			}
			sleep_us((uint32_t)step);
		}
		switch (how) {
		case END_BUSY:
			P.ended_busy++;
			break;
		case END_TIME:
			P.ended_time++;
			break;
		default:
			P.timeouts++;
			break;
		}
		panel_transfer_end(now);
		clear = how != END_TIMEOUT;
	}
	{
		uint64_t waited = now_us() - began;

		P.wait_sum += waited;
		P.wait_max = waited > P.wait_max ? waited : P.wait_max;
	}
	P.clear = clear;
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

/* The scanout address: the MSB register first, then the LSB one (the one scanned at boot). Lock held. */
static void
panel_db_write_locked(uint64_t pa)
{
	wr(P.db_msb, (rd(P.db_msb) & ~PANEL_DB_MSB_MASK) | (uint32_t)(pa >> 32));
	wr(P.db_reg, (uint32_t) pa);
}

/* Double buffering off: the boot framebuffer's address is written back, MSB first. Lock held. */
static void
panel_db_disable_locked(const char *why)
{
	P.db_on = false;
	P.db_cur = 0;
	panel_db_write_locked(P.db_pa[0]);
	hakios_say("panel-db: disabled (%s)\n", why);
}

/* Flip double-buffer register (when clear), trigger panel present, and emit periodic stats. Lock held. */
static void
panel_flip_and_present_locked(void)
{
	if (P.db_on && P.clear) {
		/* the transfer in flight is over (the lock is held): the panel reads the other framebuffer from this trigger on */
		bool trial;
		uint64_t pa;

		if (P.db_trial_until_us == 0) {
			/* the first flip starts the trial: the readbacks of the next PANEL_DB_TRIAL_US are checked and said */
			P.db_trial_until_us = now_us() + PANEL_DB_TRIAL_US;
		}
		trial = now_us() < P.db_trial_until_us;
		P.db_cur ^= 1;
		pa = P.db_pa[P.db_cur];
		/* the back buffer's write-combined stores are drained before the engine is told the new address */
		__builtin_arm_dsb(0xF);
		panel_db_write_locked(pa);
		if (trial) {
			uint32_t lsb = rd(P.db_reg);
			uint32_t msb = rd(P.db_msb) & PANEL_DB_MSB_MASK;
			bool match = lsb == (uint32_t) pa && msb == (uint32_t)(pa >> 32);

			hakios_say("panel-db: flip readback lsb=%#x msb=%#x, wanted %#x %#x%s\n", lsb, msb, (uint32_t) pa,
			    (uint32_t)(pa >> 32), match ? "" : " MISMATCH");
			if (!match) {
				panel_db_disable_locked("readback mismatch");
			}
		}
	} else if (P.db_on && !P.clear && now_us() < P.db_trial_until_us) {
		/* the transfer in flight never ended within its wait, in the trial: the flips are not trusted */
		panel_db_disable_locked("transfer busy bit did not end");
	}
	panel_present();
	panel_stats();
}

/* The framebuffer is written: trigger the panel with it, and release the lock taken by hakios_panel_frame_begin(). */
void
hakios_panel_frame_end(bool held)
{
	if (!held) {
		return;
	}
	panel_flip_and_present_locked();
	lck_mtx_unlock(&panel_mtx);
}

/* Returns exact mach_absolute_time() of the last TE rising edge and its period in us (false if unavailable). */
bool
hakios_panel_te_ticks(uint64_t *last_rise_abs, uint64_t *period_us)
{
	uint64_t t;

	if (!P.on || !P.te_on) {
		return false;
	}
	t = __atomic_load_n(&P.te_last_abs, __ATOMIC_ACQUIRE);
	if (t == 0) {
		return false;
	}
	*last_rise_abs = t;
	*period_us = PANEL_TE_PERIOD_US;
	return true;
}

/*
 * Wait until any previous async present has flipped and started on the wire (releasing the opposite buffer for CPU writes),
 * then return the non-displayed panel back buffer VA. Returns NULL when async double-buffering is off or timed out.
 */
uint8_t *
hakios_panel_async_wait_back(uint32_t us_max)
{
	uint64_t delta, deadline;
	uint8_t * back = NULL;

	if (!P.on || !P.async_on || !P.db_on) {
		return NULL;
	}
	nanoseconds_to_absolutetime((uint64_t)us_max * NSEC_PER_USEC, &delta);
	deadline = mach_absolute_time() + delta;
	lck_mtx_lock(&panel_async_mtx);
	while (P.pending_flip) {
		if (lck_mtx_sleep_deadline(&panel_async_mtx, LCK_SLEEP_DEFAULT, (event_t)&P.pending_flip,
		    THREAD_UNINT, deadline) == THREAD_TIMED_OUT) {
			break;
		}
	}
	if (!P.pending_flip && P.db_on) {
		back = P.db_va[P.db_cur ^ 1];
	}
	lck_mtx_unlock(&panel_async_mtx);
	return back;
}

/* Signal the async presenter thread to wait for previous DSI transfer, flip to the new buffer, and trigger DSI0 on TE. */
void
hakios_panel_async_commit(void)
{
	__builtin_arm_dsb(0xF);
	lck_mtx_lock(&panel_async_mtx);
	__atomic_store_n(&P.pending_flip, true, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&P.pending_flip);
	lck_mtx_unlock(&panel_async_mtx);
}

/*
 * A frame shown without a copy: the panel reads it at pa itself (one physical piece, the framebuffers' pitch). Waits for
 * the flip handed over before and for the transfer in flight, so on return the panel reads nothing shown before, and the
 * frame at pa has to stay as it is until the next frame is triggered (the timer may show it again). False: not shown,
 * nothing changed. An address the register does not read back, or DIRECT_LATE transfers in a row that do not end,
 * switch this off for good.
 *
 * It is proven first, by the panel's own checksum of what it was sent (OVL0_OUTPROC0, the last block of the overlay on the
 * main screen's path): a frame copied into the framebuffer below 4 GB is sent twice, then the same frame from pa. The two
 * copies must have one sum, and it is good when pa has it too, for DIRECT_GOOD_WANTED different frames. Another sum
 * DIRECT_BAD_MOST times, or no sum to go by in DIRECT_TRIES: off, and every frame is copied as before. `force`: no proof asked.
 */
#define DIRECT_LATE             3U
#define DIRECT_GOOD_WANTED      3U
#define DIRECT_BAD_MOST         2U
#define DIRECT_TRIES            40U
#define DIRECT_TRY_US           300000ULL       /* between two tries: each takes four transfers */
#define PANEL_OUTPROC_PA        0x32970000ULL   /* phone.dts: disp-ovl0-outproc0 */
#define PANEL_OUTPROC_TRIG      0x00CU
#define PANEL_OUTPROC_CRC       0x100U
#define PANEL_OUTPROC_CRC_EN    (1U << 8)       /* where the overlay before it has it (DISP_REG_OVL_TRIG); tried only if the sum reads 0 */
static bool panel_direct_off, panel_direct_good;

/* Does the panel read the frames of XNU's memory right, as far as is known? Then nothing needs their pixels on the CPU. */
bool
hakios_panel_direct_proven(void)
{
	return panel_direct_good && !panel_direct_off;
}

/* The frame at pa is sent, and its transfer waited for: what the overlay's end says its sum is (0: not over in time). Lock held. */
static uint32_t
panel_direct_sum_locked(vm_offset_t outproc, uint64_t pa)
{
	__builtin_arm_dsb(0xF);
	panel_db_write_locked(pa);
	panel_present();
	panel_wait_locked(PANEL_ASYNC_WAIT_US);
	return P.clear ? rd(outproc + PANEL_OUTPROC_CRC) : 0U;
}

/* One try of the proof, the panel idle and nothing handed over. The frame is on the panel afterwards, from the framebuffer. Lock held. */
static void
panel_direct_try_locked(uint64_t pa, const void * pixels, size_t bytes)
{
	static vm_offset_t outproc;
	static unsigned tries, good, bad, unlike;
	static uint32_t last;
	static uint64_t next_us;
	volatile uint64_t * to = (volatile uint64_t *)(void *)P.db_va[P.db_cur ^ 1];
	const uint64_t * from = pixels;
	uint64_t copy = P.db_pa[P.db_cur ^ 1], now = now_us();
	uint32_t before, one, two, own;

	if (now < next_us) {
		return;
	}
	next_us = now + DIRECT_TRY_US;
	if (outproc == 0) {
		outproc = ml_io_map((vm_offset_t)PANEL_OUTPROC_PA, 0x1000);
	}
	tries++;
	before = rd(outproc + PANEL_OUTPROC_CRC);
	for (size_t i = 0; i < bytes / sizeof(*from); i++) {
		to[i] = from[i];
	}
	one = panel_direct_sum_locked(outproc, copy);
	two = panel_direct_sum_locked(outproc, copy);
	own = panel_direct_sum_locked(outproc, pa);
	(void)panel_direct_sum_locked(outproc, copy);
	P.db_cur ^= 1;
	if (one == 0 && two == 0) {
		if (tries == 1) {
			wr(outproc + PANEL_OUTPROC_TRIG, rd(outproc + PANEL_OUTPROC_TRIG) | PANEL_OUTPROC_CRC_EN);
		}
	} else if (one != two) {
		unlike++;
	} else if (own != one) {
		bad++;
	} else if (one != last) {
		good++;
		last = one;
	}
	if (tries <= 4 || own != one || good >= DIRECT_GOOD_WANTED) {
		hakios_say("panel-direct: try %u at %#llx: the sum before %#x, copied %#x and %#x, by itself %#x (good %u, bad %u, unlike %u)\n",
		    tries, (unsigned long long)pa, before, one, two, own, good, bad, unlike);
	}
	if (good >= DIRECT_GOOD_WANTED) {
		panel_direct_good = true;
		hakios_say("panel-direct: proven, the panel reads the frames themselves\n");
	} else if (bad >= DIRECT_BAD_MOST || tries >= DIRECT_TRIES) {
		panel_direct_off = true;
		hakios_say("panel-direct: off (%s; outproc trig %#x sta %#x en %#x), the frames are copied\n",
		    bad >= DIRECT_BAD_MOST ? "the panel reads something else there" : "no checksum to prove it by",
		    rd(outproc + PANEL_OUTPROC_TRIG), rd(outproc), rd(outproc + 0x20U));
	}
}

bool
hakios_panel_show_direct(uint64_t pa, const void * pixels, size_t bytes, bool force)
{
	static unsigned late, said;
	bool shown = false;

	if (panel_direct_off || pa == 0 || pa >= PANEL_DB_PA_LIMIT || (pa & 0xFFFULL) != 0 ||
	    hakios_panel_async_wait_back(PANEL_ASYNC_WAIT_US) == NULL) {
		return false;
	}
	lck_mtx_lock(&panel_mtx);
	/* (not before the flips themselves have passed their trial: the first frames are copied) */
	if (P.db_on && P.db_trial_until_us != 0 && now_us() >= P.db_trial_until_us) {
		if (!panel_direct_good && !force) {
			panel_wait_locked(PANEL_ASYNC_WAIT_US);
			if (P.clear) {
				panel_direct_try_locked(pa, pixels, bytes);
			}
			lck_mtx_unlock(&panel_mtx);
			return false;
		}
		panel_wait_locked(PANEL_ASYNC_WAIT_US);
		if (P.clear) {
			late = 0;
			__builtin_arm_dsb(0xF);
			panel_db_write_locked(pa);
			if (rd(P.db_reg) == (uint32_t)pa && (rd(P.db_msb) & PANEL_DB_MSB_MASK) == (uint32_t)(pa >> 32)) {
				panel_present();
				panel_stats();
				shown = true;
				if (said++ == 0) {
					hakios_say("panel-direct: the first frame by itself, at %#llx\n", (unsigned long long)pa);
				}
			} else {
				hakios_say("panel-direct: off (%#llx reads back as %#x %#x)\n", (unsigned long long)pa,
				    rd(P.db_msb), rd(P.db_reg));
				panel_db_write_locked(P.db_pa[P.db_cur]);
				panel_direct_off = true;
			}
		} else if (++late >= DIRECT_LATE) {
			hakios_say("panel-direct: off (%u transfers in a row did not end)\n", late);
			panel_direct_off = true;
		}
	}
	lck_mtx_unlock(&panel_mtx);
	return shown;
}

static void
panel_presenter(__unused void *parameter, __unused wait_result_t result)
{
	for (;;) {
		lck_mtx_lock(&panel_async_mtx);
		while (!P.pending_flip) {
			lck_mtx_sleep(&panel_async_mtx, LCK_SLEEP_DEFAULT, (event_t)&P.pending_flip, THREAD_UNINT);
		}
		lck_mtx_unlock(&panel_async_mtx);

		lck_mtx_lock(&panel_mtx);
		panel_wait_locked(PANEL_ASYNC_WAIT_US);
		panel_flip_and_present_locked();
		lck_mtx_unlock(&panel_mtx);

		lck_mtx_lock(&panel_async_mtx);
		__atomic_store_n(&P.pending_flip, false, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&P.pending_flip);
		lck_mtx_unlock(&panel_async_mtx);
	}
}

bool
hakios_panel_active(void)
{
	return P.on;
}

static bool panel_enabled_locked(void);
static bool panel_db_once_locked(void);

/*
 * Whether the framebuffer should get a second buffer for flips: the panel_db scan found the one register. The scan runs
 * here on first call if init has not run it yet (the framebuffer starts before or after klimt_panel init, and either
 * way the scan runs once). False when the panel driver is disabled.
 */
bool
hakios_panel_db_wanted(void)
{
	bool wanted;

	lck_mtx_lock(&panel_mtx);
	wanted = panel_db_once_locked();
	lck_mtx_unlock(&panel_mtx);
	return wanted;
}

/* The framebuffer's two buffers are allocated: front is the boot one (scanned now), back the second. */
void
hakios_panel_db_attach(uint8_t * front, uint8_t * back, uint64_t back_pa)
{
	uint32_t msb;

	if (!P.db_hit || back_pa >= PANEL_DB_PA_LIMIT || (back_pa & 0xFFFULL) != 0) {
		return;
	}
	lck_mtx_lock(&panel_mtx);
	msb = rd(P.db_msb) & PANEL_DB_MSB_MASK;
	if (msb != 0) {
		/* the MSB register does not read 0 with the boot framebuffer shown: the scan's address model is wrong, so no flips */
		lck_mtx_unlock(&panel_mtx);
		hakios_say("panel-db: off (the MSB register reads %#x, not 0)\n", msb);
		return;
	}
	P.db_va[0] = front;
	P.db_va[1] = back;
	P.db_pa[0] = PANEL_DB_FB_PA;
	P.db_pa[1] = back_pa;
	P.db_cur = 0;
	P.db_on = true;
	P.db_trial_until_us = 0;        /* the trial starts at the first flip */
	lck_mtx_unlock(&panel_mtx);
	hakios_say("panel-db: on: two framebuffers, %#llx and %#llx; the register flips at each present\n",
	    (unsigned long long)P.db_pa[0], (unsigned long long)back_pa);
}

/* The second framebuffer's physical address (below 4 GB, 16 MB reserved for it): the framebuffer maps it write-combined. */
uint64_t
hakios_panel_back_pa(void)
{
	return PANEL_DB_BACK_PA;
}

/* The framebuffer the panel is not reading: the one to compose or copy into next (NULL: no double buffering). */
uint8_t *
hakios_panel_back_buffer(void)
{
	return P.db_on ? P.db_va[P.db_cur ^ 1] : NULL;
}

/* Every 250 ms: the heartbeat, and a present when nothing was for that long and the panel is idle. Bounded: one step a period. */
static void
panel_timer(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t text_shown = 0;

	for (;;) {
		uint64_t now;
		uint32_t text = __atomic_load_n(&hakios_vc_text_drawn, __ATOMIC_ACQUIRE);
		uint64_t period_ms = text != text_shown ? PANEL_TEXT_MS : PANEL_TIMER_MS;

		/* the text console paints 30 times a second (osfmk/console/video_console.c): shown as often while it does */
		for (uint32_t slept = 0; slept < period_ms; slept += PANEL_TEXT_MS) {
			sleep_ms(PANEL_TEXT_MS);
			text = __atomic_load_n(&hakios_vc_text_drawn, __ATOMIC_ACQUIRE);
			if (text != text_shown) {
				period_ms = PANEL_TEXT_MS;
			}
		}
		P.beat++;
		wr(P.ctl + PANEL_CTL_BEAT, P.beat);
		lck_mtx_lock(&panel_mtx);
		now = now_us();
		if (!__atomic_load_n(&P.pending_flip, __ATOMIC_ACQUIRE) &&
		    now - P.presented_us >= period_ms * 1000ULL &&
		    (!P.inflight || panel_transfer_over(now - P.sent_us))) {
			if (P.inflight) {
				panel_transfer_end(now);
			}
			panel_present();
			text_shown = text;
		}
		panel_stats();
		lck_mtx_unlock(&panel_mtx);
	}
}

/*
 * One-shot TE diagnostic (panel-te:), read-only, off unless boot-arg panel_te_diag=1. Its own thread, so the timer's
 * presents are not delayed.
 * 8 s after init it measures each candidate word with a busy-spin: no sleep between reads, each read stamped with
 * mach_absolute_time(), for TE_WINDOW_NS, at most TE_MAX_READS reads and TE_DEADLINE_NS. For each bit of the candidate's
 * mask that toggles: rise = rising edges; period = mean time between rising edges (min, max); high = mean high pulse
 * width. DSI0 +0x0c bit 31 (the busy bit) is measured again at 10 s and 20 s after init, while the UI draws.
 */
#define TE_START_MS             8000U
#define TE_REPEAT_MS            10000U
#define TE_REPEAT2_MS           20000U
#define TE_WINDOW_NS            (50ULL * NSEC_PER_MSEC)
#define TE_DEADLINE_NS          (60ULL * NSEC_PER_MSEC)
#define TE_MAX_READS            2000000U
#define TE_MAX_LINES            40U             /* bit lines said, over the whole diagnostic */
#define TE_GPIO_PA              0x1002d000ULL   /* pinctrl "gpio" page */
#define TE_EINT_PA              0x13080000ULL   /* eint-w */
#define TE_DSI0_STATUS_PA       (PANEL_DSI0_PA + PANEL_DSI0_STATUS)

struct te_word {
	uint64_t pa;
	uint32_t mask;                  /* the bits that toggled in an earlier run */
};

static const struct te_word te_words[] = {
	{ 0x1002d120ULL, 0x000e0000U },
	{ 0x1002d200ULL, 0x00000080U },
	{ 0x1002d220ULL, 0x021f8820U },
	{ 0x1002d260ULL, 0x00040011U },
	{ 0x13080a00ULL, 0x00000020U },
	{ 0x13080a04ULL, 0x80010fc0U },
	{ TE_DSI0_STATUS_PA, PANEL_DSI0_BUSY },
};

struct te_bit {
	uint32_t toggles;               /* transitions seen */
	uint32_t rise;                  /* rising edges */
	uint32_t periods;               /* rise-to-rise intervals */
	uint32_t highs;                 /* high pulses that ended */
	uint64_t last_rise;             /* mach ticks */
	uint64_t high_start;            /* mach ticks */
	uint64_t period_sum, period_min, period_max;    /* mach ticks */
	uint64_t high_sum;              /* mach ticks */
};

static vm_offset_t te_va_gpio, te_va_eint;
static uint32_t te_lines;               /* bit lines said */

/* Mapped virtual address of a diagnostic word (the three pages were mapped by panel_te_diag()) */
static vm_offset_t
te_va_of(uint64_t pa)
{
	if ((pa & ~0xFFFULL) == TE_GPIO_PA) {
		return te_va_gpio + (vm_offset_t)(pa & 0xFFFULL);
	}
	if ((pa & ~0xFFFULL) == TE_EINT_PA) {
		return te_va_eint + (vm_offset_t)(pa & 0xFFFULL);
	}
	return P.dsi + (vm_offset_t)(pa - PANEL_DSI0_PA);
}

static uint64_t
te_ticks_to_us(uint64_t ticks)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / NSEC_PER_USEC;
}

/* Busy-spin the word at va for TE_WINDOW_NS, and say each bit of mask that toggled. Bounded by reads and deadline. */
static void
te_measure(vm_offset_t va, uint64_t pa, uint32_t mask)
{
	struct te_bit bit[32] = { { 0 } };
	uint64_t window = 0, deadline = 0;
	uint64_t began, window_end, deadline_at;
	uint32_t reads = 0, prev = 0;

	nanoseconds_to_absolutetime(TE_WINDOW_NS, &window);
	nanoseconds_to_absolutetime(TE_DEADLINE_NS, &deadline);
	began = mach_absolute_time();
	window_end = began + window;
	deadline_at = began + deadline;

	for (uint32_t i = 0; i < TE_MAX_READS; i++) {
		uint64_t t = mach_absolute_time();
		uint32_t v, changed;

		if (t >= window_end || t >= deadline_at) {
			break;
		}
		v = rd(va);
		reads++;
		changed = (i > 0) ? ((v ^ prev) & mask) : 0;
		prev = v;
		if (changed == 0) {
			continue;
		}
		for (unsigned b = 0; b < 32; b++) {
			struct te_bit *s = &bit[b];
			bool high;

			if (((changed >> b) & 1U) == 0) {
				continue;
			}
			high = ((v >> b) & 1U) != 0;
			s->toggles++;
			if (high) {
				if (s->rise > 0) {
					uint64_t p = t - s->last_rise;

					if (s->periods == 0 || p < s->period_min) {
						s->period_min = p;
					}
					if (p > s->period_max) {
						s->period_max = p;
					}
					s->period_sum += p;
					s->periods++;
				}
				s->rise++;
				s->last_rise = t;
				s->high_start = t;
			} else if (s->rise > 0) {
				s->high_sum += t - s->high_start;
				s->highs++;
			}
		}
	}

	for (unsigned b = 0; b < 32; b++) {
		struct te_bit *s = &bit[b];

		if (((mask >> b) & 1U) == 0 || s->toggles == 0) {
			continue;
		}
		if (te_lines >= TE_MAX_LINES) {
			return;
		}
		te_lines++;
		hakios_say("panel-te: %#llx bit%u rise=%u period=%u(min %u max %u)us high=%uus reads=%u\n",
		    (unsigned long long)pa, b, s->rise,
		    s->periods ? (uint32_t)(te_ticks_to_us(s->period_sum) / s->periods) : 0U,
		    (uint32_t)te_ticks_to_us(s->period_min), (uint32_t)te_ticks_to_us(s->period_max),
		    s->highs ? (uint32_t)(te_ticks_to_us(s->high_sum) / s->highs) : 0U, reads);
	}
}

/* Sleep (once, bounded) until `us` after the kernel clock's start: a no-op when that time has passed */
static void
te_sleep_until(uint64_t us)
{
	uint64_t now = now_us();

	if (us > now) {
		sleep_ms((uint32_t)((us - now) / 1000ULL + 1ULL));
	}
}

static void
panel_te_diag(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t t0 = now_us();

	sleep_ms(TE_START_MS);
	te_va_gpio = ml_io_map(TE_GPIO_PA, 0x1000);
	te_va_eint = ml_io_map(TE_EINT_PA, 0x1000);

	for (unsigned i = 0; i < sizeof(te_words) / sizeof(te_words[0]); i++) {
		te_measure(te_va_of(te_words[i].pa), te_words[i].pa, te_words[i].mask);
	}

	te_sleep_until(t0 + TE_REPEAT_MS * 1000ULL);
	hakios_say("panel-te: dsi0 bit31 repeat at %u ms\n", (uint32_t)((now_us() - t0) / 1000ULL));
	te_measure(te_va_of(TE_DSI0_STATUS_PA), TE_DSI0_STATUS_PA, PANEL_DSI0_BUSY);

	te_sleep_until(t0 + TE_REPEAT2_MS * 1000ULL);
	hakios_say("panel-te: dsi0 bit31 repeat at %u ms\n", (uint32_t)((now_us() - t0) / 1000ULL));
	te_measure(te_va_of(TE_DSI0_STATUS_PA), TE_DSI0_STATUS_PA, PANEL_DSI0_BUSY);

	hakios_say("panel-te: done\n");
	thread_terminate_self();
}

/*
 * Whether the klimt panel driver is enabled: boot-arg panel_sync not 0, darwin-board klimt, and the refresh control word
 * (mapped here, into P.ctl) reads back its magic. Done once; later calls return the same answer. Lock held.
 */
static bool
panel_enabled_locked(void)
{
	DTEntry chosen;
	const void *value;
	unsigned int size;
	uint64_t pa;
	uint32_t sync = 1;
	vm_offset_t ctl;

	if (P.probed) {
		return P.ctl != 0;
	}
	P.probed = true;
	if (PE_parse_boot_argn("panel_sync", &sync, sizeof(sync)) && sync == 0) {
		hakios_say("panel: off (panel_sync=0): the shim triggers the panel\n");
		return false;
	}
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "darwin-board", &value, &size) != kSuccess ||
	    size != sizeof("klimt") || memcmp(value, "klimt", sizeof("klimt")) != 0) {
		return false;
	}
	if (SecureDTGetProperty(chosen, "hakios,refresh-ctl", &value, &size) != kSuccess || size != sizeof(pa)) {
		return false;
	}
	memcpy(&pa, value, sizeof(pa));
	ctl = ml_io_map(pa & ~0xFFFULL, 0x1000) + (vm_offset_t)(pa & 0xFFFULL);
	if (rd(ctl) != PANEL_CTL_MAGIC) {
		hakios_say("panel: no refresh control word at %#llx: the shim triggers the panel\n", (unsigned long long)pa);
		return false;
	}
	P.ctl = ctl;
	return true;
}

/*
 * Read-only scan (panel-db:): every word of the 24 pages below is compared with the boot framebuffer's address. Exactly
 * one hit: P.db_hit, and that register is the one flips write. Each hit is said with the row pitch (0x1400) if one is
 * near it. Bounded: the page count, a word count, and a deadline for the whole scan. Maps its own pages, so it needs no
 * other init. Lock held, via panel_db_once_locked().
 */
static void
panel_db_scan(void)
{
	uint32_t hits = 0;
	uint64_t deadline = now_us() + PANEL_DB_DEADLINE_US;
	vm_offset_t first_va = 0;
	bool first_msb = false;         /* the MSB register for the first hit is on the same page */
	bool complete = true;

	for (unsigned p = 0; p < PANEL_DB_PAGES; p++) {
		vm_offset_t va;

		if (now_us() >= deadline) {
			complete = false;
			break;
		}
		va = ml_io_map((vm_offset_t) panel_db_block[p], 0x1000);
		for (unsigned w = 0; w < PANEL_DB_WORDS; w++) {
			uint32_t v = rd(va + (vm_offset_t)(w * 4U));

			if (v != PANEL_DB_FB_PA) {
				continue;
			}
			{
				bool pitch = false;
				uint32_t next = w + 1 < PANEL_DB_WORDS ? rd(va + (vm_offset_t)((w + 1) * 4U)) : 0;

				for (unsigned k = w > PANEL_DB_NEAR ? w - PANEL_DB_NEAR : 0;
				    k < PANEL_DB_WORDS && k <= w + PANEL_DB_NEAR; k++) {
					pitch = pitch || rd(va + (vm_offset_t)(k * 4U)) == PANEL_DB_PITCH;
				}
				if (hits < PANEL_DB_LOGS) {
					hakios_say("panel-db: hit %#llx=%#x next=%#x%s\n",
					    (unsigned long long)(panel_db_block[p] + w * 4U), v, next, pitch ? " pitch 0x1400 near" : "");
				}
				if (hits == 0) {
					first_va = va + (vm_offset_t)(w * 4U);
					first_msb = w + PANEL_DB_MSB_OFF / 4U < PANEL_DB_WORDS;
				}
			}
			hits++;
		}
	}
	if (hits == 1 && complete && first_msb) {
		P.db_hit = true;
		P.db_reg = first_va;
		P.db_msb = first_va + PANEL_DB_MSB_OFF;
		hakios_say("panel-db: one register holds the framebuffer's address: double buffering wanted\n");
	} else {
		hakios_say("panel-db: off (hits=%u%s)\n", hits,
		    !complete ? ", scan cut short" : (hits == 1 && !first_msb) ? ", no MSB word on the page" : "");
	}
}

/*
 * The panel_db scan, once, under panel_mtx: from hakios_panel_db_wanted() or from hakios_panel_init(), whichever runs
 * first; the other reuses P.db_hit. False when the scan is off (boot-arg panel_db=0) or the panel driver is disabled.
 */
static bool
panel_db_once_locked(void)
{
	uint32_t arg = 1;

	if (P.db_scanned) {
		return P.db_hit;
	}
	P.db_scanned = true;
	if (PE_parse_boot_argn("panel_db", &arg, sizeof(arg)) && arg == 0) {
		hakios_say("panel-db: off (panel_db=0)\n");
		return false;
	}
	if (!panel_enabled_locked()) {
		return false;
	}
	panel_db_scan();
	return P.db_hit;
}

/* Started from the driver list: only on klimt, and not with boot-arg panel_sync=0 */
void
hakios_panel_init(void)
{
	uint32_t te_arg = 1;
	uint32_t async_arg = 1;
	uint32_t diag = 0;
	thread_t thread;

	lck_mtx_lock(&panel_mtx);
	if (!panel_enabled_locked()) {
		lck_mtx_unlock(&panel_mtx);
		return;
	}
	lck_mtx_unlock(&panel_mtx);
	for (unsigned i = 0; i < 3; i++) {
		P.trigger[i] = ml_io_map(panel_trigger_block[i], 0x1000) + PANEL_TRIGGER_OFF;
	}
	P.dsi = ml_io_map(PANEL_DSI0_PA, 0x1000);
	if (PE_parse_boot_argn("panel_te", &te_arg, sizeof(te_arg)) && te_arg == 0) {
		P.te_on = false;
	} else {
		P.te_on = true;
		P.te = ml_io_map(TE_GPIO_PA, 0x1000) + (vm_offset_t)PANEL_TE_OFF;
	}
	P.stats_next_us = now_us() + PANEL_STATS_US;
	P.beat = rd(P.ctl + PANEL_CTL_BEAT);
	P.busy_diag = PE_parse_boot_argn("panel_te_diag", &diag, sizeof(diag)) && diag != 0;
	if (kernel_thread_start(panel_timer, NULL, &thread) != KERN_SUCCESS) {
		hakios_say("panel: no timer thread: the shim triggers the panel\n");
		return;
	}
	thread_deallocate(thread);
	(void)PE_parse_boot_argn("panel_async", &async_arg, sizeof(async_arg));
	if (async_arg != 0 && kernel_thread_start(panel_presenter, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "klimt-panel-presenter");
		thread_deallocate(thread);
		P.async_on = true;
	}
	lck_mtx_lock(&panel_mtx);
	/* a transfer the shim started is let finish before the first trigger of ours (bounded: 100 steps of 200 us) */
	for (unsigned i = 0; i < 100 && panel_busy(); i++) {
		sleep_us(PANEL_POLL_US);
	}
	wr(P.ctl + PANEL_CTL_OWNS, 1);
	P.on = true;
	(void) panel_db_once_locked();  /* the scan, unless the framebuffer's start already ran it (its result is kept) */
	lck_mtx_unlock(&panel_mtx);
	hakios_say("panel: Darwin triggers the panel (the shim kicks the watchdog only); TE wait %s; async=%s\n",
	    P.te_on ? "on" : "off (panel_te=0)", P.async_on ? "on" : "off");
	if (PE_parse_boot_argn("panel_te_diag", &diag, sizeof(diag)) && diag != 0 &&
	    kernel_thread_start(panel_te_diag, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
