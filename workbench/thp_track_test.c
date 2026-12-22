/* drivers/board/thp_track.h on made-up frames: cc -O2 -Wall -o t workbench/thp_track_test.c -lm && ./t */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../drivers/board/thp_track.h"

#define R THP_T_ROWS
#define C THP_T_COLS
static struct thp_track t;
static double level[R * C];
static uint64_t now;
static int bad, downs, ups, moves, loud;
static struct { enum thp_event e; unsigned f; int32_t row, col; } last[4096];
static int told;

static void
tell(enum thp_event e, unsigned f, int32_t row, int32_t col, int32_t strength)
{
	(void)strength;
	downs += e == THP_DOWN; ups += e == THP_UP; moves += e == THP_MOVE;
	if (told < 4096) { last[told].e = e; last[told].f = f; last[told].row = row; last[told].col = col; told++; }
}

struct touch { double r, c, size; int amp; };

/* a frame: the fingers lower the nodes; noise: every node's own, and a column band's as the display makes it */
static bool
frame(const struct touch *f, int count, int noise, int band)
{
	int16_t cur[R * C];
	double wave = band * sin((double)now / 7000.0);

	now += 13000;
	for (int i = 0; i < R; i++) for (int j = 0; j < C; j++) {
		double v = level[i * C + j];
		for (int k = 0; k < count; k++) {
			double dr = i + .5 - f[k].r, dc = j + .5 - f[k].c;
			v -= f[k].amp * exp(-(dr * dr + dc * dc) / (2 * f[k].size * f[k].size));
		}
		if (i >= 13 && i <= 15) v += i == 14 ? loud : loud / 2 * (j % 3 - 1);
		if (j < 14) v += wave * exp(-(j - 6) * (j - 6) / 30.0);
		cur[i * C + j] = (int16_t)(v + (noise ? rand() % (2 * noise + 1) - noise : 0));
	}
	return thp_track_frame(&t, cur, now, tell);
}

/* a frame that is not the panel: twice the readings, none, the other scan mode, a mix */
static void
garbage(int kind)
{
	int16_t cur[R * C];

	now += 13000;
	for (int n = 0; n < R * C; n++) {
		cur[n] = (int16_t)(kind == 0 ? level[n] * 2 : kind == 1 ? 0 : kind == 2 ? level[n] - (n % 2 ? 3800 : 0) : rand() % 20000);
	}
	thp_track_frame(&t, cur, now, tell);
}

/* goodix_mtk.c's part: after enough frames with no sense, a baseline of the next ones, a node's middle reading of nine */
static void
rebase(int noise)
{
	if (t.spoilt < (t.hand ? 1200 : 5)) return;
	for (int n = 0; n < R * C; n++) {
		int16_t v[9];
		for (int k = 0; k < 9; k++) v[k] = (int16_t)(level[n] + rand() % (2 * noise + 1) - noise);
		t.base[n] = (int16_t)thp_rank(v, 9, 4);
	}
	t.spoilt = 0;
}

static void
fresh(void)
{
	memset(&t, 0, sizeof(t));
	now = 1000000;
	for (int n = 0; n < R * C; n++) { level[n] = 9900 + (n * 7) % 200; t.base[n] = (int16_t)level[n]; }
	downs = ups = moves = told = 0;
}

static void
want(const char *what, int d, int u, bool ok)
{
	bool good = downs == d && ups == u && ok;
	printf("%-58s %3d down %3d up%s\n", what, downs, ups, good ? "" : "  FAILED");
	bad += !good;
}

static void
tap(double r, double c, double size, int amp, int frames, int gap, int noise, int band)
{
	struct touch f = { r, c, size, amp };
	for (int i = 0; i < frames; i++) frame(&f, 1, noise, band);
	for (int i = 0; i < gap; i++) frame(NULL, 0, noise, band);
}

/* the same for made-up noise at its loudest, where one in fifty may go wrong */
static void
about(const char *what, int n)
{
	bool good = downs == ups && abs(downs - n) * 50 <= n;
	printf("%-58s %3d down %3d up%s\n", what, downs, ups, good ? "" : "  FAILED");
	bad += !good;
}

int
main(int argc, char **argv)
{
	srand(argc > 1 ? (unsigned)atoi(argv[1]) : 1);
	fresh(); for (int i = 0; i < 20000; i++) frame(NULL, 0, 90, 0); want("nothing but noise of 90, 20000 frames", 0, 0, true);
	fresh(); for (int i = 0; i < 20000; i++) frame(NULL, 0, 50, 330); want("the display's noise, a band of 330, 20000 frames", 0, 0, true);

	fresh(); for (int i = 0; i < 200; i++) tap(1 + i % 16, 1.5 + i % 36, .75, 800, 3, 3, 50, 0); want("200 taps of 3 frames", 200, 200, true);
	fresh(); for (int i = 0; i < 200; i++) tap(1 + i % 16, 1.5 + i % 36, .75, 700, 1, 2, 50, 0); want("200 taps of one frame", 200, 200, true);
	fresh(); for (int i = 0; i < 200; i++) tap(1.5 + i % 16, 1.5 + i % 36, .75, 400, 3, 3, 40, 0); want("200 light taps (400)", 200, 200, true);
	fresh(); for (int i = 0; i < 200; i++) tap(9.3, 20.4, .75, 800, 3, 1, 50, 0); about("200 taps on one place, one frame between", 200);
	fresh(); for (int i = 0; i < 200; i++) tap(i % 2 ? 4 : 13, i % 3 ? 30 : 33, .75, 800, 3, 0, 50, 0);
	for (int i = 0; i < 3; i++) frame(NULL, 0, 50, 0);
	want("200 taps, thumb after thumb, no frame between", 200, 200, true);

	/* two thumbs that overlap: the second is down before the first is up */
	fresh();
	for (int i = 0; i < 100; i++) {
		struct touch f[2] = { { 4 + i % 3, 30, .75, 800 }, { 13 - i % 3, 32, .75, 750 } };
		for (int k = 0; k < 2; k++) frame(f, 1, 50, 0);
		for (int k = 0; k < 2; k++) frame(f, 2, 50, 0);
		for (int k = 0; k < 2; k++) frame(f + 1, 1, 50, 0);
		for (int k = 0; k < 2; k++) frame(NULL, 0, 50, 0);
	}
	{
		bool still = true;
		for (int i = 0; i < told; i++) for (int k = i - 1; k >= 0; k--) if (last[k].f == last[i].f) {
			if (last[i].e != THP_DOWN && thp_far(last[i].row, last[i].col, last[k].row, last[k].col) > THP_UNIT) still = false;
			break;
		}
		want("100 pairs of thumbs that overlap, neither moved", 200, 200, still);
	}

	for (int speed = 1; speed <= 4; speed++) {
		char name[80];
		fresh();
		for (int i = 0; i < 40; i++) {
			for (double c = 37; c > 3; c -= speed) { struct touch f = { 9, c, .8, 800 }; frame(&f, 1, 50, 0); }
			for (int k = 0; k < 3; k++) frame(NULL, 0, 50, 0);
		}
		snprintf(name, sizeof(name), "40 swipes, %d nodes (%d pixels) a frame", speed, speed * 71);
		want(name, 40, 40, moves > 40 * 25 / speed);
	}
	/* writing: a light fingertip whose reading goes up and down from frame to frame, in the display's noise */
	for (int band = 0; band <= 330; band += 110) {
		char name[80];
		fresh();
		for (int i = 0; i < 60; i++) {
			for (int k = 0; k < 60; k++) {
				struct touch f = { 9 + 4 * sin(k / 6.0), 5 + k * .4, .65, 330 + rand() % 400 };
				frame(&f, 1, 60, band);
			}
			for (int k = 0; k < 4; k++) frame(NULL, 0, 60, band);
		}
		snprintf(name, sizeof(name), "60 strokes of a light finger, a band of %d", band);
		about(name, 60);
	}
	fresh(); { struct touch f = { 9.2, 20.1, .8, 800 }; for (int i = 0; i < 3000; i++) frame(&f, 1, 60, 0); for (int i = 0; i < 3; i++) frame(NULL, 0, 50, 0); }
	want("held for 3000 frames", 1, 1, true);
	fresh(); { for (int i = 0; i < 60; i++) { double a = 2 + i * .08; struct touch f[2] = { { 9 - a, 19, .8, 800 }, { 9 + a, 19, .8, 700 } }; frame(f, 2, 50, 0); } for (int i = 0; i < 3; i++) frame(NULL, 0, 50, 0); }
	want("two fingers pulled apart", 2, 2, true);
	fresh(); for (int i = 0; i < 1000; i++) tap(i % 2 ? .4 : 17.6, i % 4 < 2 ? .4 : 38.6, .6, 700, 3, 3, 50, 0); about("1000 taps of a fingertip in the corners", 1000);
	fresh(); for (int i = 0; i < 200; i++) tap(1 + i % 16, 2.5 + i % 12, .75, 700, 4, 4, 60, 200); want("200 taps in the display's noise", 200, 200, true);
	fresh(); for (int i = 0; i < 40; i++) tap(3 + i % 12, 8 + i % 20, 1.5, 900, 6, 4, 50, 0); want("40 taps of a broad thumb", 40, 40, true);

	/*
	 * What boot_perf7 met (1060 presses nobody made): the chip's other scan mode at the start, half the nodes 3800 lower, and a
	 * frame of nonsense now and then. A frame like that is no reason to touch the baseline; the caller takes a new one, over
	 * several frames, once it has seen enough of them. rebase() is that caller.
	 */
	fresh();
	for (int n = 0; n < R * C; n++) if (n % 2) t.base[n] = (int16_t)(t.base[n] - 3800);
	for (int i = 0; i < 400; i++) { frame(NULL, 0, 110, 150); rebase(110); }
	want("starts in the other scan mode, nobody touches", 0, 0, true);
	for (int i = 0; i < 40; i++) { tap(2 + i % 14, 3 + i % 34, .75, 800, 3, 3, 50, 0); }
	want("... then 40 taps", 40, 40, true);
	fresh();
	for (int i = 0; i < 4000; i++) {
		if (i % 97 == 50) { garbage(i / 97 % 4); } else { frame(NULL, 0, 90, 200); }
		rebase(90);
	}
	want("a frame of nonsense every hundred, nobody touches", 0, 0, true);
	told = downs = ups = 0;
	for (int i = 0; i < 100; i++) { garbage(i % 4); tap(2 + i % 14, 3 + i % 34, .75, 800, 3, 3, 50, 0); }
	want("... then 100 taps, one such frame before each", 100, 100, true);
	fresh();
	for (int i = 0; i < 40; i++) {
		struct touch f = { 5 + i % 9, 20, .8, 800 };
		for (int k = 0; k < 6; k++) frame(&f, 1, 50, 0);
		garbage(i % 4);
		for (int k = 0; k < 6; k++) frame(&f, 1, 50, 0);
		for (int k = 0; k < 3; k++) frame(NULL, 0, 50, 0);
	}
	want("40 held fingers, such a frame in the middle of each", 40, 40, true);

	/* nodes whose baseline is wrong by a finger's worth: at most one press each, and gone for good within seconds */
	fresh();
	for (int k = 0; k < 4; k++) t.base[(3 + 4 * k) * C + 6 + 7 * k] += 700;
	for (int i = 0; i < 3000; i++) frame(NULL, 0, 90, 200);
	{ int was = downs; for (int i = 0; i < 3000; i++) frame(NULL, 0, 90, 200); want("four nodes 700 too high: over within seconds", was, was, was <= 8); }

	fresh(); { struct touch f = { 9, 20, .8, 800 };
		for (int i = 0; i < R; i++) for (int j = 0; j < C; j++) { double dr = i + .5 - f.r, dc = j + .5 - f.c; t.base[i * C + j] = (int16_t)(level[i * C + j] - 800 * exp(-(dr * dr + dc * dc) / 1.28)); }
		for (int i = 0; i < 40; i++) frame(NULL, 0, 50, 0);
		for (int i = 0; i < 20; i++) tap(9, 20, .75, 800, 3, 3, 50, 0); }
	want("a baseline taken under a finger, then 20 taps there", 20, 20, true);
	fresh(); for (int n = 0; n < R * C; n++) level[n] -= 1500; { bool spoilt = true; for (int i = 0; i < 10; i++) spoilt = spoilt && !frame(NULL, 0, 50, 0); want("the whole panel sinks 1500: nobody touches it", 0, 0, spoilt); }
	/*
	 * What boot_perf9 met in Notes: the display's noise is loud in some rows (a sense line reads all its nodes at once) while a
	 * light tap lands in a quiet place; for one frame two places of a loud row look pressed; and a hand laid on the panel is not
	 * a new baseline, or what it lay on is dead when it is gone.
	 */
	fresh();
	for (int i = 0; i < 200; i++) {
		double f = 3 + i % 6, c = 3 + i % 33;
		for (int k = 0; k < 7; k++) { struct touch x = { f + .5, c + .5, .75, 420 }; loud = k % 2 ? 380 : -380; frame(&x, k < 4, 40, 0); }
	}
	loud = 0; about("200 light taps (420), other rows loud", 200);
	fresh();
	for (int i = 0; i < 3000; i++) {
		struct touch g[2] = { { 14.5, 5.5 + i % 9, .8, 520 }, { 14.5, 19.5 + i % 13, .8, 500 } };
		frame(g, i % 10 ? 0 : 2, 60, 0);
	}
	want("two places of a row pressed for a frame, 300 times", 0, 0, true);
	fresh();
	for (int i = 0; i < 40; i++) {
		struct touch palm = { 9, 8, 3.7, 900 };
		for (int k = 0; k < 60; k++) { frame(&palm, 1, 50, 0); rebase(50); }
		for (int k = 0; k < 8; k++) { frame(NULL, 0, 50, 0); rebase(50); }
		downs = ups = i ? downs : 0;
		tap(9, 8, .75, 700, 3, 3, 50, 0); tap(6, 12, .75, 700, 3, 3, 50, 0);
	}
	want("a hand laid down 40 times, two taps after each", 80, 80, true);
	printf("%s: %d failed\n", bad ? "FAILED" : "ok", bad);
	return bad != 0;
}
