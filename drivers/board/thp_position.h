/*
 * Where a finger is on a raw capacitance frame (goodix_mtk.c's THP mode), apart from the hardware so that it is tested on
 * the host (workbench/thp_position_test.c).
 *
 * Positions are in 1/256 of a node, from the panel's edge: node n covers n*256 .. (n+1)*256 and its centre is in the
 * middle (18 x 39 nodes on 1280 x 2772 pixels: 71 pixels a node both ways, so the nodes cover the panel exactly).
 *
 * The weight of a node is what it has above a low floor, over the 5 x 5 nodes around the peak: with a high floor only the
 * peak itself counts and the position jumps from node to node, and 3 x 3 nodes leave out a side of a finger between two.
 * At an edge the nodes outside the panel are missing, which would pull the position inwards: the one next to the edge is
 * put in as the mirror of what the inner neighbour says. How much of the peak a neighbour has when the finger is on the
 * node's centre depends on the finger's size, which the other axis tells: of a bell shape, the geometric mean of the two
 * neighbours over the peak is that share wherever its centre is. In a corner a usual finger's is taken.
 */
#ifndef BOARD_THP_POSITION_H
#define BOARD_THP_POSITION_H

#include <stdint.h>

#define THP_UNIT                256
#define THP_FLOOR_MIN           70      /* above an idle panel's noise (its peak is 45 to 63) */
#define THP_SHARE               102     /* a usual finger's neighbour share of the peak, in 1/256 */
#define THP_SHARE_MIN           30
#define THP_SHARE_MAX           170
#define THP_SETTLE              24      /* a move this small (7 pixels) is averaged with the last position */

/* The share a neighbour of the peak has (above), in 1/256, from a line of nodes with the peak inside it. */
static inline int32_t
thp_share(const int64_t *sum, int32_t count, int32_t peak)
{
	int64_t product, root = 0, share;

	if (peak == 0 || peak == count - 1 || sum[peak] <= 0) {
		return THP_SHARE;
	}
	product = sum[peak - 1] * sum[peak + 1];
	for (int64_t bit = 1LL << 24; bit != 0; bit >>= 1) {
		if ((root + bit) * (root + bit) <= product) {
			root += bit;
		}
	}
	share = root * 256 / sum[peak];
	return share < THP_SHARE_MIN ? THP_SHARE_MIN : share > THP_SHARE_MAX ? THP_SHARE_MAX : (int32_t)share;
}

/* The centre of `sum`'s line of `count` nodes around `peak`, in 1/256 nodes from the edge. */
static inline int32_t
thp_axis(const int64_t *sum, int32_t count, int32_t peak, int32_t share)
{
	int64_t weight = 0, moment = 0, top = sum[peak];
	int32_t at;

	for (int32_t i = peak - 2; i <= peak + 2; i++) {
		if (i >= 0 && i < count) {
			weight += sum[i];
			moment += sum[i] * (i - peak);
		}
	}
	if (peak == 0 || peak == count - 1) {
		int64_t inner = sum[peak == 0 ? 1 : count - 2];
		int64_t outer = 2 * top * share / 256 - inner;

		if (outer > 0) {
			weight += outer;
			moment += peak == 0 ? -outer : outer;
		}
	}
	if (weight <= 0) {
		return -1;
	}
	at = peak * THP_UNIT + THP_UNIT / 2 + (int32_t)(moment * THP_UNIT / weight);
	return at < 0 ? 0 : at > count * THP_UNIT ? count * THP_UNIT : at;
}

/* The finger whose peak is node (row, col) of `cur` against `base`; 0 when nothing is above the floor. */
static inline int
thp_position(const int16_t *cur, const int16_t *base, int32_t rows, int32_t cols, int32_t row, int32_t col,
    int32_t *out_row, int32_t *out_col)
{
	int64_t by_row[64] = { 0 }, by_col[64] = { 0 };
	int32_t n = row * cols + col;
	int32_t peak = (int32_t)cur[n] - (int32_t)base[n];
	int32_t sign = peak < 0 ? -1 : 1;
	int32_t low = peak * sign / 8;

	if (rows > 64 || cols > 64 || rows < 2 || cols < 2) {
		return 0;
	}
	if (low < THP_FLOOR_MIN) {
		low = THP_FLOOR_MIN;
	}
	for (int32_t r = row - 2; r <= row + 2; r++) {
		for (int32_t c = col - 2; c <= col + 2; c++) {
			if (r < 0 || r >= rows || c < 0 || c >= cols) {
				continue;
			}
			n = r * cols + c;
			int32_t d = ((int32_t)cur[n] - (int32_t)base[n]) * sign - low;

			if (d > 0) {
				by_row[r] += d;
				by_col[c] += d;
			}
		}
	}
	*out_row = thp_axis(by_row, rows, row, thp_share(by_col, cols, col));
	*out_col = thp_axis(by_col, cols, col, thp_share(by_row, rows, row));
	return *out_row >= 0 && *out_col >= 0;
}

/* The next position of a held finger: small moves are averaged (a still finger does not tremble), others are as read. */
static inline int32_t
thp_settle(int32_t last, int32_t now)
{
	int32_t d = now - last;

	return d < THP_SETTLE && d > -THP_SETTLE ? last + d / 2 : now;
}

#endif
