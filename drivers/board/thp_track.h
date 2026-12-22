/*
 * The fingers on a raw capacitance panel, frame after frame (goodix_mtk.c's THP mode), apart from the hardware so that it
 * is tested on the host (workbench/thp_track_test.c). thp_position.h says where one finger is; this says which there are.
 *
 * What was seen on the panel (klimt's logs), and what is made of it:
 *   - a finger that writes is light, and in the display's noise it fades for a frame or two: the stroke was cut there (a
 *     line drawn in Notes had gaps). So a place where a finger is already down needs less to be one, and one that has moved
 *     is let go of after three frames without it.
 *   - a finger lowers the nodes under it (400 to 900 of 10000), never raises them; the display's noise goes both ways, up to
 *     370, over many nodes at once. So only what is below the baseline can be a finger, it is held against the nodes around
 *     it, and how far those are above their own middle says how loud the noise is there: a press has to be louder. (Not the
 *     loudest of the whole panel: noise in some rows then swallowed three light taps of four in all the others.)
 *   - for one frame two places of one loud row can look pressed. Two new presses at once, or one in a loud frame, are
 *     believed when the next frame has them too.
 *   - a hand laid down lowers a part of the panel, by no more than a finger does. No baseline is taken of it.
 *   - two thumbs overlap in time when one types: each has its own contact. With one contact for the panel the second tap was
 *     a jump of the first, and no key was pressed.
 *   - now and then a frame is not one of the panel at all: the chip's other scan mode (half the nodes thousands lower, for
 *     the first seconds), or nonsense. Nothing is learnt from it, least of all a baseline: one was once mended from such a
 *     frame on the spot, and the phone pressed 1060 times by itself. The caller takes a new baseline from several frames.
 *   - a node whose baseline is wrong all the same looks like a finger that never moves: the baseline goes on following the
 *     panel away from the fingers, and a press that has not moved for THP_STILL_US is taken into it.
 */
#ifndef BOARD_THP_TRACK_H
#define BOARD_THP_TRACK_H

#include <stdbool.h>
#include <stdint.h>

#include "thp_position.h"

#define THP_T_ROWS      18
#define THP_T_COLS      39
#define THP_T_NODES     (THP_T_ROWS * THP_T_COLS)
#define THP_FINGERS     4               /* (five held fingers end the run: input.c) */
#define THP_PEAKS       8
#define THP_PRESS       240             /* a press: this far below the nodes around it, in two frames ... */
#define THP_PRESS_NOW   400             /* ... or this far in one */
#define THP_NOISE_OVER  60              /* and this much more than the noise of the frame */
#define THP_HOLD        150             /* a finger that is down stays so to here */
#define THP_KEEP        130             /* ... and where it was, or was going, to here: a light stroke fades and comes back */
#define THP_LIFT_AT_ONCE 60             /* a tap whose place is as empty as this has lifted; others in two frames */
#define THP_SPOILT      (THP_T_NODES / 8) /* more nodes than this far off: no fingers */
#define THP_FAR         350
#define THP_BROAD       30
#define THP_RESTING     1200            /* frames, some 20 s */
#define THP_HAND_LEAST  500
#define THP_HAND_DEEP   1600            /* a hand is not deeper than this */
#define THP_REACH       (5 * THP_UNIT)  /* a finger's way in one frame of THP_FRAME_US */
#define THP_REACH_MAX   (12 * THP_UNIT)
#define THP_FRAME_US    15000
#define THP_TAP_TRAVEL  THP_UNIT
#define THP_STILL_US    10000000ULL

enum thp_event { THP_DOWN, THP_MOVE, THP_UP };
typedef void thp_event_fn(enum thp_event event, unsigned finger, int32_t row, int32_t col, int32_t strength);

struct thp_finger {
	bool down, pending;             /* pending: seen once, not told */
	int32_t row, col, from_row, from_col, step_row, step_col, strength;
	uint64_t still_us;              /* since when it has not moved, from (still_row, still_col) */
	int32_t still_row, still_col;
	unsigned missed;
	bool travelled;
};

struct thp_track {
	int16_t base[THP_T_NODES];
	struct thp_finger finger[THP_FINGERS];
	uint64_t at_us;
	unsigned spoilt;                /* frames in a row that hold no fingers but too much else */
	bool hand;                      /* ... and it looks like a hand laid on the panel: no reason for a new baseline */
	bool broad;                     /* this frame has something broad on it, for `resting` frames by now */
	unsigned resting;
	/* the last frame, for the log */
	int32_t noise, best;
	unsigned above, below, absorbed, peaks;
};

struct thp_peak { int32_t row, col, strength, noise; int n; bool taken; };

/* The value `rank` places up from the lowest of `v` (which is put in another order). */
static inline int32_t
thp_rank(int16_t *v, int count, int rank)
{
	int lo = 0, hi = count - 1;

	while (lo < hi) {
		int16_t pivot = v[(lo + hi) / 2];
		int i = lo, j = hi;

		while (i <= j) {
			while (v[i] < pivot) i++;
			while (v[j] > pivot) j--;
			if (i <= j) {
				int16_t t = v[i];

				v[i++] = v[j];
				v[j--] = t;
			}
		}
		if (rank <= j) {
			hi = j;
		} else if (rank >= i) {
			lo = i;
		} else {
			break;
		}
	}
	return v[rank];
}

/*
 * What the nodes three and four away from (r, c) read: the background a finger there stands out from. `noise`, if it is
 * asked for: how far the third highest of them is above that. (Below it another finger may be.)
 */
static inline int32_t
thp_around(const int16_t *d, int r, int c, int32_t *noise)
{
	int16_t ring[56];
	int count = 0;
	int32_t middle;

	for (int i = r - 4; i <= r + 4; i++) {
		for (int j = c - 4; j <= c + 4; j++) {
			int far_r = i < r ? r - i : i - r, far_c = j < c ? c - j : j - c;

			if ((far_r > 2 || far_c > 2) && i >= 0 && i < THP_T_ROWS && j >= 0 && j < THP_T_COLS) {
				ring[count++] = d[i * THP_T_COLS + j];
			}
		}
	}
	middle = thp_rank(ring, count, count / 2);
	if (noise != NULL) {
		*noise = middle - thp_rank(ring, count, 2);
	}
	return middle;
}

/* Whether (r, c) is on something far broader than a finger: a thumb brings some 13 nodes to two fifths of its peak, a hand most. */
static inline bool
thp_broad(const int16_t *d, int r, int c)
{
	int32_t least = d[r * THP_T_COLS + c] * 2 / 5;
	unsigned count = 0;

	for (int i = r > 4 ? r - 4 : 0; i <= r + 4 && i < THP_T_ROWS; i++) {
		for (int j = c > 4 ? c - 4 : 0; j <= c + 4 && j < THP_T_COLS; j++) {
			count += d[i * THP_T_COLS + j] >= least;
		}
	}
	return count > THP_BROAD;
}

static inline int32_t
thp_far(int32_t a_row, int32_t a_col, int32_t b_row, int32_t b_col)
{
	int32_t r = a_row < b_row ? b_row - a_row : a_row - b_row, c = a_col < b_col ? b_col - a_col : a_col - b_col;

	return r > c ? r : c;
}

static inline void
thp_lift(struct thp_track *t, unsigned f, thp_event_fn *tell)
{
	if (t->finger[f].down) {
		tell(THP_UP, f, t->finger[f].row, t->finger[f].col, t->finger[f].strength);
	}
	t->finger[f].down = t->finger[f].pending = false;
}

static inline void
thp_lift_all(struct thp_track *t, thp_event_fn *tell)
{
	for (unsigned f = 0; f < THP_FINGERS; f++) {
		thp_lift(t, f, tell);
	}
}

/* How strong a new finger has to be at this peak. */
static inline int32_t
thp_press(const struct thp_peak *p)
{
	return p->noise + THP_NOISE_OVER > THP_PRESS ? p->noise + THP_NOISE_OVER : THP_PRESS;
}

/* Whether a finger that is down is, or was going, near the node (r, c). */
static inline bool
thp_kept(const struct thp_track *t, int r, int c)
{
	int32_t row = r * THP_UNIT + THP_UNIT / 2, col = c * THP_UNIT + THP_UNIT / 2;

	for (int f = 0; f < THP_FINGERS; f++) {
		const struct thp_finger *g = &t->finger[f];

		if (g->down && (thp_far(row, col, g->row, g->col) <= 2 * THP_UNIT ||
		    thp_far(row, col, g->row + g->step_row, g->col + g->step_col) <= 2 * THP_UNIT)) {
			return true;
		}
	}
	return false;
}

/* The fingers' places in `d` (how far each node is below the baseline), the strongest first. */
static inline int
thp_peaks(struct thp_track *t, const int16_t *cur, const int16_t *d, struct thp_peak *peak)
{
	int count = 0;

	for (int n = 0; n < THP_T_NODES; n++) {
		int r = n / THP_T_COLS, c = n % THP_T_COLS, at;
		bool kept = thp_kept(t, r, c), top = kept || d[n] >= THP_HOLD;
		int32_t strength, row, col, noise, around;

		for (int i = r - 2; top && i <= r + 2; i++) {
			for (int j = c - 2; top && j <= c + 2; j++) {
				int m = i * THP_T_COLS + j;

				if (i >= 0 && i < THP_T_ROWS && j >= 0 && j < THP_T_COLS && (d[m] > d[n] || (d[m] == d[n] && m < n))) {
					top = false;
				}
			}
		}
		if (!top) {
			continue;
		}
		/* a finger is wider than a node: the ones beside its peak are lowered too, one that is not has a wrong baseline */
		int32_t beside = 0;

		beside += r > 0 && d[n - THP_T_COLS] > 0 ? d[n - THP_T_COLS] : 0;
		beside += r < THP_T_ROWS - 1 && d[n + THP_T_COLS] > 0 ? d[n + THP_T_COLS] : 0;
		beside += c > 0 && d[n - 1] > 0 ? d[n - 1] : 0;
		beside += c < THP_T_COLS - 1 && d[n + 1] > 0 ? d[n + 1] : 0;
		/* (an edge has three of them and a corner two) */
		if (!kept && beside < d[n] * (4 - (r == 0 || r == THP_T_ROWS - 1) - (c == 0 || c == THP_T_COLS - 1)) / 8 + t->noise / 16) {
			if (beside < d[n] / 8) {
				t->base[n] = (int16_t)(t->base[n] - d[n] / 2);
			}
			continue;
		}
		around = thp_around(d, r, c, &noise);
		if (!kept && thp_broad(d, r, c)) {
			t->broad = t->broad || d[n] >= THP_HAND_LEAST;   /* (the display's noise is broad too) */
			continue;
		}
		strength = d[n] - around;
		/* (where a finger is, against the nodes around it alone: the noise lifts them all) */
		if (strength > d[n] && !kept) {
			strength = d[n];
		}
		if (strength < (kept ? THP_KEEP : THP_HOLD) || !thp_position(cur, t->base, THP_T_ROWS, THP_T_COLS, r, c, &row, &col)) {
			continue;
		}
		for (at = count; at > 0 && peak[at - 1].strength < strength; at--) {
			if (at < THP_PEAKS) {
				peak[at] = peak[at - 1];
			}
		}
		if (at < THP_PEAKS) {
			peak[at] = (struct thp_peak){ row, col, strength, noise, n, false };
			count += count < THP_PEAKS;
		}
	}
	/* one broad finger has two tops at times: without a dip between them the weaker is not one of its own */
	for (int a = 0; a < count; a++) {
		for (int b = a + 1; b < count; b++) {
			int ar = peak[a].n / THP_T_COLS, ac = peak[a].n % THP_T_COLS, br = peak[b].n / THP_T_COLS, bc = peak[b].n % THP_T_COLS;

			if (thp_far(ar, ac, br, bc) <= 4 &&
			    d[(ar + br) / 2 * THP_T_COLS + (ac + bc) / 2] > d[peak[b].n] * 7 / 10) {
				for (int i = b--; i < count - 1; i++) {
					peak[i] = peak[i + 1];
				}
				count--;
			}
		}
	}
	return count;
}

/*
 * One frame. True: it was good; false: too much of the panel is off for it to be fingers, `spoilt` frames in a row by now
 * (the caller takes a new baseline after some).
 */
static inline bool
thp_track_frame(struct thp_track *t, const int16_t *cur, uint64_t now_us, thp_event_fn *tell)
{
	int16_t d[THP_T_NODES], sorted[THP_T_NODES], clean[THP_T_NODES];
	struct thp_peak peak[THP_PEAKS];
	int32_t reach, deepest = 0;
	unsigned below = 0, above = 0, fresh = 0;
	int peaks;

	for (int n = 0; n < THP_T_NODES; n++) {
		int32_t v = (int32_t)t->base[n] - cur[n];

		above += v <= -THP_FAR;
		below += v >= THP_FAR;
		deepest = v > deepest ? v : deepest;
	}
	t->above = above;
	t->below = below;
	if (above + below > THP_SPOILT) {
		/* (the fingers stay as they were: a single such frame in a swipe is not its end) */
		t->hand = above <= 2 && below < THP_T_NODES / 2 && deepest < THP_HAND_DEEP;
		if (++t->spoilt == 5) {
			thp_lift_all(t, tell);
		}
		return false;
	}
	t->spoilt = 0;
	for (int n = 0; n < THP_T_NODES; n++) {
		int32_t v = (int32_t)t->base[n] - cur[n];

		sorted[n] = d[n] = (int16_t)(v > 32000 ? 32000 : v < -32000 ? -32000 : v);
	}
	/* a row is read at once: what most of its nodes have in common is the reading's, not a finger's */
	for (int row = 0; row < THP_T_ROWS; row++) {
		int32_t middle = thp_rank(sorted + row * THP_T_COLS, THP_T_COLS, THP_T_COLS / 2);

		for (int n = row * THP_T_COLS; n < (row + 1) * THP_T_COLS; n++) {
			d[n] = (int16_t)(d[n] - middle);
			clean[n] = (int16_t)(t->base[n] - d[n]);
		}
	}
	/* (the third highest: one node says nothing of a frame) */
	for (int n = 0; n < THP_T_NODES; n++) {
		sorted[n] = d[n];
	}
	t->noise = -thp_rank(sorted, THP_T_NODES, 2);
	if (t->noise < 0) {
		t->noise = 0;
	}
	t->broad = false;
	peaks = thp_peaks(t, clean, d, peak);
	t->resting = t->broad ? t->resting + 1 : 0;
	t->peaks = (unsigned)peaks;
	t->best = peaks > 0 ? peak[0].strength : 0;

	reach = THP_REACH;
	if (t->at_us != 0 && now_us - t->at_us > THP_FRAME_US) {
		uint64_t more = (now_us - t->at_us) * THP_REACH / THP_FRAME_US;

		reach = more > THP_REACH_MAX ? THP_REACH_MAX : (int32_t)more;
	}
	t->at_us = now_us;

	/* the fingers there were, each to the nearest peak, the nearest pair first */
	bool found[THP_FINGERS] = { false };
	for (;;) {
		int best_f = -1, best_p = -1;
		int32_t best = reach + 1;

		for (int f = 0; f < THP_FINGERS; f++) {
			struct thp_finger *g = &t->finger[f];

			if ((!g->down && !g->pending) || found[f]) {
				continue;
			}
			for (int p = 0; p < peaks; p++) {
				/* from where it was, or from where it was going */
				int32_t a = thp_far(g->row, g->col, peak[p].row, peak[p].col);
				int32_t b = thp_far(g->row + g->step_row, g->col + g->step_col, peak[p].row, peak[p].col);

				a = b < a ? b : a;
				/* (one that is not told yet has not moved) */
				if (!peak[p].taken && a < best && (g->down || a <= 2 * THP_UNIT)) {
					best = a;
					best_f = f;
					best_p = p;
				}
			}
		}
		if (best_f < 0) {
			break;
		}
		struct thp_finger *g = &t->finger[best_f];
		int32_t row = peak[best_p].row, col = peak[best_p].col;

		found[best_f] = peak[best_p].taken = true;
		g->missed = 0;
		g->strength = peak[best_p].strength;
		if (g->down) {
			row = thp_settle(g->row, row);
			col = thp_settle(g->col, col);
			g->step_row = row - g->row;
			g->step_col = col - g->col;
			if (thp_far(row, col, g->from_row, g->from_col) > THP_TAP_TRAVEL) {
				g->travelled = true;
			}
			if (row != g->row || col != g->col) {
				g->row = row;
				g->col = col;
				tell(THP_MOVE, (unsigned)best_f, row, col, g->strength);
			}
		} else if (g->strength >= thp_press(&peak[best_p])) {
			g->down = true;
			g->pending = false;
			g->row = g->from_row = row;
			g->col = g->from_col = col;
			tell(THP_DOWN, (unsigned)best_f, row, col, g->strength);
		} else {
			g->pending = false;
			peak[best_p].taken = false;
		}
	}
	for (unsigned f = 0; f < THP_FINGERS; f++) {
		struct thp_finger *g = &t->finger[f];

		if (found[f]) {
			continue;
		}
		g->pending = false;
		if (!g->down) {
			continue;
		}
		int r = g->row / THP_UNIT, c = g->col / THP_UNIT;

		r = r < THP_T_ROWS ? r : THP_T_ROWS - 1;
		c = c < THP_T_COLS ? c : THP_T_COLS - 1;
		int32_t left = d[r * THP_T_COLS + c] - thp_around(d, r, c, NULL);

		if (++g->missed >= (g->travelled ? 3 : 2) || (!g->travelled && left < THP_LIFT_AT_ONCE)) {
			thp_lift(t, f, tell);
		}
	}
	/* new ones */
	for (int p = 0; p < peaks; p++) {
		fresh += !peak[p].taken && peak[p].strength >= thp_press(&peak[p]);
	}
	for (int p = 0; p < peaks; p++) {
		if (peak[p].taken || peak[p].strength < thp_press(&peak[p])) {
			continue;
		}
		for (unsigned f = 0; f < THP_FINGERS; f++) {
			struct thp_finger *g = &t->finger[f];

			if (g->down || g->pending) {
				continue;
			}
			*g = (struct thp_finger){ .row = peak[p].row, .col = peak[p].col, .from_row = peak[p].row,
				.from_col = peak[p].col, .still_row = peak[p].row, .still_col = peak[p].col,
				.still_us = now_us, .strength = peak[p].strength };
			if (fresh == 1 && peak[p].strength >= THP_PRESS_NOW &&
			    peak[p].strength >= (t->noise > THP_PRESS - THP_NOISE_OVER ? t->noise : THP_PRESS - THP_NOISE_OVER) + 2 * THP_NOISE_OVER) {
				g->down = true;
				tell(THP_DOWN, f, g->row, g->col, g->strength);
			} else {
				g->pending = true;
			}
			break;
		}
	}

	for (unsigned f = 0; f < THP_FINGERS; f++) {
		struct thp_finger *g = &t->finger[f];

		if (!g->down) {
			continue;
		}
		if (thp_far(g->row, g->col, g->still_row, g->still_col) > THP_UNIT) {
			g->still_row = g->row;
			g->still_col = g->col;
			g->still_us = now_us;
		} else if (now_us - g->still_us >= THP_STILL_US) {
			for (int n = 0; n < THP_T_NODES; n++) {
				if (thp_far((n / THP_T_COLS) * THP_UNIT, (n % THP_T_COLS) * THP_UNIT, g->row, g->col) <= 4 * THP_UNIT) {
					t->base[n] = cur[n];
				}
			}
			t->absorbed++;
			thp_lift(t, f, tell);
		}
	}

	/*
	 * The baseline follows the panel, but not around a finger. What is below it more slowly: that may be a finger coming. A
	 * node far above it is mended at a finger as well (the baseline was taken under another, which has lifted since). Under a
	 * hand it stays what it was, for as long as a hand may rest there.
	 */
	for (int n = 0; n < THP_T_NODES; n++) {
		int32_t v = (int32_t)cur[n] - t->base[n];
		bool near = false;

		for (unsigned f = 0; f < THP_FINGERS; f++) {
			const struct thp_finger *g = &t->finger[f];

			near = near || (g->down &&
			    thp_far((n / THP_T_COLS) * THP_UNIT, (n % THP_T_COLS) * THP_UNIT, g->row, g->col) <= 4 * THP_UNIT);
		}
		if (v >= THP_FAR || (!near && v > -100)) {
			t->base[n] = (int16_t)(t->base[n] + v / 8);
		} else if (!near && (t->resting == 0 || t->resting > THP_RESTING)) {
			t->base[n] = (int16_t)(t->base[n] + v / 16);
		}
	}
	return true;
}

#endif
