/* drivers/board/thp_position.h on made-up fingers: cc -O2 -Wall -o t workbench/thp_position_test.c -lm && ./t */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "../drivers/board/thp_position.h"

#define R 18
#define C 39
static int16_t base[R * C], cur[R * C];
static int bad;

static void
finger(double r, double c, double size, int amp, int sign, int noise)
{
	for (int i = 0; i < R; i++) {
		for (int j = 0; j < C; j++) {
			double dr = i + .5 - r, dc = j + .5 - c;

			base[i * C + j] = (int16_t)(9900 + (i * 7 + j * 3) % 200);
			cur[i * C + j] = (int16_t)(base[i * C + j] + sign * amp * exp(-(dr * dr + dc * dc) / (2 * size * size)) +
			    (noise ? rand() % (2 * noise + 1) - noise : 0));
		}
	}
}

static int
find(double *r, double *c)
{
	int best = 0, at = 0, pr, pc;

	for (int n = 0; n < R * C; n++) {
		int d = abs(cur[n] - base[n]);
		if (d > best) { best = d; at = n; }
	}
	if (!thp_position(cur, base, R, C, at / C, at % C, &pr, &pc)) return 0;
	*r = pr / 256.; *c = pc / 256.;
	return 1;
}

static void
sweep(const char *what, double r0, double r1, double c0, double c1, double size, int amp, int sign, int noise, double limit)
{
	double worst = 0, sum = 0; int n = 0;

	for (double r = r0; r <= r1; r += .083) for (double c = c0; c <= c1; c += .079) {
		double fr = -9, fc = -9;
		finger(r, c, size, amp, sign, noise);
		if (!find(&fr, &fc)) { bad++; continue; }
		double e = 71 * fmax(fabs(fr - r), fabs(fc - c));
		sum += e; n++; if (e > worst) worst = e;
	}
	printf("%-34s size %.2f amp %4d: mean %4.1f px, worst %4.1f px (limit %.0f)%s\n", what, size, amp, sum / n, worst, limit,
	    worst > limit ? "  FAILED" : "");
	bad += worst > limit;
}

int
main(void)
{
	static const double sizes[] = { .6, .75, .9 };

	for (int i = 0; i < 3; i++) {
		/* (the smallest finger, half off the glass, reaches one line of nodes only: 25 pixels is what is left there) */
		double edge = i == 0 ? 25 : 20;

		sweep("middle", 6, 9, 15, 18, sizes[i], 900, 1, 0, 9);
		sweep("middle, negative, noise", 6, 9, 15, 18, sizes[i], 900, -1, 50, 16);
		sweep("weak", 6, 9, 15, 18, sizes[i], 420, 1, 40, 26);
		sweep("bottom edge", 6, 9, 37.8, 39, sizes[i], 900, 1, 0, edge);
		sweep("left edge", 0, 1.2, 15, 18, sizes[i], 900, 1, 0, edge);
		sweep("corner", 16.8, 18, 0, 1.2, sizes[i], 900, 1, 0, edge);
	}
	if (thp_settle(1000, 1010) != 1005 || thp_settle(1000, 1100) != 1100 || thp_settle(1000, 900) != 900) { bad++; puts("settle FAILED"); }
	printf("%s: %d failed\n", bad ? "FAILED" : "ok", bad);
	return bad != 0;
}
