/*
 * shader_warmup: pre-launchd interactive UI for HakiOS on klimt (1280x2772).
 *
 * Displays two large buttons on the framebuffer via MiniIOMobileFramebuffer ("disp0"):
 *   - START COMPILING SHADERS  (warms up QuartzCore's CoreAnimation Metal pipelines)
 *   - SKIP -> BOOT IOS (8s countdown)
 * Reads taps from /dev/hakios-touch and exits 0 so init continues to /sbin/launchd.darwin.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <IOKit/IOKitLib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "shader_warmup_fcvals.h"

#define FB_W                1280
#define FB_H                2772
#define FB_STRIDE           (FB_W * 4)

#define SWAP_SIZE           0x46c
#define SWAP_ID             0x50
#define SWAP_SURFACE(l)     (0x54 + 4 * (l))
#define SWAP_SOURCE(l)      (0x64 + 16 * (l))
#define SWAP_ENABLED(l)     (0xa4 + 4 * (l))
#define SWAP_DEST(l)        (0xc4 + 16 * (l))
#define SWAP_LAYERS_SET     0x104
#define SWAP_LAYERS_CLEARED 0x108
#define kFBMethodSwapBegin  4
#define kFBMethodSwapEnd    5

#define TOUCH_DEV           "/dev/hakios-touch"
#define TOUCH_DOWN          1
#define COUNTDOWN_SECS      8

#define BTN1_X              100
#define BTN1_Y              1020
#define BTN1_W              1080
#define BTN1_H              320

#define BTN2_X              100
#define BTN2_Y              1440
#define BTN2_W              1080
#define BTN2_H              260

#define CACHE_ROOT          "/private/var/mobile/Library/Caches/hakios-metal-cache"
#define CACHE_NIR           CACHE_ROOT "/nir"
#define CACHE_PANFROST      CACHE_ROOT "/panfrost"
#define QC_METALLIB         "/System/Library/Frameworks/QuartzCore.framework/default.metallib"

struct hakios_touch_ev {
	uint64_t time;
	uint32_t type;
	uint32_t finger;
	uint32_t x;
	uint32_t y;
};

/* Compact 5x7 font for uppercase ASCII + digits + basic symbols */
struct glyph5x7 {
	char ch;
	uint8_t col[5]; /* LSB = top row, 7 bits used */
};

static const struct glyph5x7 kFont[] = {
	{' ', {0x00, 0x00, 0x00, 0x00, 0x00}},
	{'!', {0x00, 0x00, 0x5f, 0x00, 0x00}},
	{'%', {0x62, 0x64, 0x08, 0x13, 0x23}},
	{'(', {0x00, 0x1c, 0x22, 0x41, 0x00}},
	{')', {0x00, 0x41, 0x22, 0x1c, 0x00}},
	{'+', {0x08, 0x08, 0x3e, 0x08, 0x08}},
	{',', {0x00, 0x50, 0x30, 0x00, 0x00}},
	{'-', {0x08, 0x08, 0x08, 0x08, 0x08}},
	{'.', {0x00, 0x60, 0x60, 0x00, 0x00}},
	{'/', {0x20, 0x10, 0x08, 0x04, 0x02}},
	{'0', {0x3e, 0x51, 0x49, 0x45, 0x3e}},
	{'1', {0x00, 0x42, 0x7f, 0x40, 0x00}},
	{'2', {0x42, 0x61, 0x51, 0x49, 0x46}},
	{'3', {0x21, 0x41, 0x45, 0x4b, 0x31}},
	{'4', {0x18, 0x14, 0x12, 0x7f, 0x10}},
	{'5', {0x27, 0x45, 0x45, 0x45, 0x39}},
	{'6', {0x3c, 0x4a, 0x49, 0x49, 0x30}},
	{'7', {0x01, 0x71, 0x09, 0x05, 0x03}},
	{'8', {0x36, 0x49, 0x49, 0x49, 0x36}},
	{'9', {0x06, 0x49, 0x49, 0x29, 0x1e}},
	{':', {0x00, 0x36, 0x36, 0x00, 0x00}},
	{'=', {0x14, 0x14, 0x14, 0x14, 0x14}},
	{'>', {0x41, 0x22, 0x14, 0x08, 0x00}},
	{'A', {0x7e, 0x11, 0x11, 0x11, 0x7e}},
	{'B', {0x7f, 0x49, 0x49, 0x49, 0x36}},
	{'C', {0x3e, 0x41, 0x41, 0x41, 0x22}},
	{'D', {0x7f, 0x41, 0x41, 0x22, 0x1c}},
	{'E', {0x7f, 0x49, 0x49, 0x49, 0x41}},
	{'F', {0x7f, 0x09, 0x09, 0x09, 0x01}},
	{'G', {0x3e, 0x41, 0x49, 0x49, 0x7a}},
	{'H', {0x7f, 0x08, 0x08, 0x08, 0x7f}},
	{'I', {0x00, 0x41, 0x7f, 0x41, 0x00}},
	{'J', {0x20, 0x40, 0x41, 0x3f, 0x01}},
	{'K', {0x7f, 0x08, 0x14, 0x22, 0x41}},
	{'L', {0x7f, 0x40, 0x40, 0x40, 0x40}},
	{'M', {0x7f, 0x02, 0x0c, 0x02, 0x7f}},
	{'N', {0x7f, 0x04, 0x08, 0x10, 0x7f}},
	{'O', {0x3e, 0x41, 0x41, 0x41, 0x3e}},
	{'P', {0x7f, 0x09, 0x09, 0x09, 0x06}},
	{'Q', {0x3e, 0x41, 0x51, 0x21, 0x5e}},
	{'R', {0x7f, 0x09, 0x19, 0x29, 0x46}},
	{'S', {0x46, 0x49, 0x49, 0x49, 0x31}},
	{'T', {0x01, 0x01, 0x7f, 0x01, 0x01}},
	{'U', {0x3f, 0x40, 0x40, 0x40, 0x3f}},
	{'V', {0x1f, 0x20, 0x40, 0x20, 0x1f}},
	{'W', {0x3f, 0x40, 0x38, 0x40, 0x3f}},
	{'X', {0x63, 0x14, 0x08, 0x14, 0x63}},
	{'Y', {0x07, 0x08, 0x70, 0x08, 0x07}},
	{'Z', {0x61, 0x51, 0x49, 0x45, 0x43}},
	{'_', {0x40, 0x40, 0x40, 0x40, 0x40}},
};

static const uint8_t *
find_glyph(char c)
{
	if (c >= 'a' && c <= 'z') {
		c = (char)(c - 'a' + 'A');
	}
	for (size_t i = 0; i < sizeof(kFont) / sizeof(kFont[0]); i++) {
		if (kFont[i].ch == c) {
			return kFont[i].col;
		}
	}
	return kFont[0].col;
}

static void
fill_rect(uint32_t *px, int x, int y, int w, int h, uint32_t argb)
{
	int x0 = x < 0 ? 0 : x;
	int y0 = y < 0 ? 0 : y;
	int x1 = (x + w > FB_W) ? FB_W : (x + w);
	int y1 = (y + h > FB_H) ? FB_H : (y + h);

	for (int yy = y0; yy < y1; yy++) {
		uint32_t *row = px + yy * FB_W;
		for (int xx = x0; xx < x1; xx++) {
			row[xx] = argb;
		}
	}
}

static void
draw_border_rect(uint32_t *px, int x, int y, int w, int h, int bw, uint32_t fill, uint32_t border)
{
	fill_rect(px, x, y, w, h, border);
	fill_rect(px, x + bw, y + bw, w - 2 * bw, h - 2 * bw, fill);
}

static void
draw_text(uint32_t *px, int x, int y, int scale, uint32_t argb, const char *s)
{
	int cx = x;

	for (; *s; s++) {
		const uint8_t *col = find_glyph(*s);
		for (int c = 0; c < 5; c++) {
			uint8_t bits = col[c];
			for (int r = 0; r < 7; r++) {
				if (bits & (1u << r)) {
					fill_rect(px, cx + c * scale, y + r * scale, scale, scale, argb);
				}
			}
		}
		cx += 6 * scale;
	}
}

static void
draw_text_centered(uint32_t *px, int box_x, int box_y, int box_w, int box_h, int scale, uint32_t argb, const char *s)
{
	int len = (int)strlen(s);
	int tw = len > 0 ? (len * 6 - 1) * scale : 0;
	int th = 7 * scale;
	int x = box_x + (box_w - tw) / 2;
	int y = box_y + (box_h - th) / 2;

	draw_text(px, x, y, scale, argb, s);
}

static io_connect_t
open_framebuffer(void)
{
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("disp0"));
	io_connect_t conn = MACH_PORT_NULL;

	if (svc == IO_OBJECT_NULL) {
		return MACH_PORT_NULL;
	}
	if (IOServiceOpen(svc, mach_task_self(), 0, &conn) != KERN_SUCCESS) {
		conn = MACH_PORT_NULL;
	}
	IOObjectRelease(svc);
	return conn;
}

static void
present_surface(io_connect_t fbConn, IOSurfaceRef surface)
{
	uint64_t swap_id = 0;
	uint32_t out_cnt = 1;
	uint8_t req[SWAP_SIZE];
	int32_t rect[4] = { 0, 0, FB_W, FB_H };
	uint32_t sid = IOSurfaceGetID(surface);
	uint32_t enabled = 1;
	uint32_t set_mask = 1;
	uint32_t clr_mask = 0;

	if (fbConn == MACH_PORT_NULL || surface == NULL) {
		return;
	}
	if (IOConnectCallScalarMethod(fbConn, kFBMethodSwapBegin, NULL, 0, &swap_id, &out_cnt) != KERN_SUCCESS) {
		return;
	}
	memset(req, 0, sizeof(req));
	uint32_t sid_w = (uint32_t)swap_id;
	memcpy(req + SWAP_ID, &sid_w, 4);
	memcpy(req + SWAP_SURFACE(0), &sid, 4);
	memcpy(req + SWAP_SOURCE(0), rect, sizeof(rect));
	memcpy(req + SWAP_ENABLED(0), &enabled, 4);
	memcpy(req + SWAP_DEST(0), rect, sizeof(rect));
	memcpy(req + SWAP_LAYERS_SET, &set_mask, 4);
	memcpy(req + SWAP_LAYERS_CLEARED, &clr_mask, 4);
	(void)IOConnectCallStructMethod(fbConn, kFBMethodSwapEnd, req, sizeof(req), NULL, NULL);
}

static unsigned
count_files_in(const char *dir_path)
{
	DIR *d = opendir(dir_path);
	struct dirent *de;
	unsigned n = 0;

	if (!d) {
		return 0;
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') {
			continue;
		}
		n++;
	}
	closedir(d);
	return n;
}

static void
mkdir_p_world(const char *path)
{
	char tmp[512];
	size_t len = strlen(path);

	if (len >= sizeof(tmp)) {
		return;
	}
	memcpy(tmp, path, len + 1);
	for (size_t i = 1; i <= len; i++) {
		if (tmp[i] == '/' || tmp[i] == '\0') {
			char saved = tmp[i];
			tmp[i] = '\0';
			mkdir(tmp, 0777);
			chmod(tmp, 0777);
			tmp[i] = saved;
		}
	}
}

static void
chmod_tree(const char *path)
{
	DIR *d = opendir(path);
	struct dirent *de;
	char sub[512];

	chmod(path, 0777);
	if (!d) {
		return;
	}
	while ((de = readdir(d)) != NULL) {
		struct stat st;
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
			continue;
		}
		if (snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name) >= (int)sizeof(sub)) {
			continue;
		}
		if (lstat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
			chmod_tree(sub);
		} else {
			chmod(sub, 0666);
		}
	}
	closedir(d);
}

static double
now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void
draw_menu_screen(uint32_t *px, int secs_left, unsigned nir_count)
{
	char line[96];

	fill_rect(px, 0, 0, FB_W, FB_H, 0xFF0E1117U);
	draw_text_centered(px, 0, 320, FB_W, 100, 9, 0xFFFFFFFFU, "HAKIOS KLIMT");
	draw_text_centered(px, 0, 460, FB_W, 70, 5, 0xFF7FA6EEU, "METAL SHADER PRE-COMPILER");

	snprintf(line, sizeof(line), "DISK CACHE: %u NIR SHADERS", nir_count);
	draw_text_centered(px, 0, 620, FB_W, 70, 5, 0xFF9AA4B2U, line);

	draw_border_rect(px, BTN1_X, BTN1_Y, BTN1_W, BTN1_H, 6, 0xFF1E9E52U, 0xFF38D478U);
	draw_text_centered(px, BTN1_X, BTN1_Y, BTN1_W, BTN1_H, 6, 0xFFFFFFFFU, "START COMPILING SHADERS");

	snprintf(line, sizeof(line), "SKIP -> BOOT IOS (%dS)", secs_left);
	draw_border_rect(px, BTN2_X, BTN2_Y, BTN2_W, BTN2_H, 5, 0xFF2B313CU, 0xFF555E6EU);
	draw_text_centered(px, BTN2_X, BTN2_Y, BTN2_W, BTN2_H, 5, 0xFFE6EDF3U, line);

	draw_text_centered(px, 0, 2320, FB_W, 70, 4, 0xFF7D8590U, "HOLD 5 FINGERS 1.5S ANYTIME TO EXIT");
}

static void
draw_compile_screen(uint32_t *px, unsigned done, unsigned total, unsigned ok_cnt, unsigned err_cnt,
                    double elapsed_s, const char *label, const char *status)
{
	char line[128];
	int bar_x = 120, bar_y = 1240, bar_w = FB_W - 240, bar_h = 84;
	int fill_w = (total > 0) ? (int)((uint64_t)(bar_w - 12) * done / total) : 0;

	fill_rect(px, 0, 0, FB_W, FB_H, 0xFF0E1117U);
	draw_text_centered(px, 0, 320, FB_W, 100, 9, 0xFFFFFFFFU, "HAKIOS KLIMT");
	draw_text_centered(px, 0, 460, FB_W, 70, 5, 0xFF38D478U, status);

	snprintf(line, sizeof(line), "PROGRESS: %u / %u (%u%%)",
	         done, total, total > 0 ? (done * 100u / total) : 100u);
	draw_text_centered(px, 0, 1050, FB_W, 80, 6, 0xFFFFFFFFU, line);

	draw_border_rect(px, bar_x, bar_y, bar_w, bar_h, 6, 0xFF1C2128U, 0xFF444C56U);
	if (fill_w > 0) {
		fill_rect(px, bar_x + 6, bar_y + 6, fill_w, bar_h - 12, 0xFF2EA043U);
	}

	snprintf(line, sizeof(line), "OK: %u   ERR: %u   TIME: %.1FS", ok_cnt, err_cnt, elapsed_s);
	draw_text_centered(px, 0, 1410, FB_W, 70, 5, 0xFFE6EDF3U, line);

	if (label != NULL) {
		draw_text_centered(px, 40, 1560, FB_W - 80, 60, 4, 0xFF8B949EU, label);
	}
}

static bool
fc_has_token(const char *s, const char *needle)
{
	size_t nlen = strlen(needle);
	const char *p = s;

	while (*p) {
		while (*p == ' ') {
			p++;
		}
		if (!*p) {
			break;
		}
		if (strncmp(p, needle, nlen) == 0 && (p[nlen] == ' ' || p[nlen] == '\0')) {
			return true;
		}
		while (*p && *p != ' ') {
			p++;
		}
	}
	return false;
}

static MTLFunctionConstantValues *
make_constant_values(NSDictionary<NSString *, MTLFunctionConstant *> *fcDict, const char *hex_line)
{
	MTLFunctionConstantValues *cv = [[MTLFunctionConstantValues alloc] init];
	NSMutableDictionary<NSNumber *, NSNumber *> *typeByIdx = [NSMutableDictionary dictionary];

	for (MTLFunctionConstant *fc in [fcDict allValues]) {
		typeByIdx[@(fc.index)] = @(fc.type);
	}

	const char *p = hex_line;
	while (*p) {
		while (*p == ' ') {
			p++;
		}
		if (!*p) {
			break;
		}
		char *eq = NULL;
		unsigned long idx = strtoul(p, &eq, 10);
		if (eq == p || *eq != '=') {
			break;
		}
		p = eq + 1;
		uint8_t bytes[32];
		memset(bytes, 0, sizeof(bytes));
		unsigned nbytes = 0;
		while (p[0] && p[1] && p[0] != ' ' && p[1] != ' ' && nbytes < sizeof(bytes)) {
			char hx[3] = { p[0], p[1], '\0' };
			bytes[nbytes++] = (uint8_t)strtoul(hx, NULL, 16);
			p += 2;
		}
		while (*p && *p != ' ') {
			p++;
		}
		NSNumber *tnum = typeByIdx[@(idx)];
		if (tnum != nil && nbytes > 0) {
			[cv setConstantValue:bytes type:(MTLDataType)[tnum unsignedIntegerValue] atIndex:idx];
		}
	}
	return cv;
}

@interface WarmupItem : NSObject
@property (nonatomic, copy) NSString *label;
@property (nonatomic, strong) id<MTLFunction> vert;
@property (nonatomic, strong) id<MTLFunction> frag;
@property (nonatomic, strong) MTLVertexDescriptor *vd;
@property (nonatomic) MTLPixelFormat colorFmt;
@end

@implementation WarmupItem
@end

static MTLVertexDescriptor *
make_ca_vd(bool compact16)
{
	MTLVertexDescriptor *vd = [[MTLVertexDescriptor alloc] init];

	if (compact16) {
		vd.attributes[0].format = (MTLVertexFormat)29;
		vd.attributes[0].offset = 0;
		vd.attributes[0].bufferIndex = 1;
		vd.attributes[3].format = (MTLVertexFormat)27;
		vd.attributes[3].offset = 8;
		vd.attributes[3].bufferIndex = 1;
		vd.layouts[1].stride = 16;
		vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
		vd.layouts[1].stepRate = 1;
	} else {
		vd.attributes[0].format = (MTLVertexFormat)31;
		vd.attributes[0].offset = 0;
		vd.attributes[0].bufferIndex = 1;
		vd.attributes[1].format = (MTLVertexFormat)29;
		vd.attributes[1].offset = 16;
		vd.attributes[1].bufferIndex = 1;
		vd.attributes[2].format = (MTLVertexFormat)29;
		vd.attributes[2].offset = 24;
		vd.attributes[2].bufferIndex = 1;
		vd.attributes[3].format = (MTLVertexFormat)27;
		vd.attributes[3].offset = 32;
		vd.attributes[3].bufferIndex = 1;
		vd.layouts[1].stride = 48;
		vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
		vd.layouts[1].stepRate = 1;
	}
	return vd;
}

static pthread_mutex_t g_tap_mtx = PTHREAD_MUTEX_INITIALIZER;
struct tap_pt {
	int x;
	int y;
};
static struct tap_pt g_taps[32];
static unsigned g_tap_head = 0;
static unsigned g_tap_tail = 0;
static volatile int g_accept_taps = 0;
static int g_touch_fd = -1;

static void *
touch_reader_main(void *arg)
{
	(void)arg;
	for (;;) {
		struct hakios_touch_ev ev;
		ssize_t n = read(g_touch_fd, &ev, sizeof(ev));
		if (n != (ssize_t)sizeof(ev)) {
			if (n <= 0 && errno != EINTR) {
				break;
			}
			continue;
		}
		if (!g_accept_taps || ev.type != TOUCH_DOWN) {
			continue;
		}
		int tx = (int)((uint64_t)ev.x * FB_W / 65535ULL);
		int ty = (int)((uint64_t)ev.y * FB_H / 65535ULL);
		pthread_mutex_lock(&g_tap_mtx);
		if ((g_tap_tail - g_tap_head) < 32) {
			g_taps[g_tap_tail++ % 32] = (struct tap_pt){ tx, ty };
		}
		pthread_mutex_unlock(&g_tap_mtx);
	}
	return NULL;
}

static bool
pop_tap(int *tx, int *ty)
{
	bool got = false;
	pthread_mutex_lock(&g_tap_mtx);
	if (g_tap_head != g_tap_tail) {
		struct tap_pt pt = g_taps[g_tap_head++ % 32];
		*tx = pt.x;
		*ty = pt.y;
		got = true;
	}
	pthread_mutex_unlock(&g_tap_mtx);
	return got;
}

int
main(void)
{
	@autoreleasepool {
		setvbuf(stdout, NULL, _IONBF, 0);
		printf("shader_warmup: starting\n");

		io_connect_t fbConn = open_framebuffer();
		if (fbConn == MACH_PORT_NULL) {
			printf("shader_warmup: no disp0 framebuffer, skipping UI\n");
			fflush(stdout);
			_exit(0);
		}

		NSDictionary *props = @{
			(id)kIOSurfaceWidth: @FB_W,
			(id)kIOSurfaceHeight: @FB_H,
			(id)kIOSurfaceBytesPerElement: @4,
			(id)kIOSurfaceBytesPerRow: @FB_STRIDE,
			(id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
		};
		IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
		if (surface == NULL) {
			printf("shader_warmup: IOSurfaceCreate failed, skipping UI\n");
			IOServiceClose(fbConn);
			fflush(stdout);
			_exit(0);
		}

		mkdir_p_world(CACHE_NIR);
		mkdir_p_world(CACHE_PANFROST);
		chmod_tree(CACHE_ROOT);

		g_touch_fd = open(TOUCH_DEV, O_RDONLY);
		if (g_touch_fd >= 0) {
			pthread_t tid;
			pthread_attr_t attr;
			pthread_attr_init(&attr);
			pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
			if (pthread_create(&tid, &attr, touch_reader_main, NULL) != 0) {
				close(g_touch_fd);
				g_touch_fd = -1;
			}
			pthread_attr_destroy(&attr);
		}

		unsigned existing_nir = count_files_in(CACHE_NIR);
		IOSurfaceLock(surface, 0, NULL);
		uint32_t *px_init = (uint32_t *)IOSurfaceGetBaseAddress(surface);
		if (px_init != NULL) {
			draw_menu_screen(px_init, COUNTDOWN_SECS, existing_nir);
		}
		IOSurfaceUnlock(surface, 0, NULL);
		present_surface(fbConn, surface);
		printf("shader_warmup: menu presented (existing_nir=%u)\n", existing_nir);

		usleep(150000);
		g_accept_taps = 1;

		bool start_compile = false;
		int last_shown_sec = COUNTDOWN_SECS;
		double t_menu = now_sec();

		for (;;) {
			double elapsed = now_sec() - t_menu;
			int left = COUNTDOWN_SECS - (int)elapsed;

			if (left <= 0) {
				break;
			}
			if (left != last_shown_sec) {
				last_shown_sec = left;
				IOSurfaceLock(surface, 0, NULL);
				uint32_t *px = (uint32_t *)IOSurfaceGetBaseAddress(surface);
				if (px != NULL) {
					draw_menu_screen(px, left, existing_nir);
				}
				IOSurfaceUnlock(surface, 0, NULL);
				present_surface(fbConn, surface);
			}
			int tx = 0, ty = 0;
			while (pop_tap(&tx, &ty)) {
				printf("shader_warmup: tap (%d, %d)\n", tx, ty);
				if (tx >= BTN1_X && tx <= BTN1_X + BTN1_W &&
				    ty >= BTN1_Y && ty <= BTN1_Y + BTN1_H) {
					start_compile = true;
					break;
				}
				if (tx >= BTN2_X && tx <= BTN2_X + BTN2_W &&
				    ty >= BTN2_Y && ty <= BTN2_Y + BTN2_H) {
					start_compile = false;
					left = 0;
					break;
				}
			}
			if (start_compile || left <= 0) {
				break;
			}
			usleep(16000);
		}

		g_accept_taps = 0;

		if (!start_compile) {
			IOSurfaceLock(surface, 0, NULL);
			uint32_t *pxs = (uint32_t *)IOSurfaceGetBaseAddress(surface);
			if (pxs != NULL) {
				draw_compile_screen(pxs, 1, 1, 0, 0, 0.0,
				                    "STARTING LAUNCHD + SPRINGBOARD", "BOOTING IOS...");
			}
			IOSurfaceUnlock(surface, 0, NULL);
			present_surface(fbConn, surface);
			printf("shader_warmup: skipped -> booting iOS\n");
			CFRelease(surface);
			IOServiceClose(fbConn);
			fflush(stdout);
			_exit(0);
		}

		double t_start = now_sec();
		IOSurfaceLock(surface, 0, NULL);
		uint32_t *px0 = (uint32_t *)IOSurfaceGetBaseAddress(surface);
		if (px0 != NULL) {
			draw_compile_screen(px0, 0, 1, 0, 0, 0.0, "INITIALIZING METAL + QUARTZCORE...", "COMPILING SHADERS");
		}
		IOSurfaceUnlock(surface, 0, NULL);
		present_surface(fbConn, surface);

		unsigned total = 0, ok_cnt = 0, err_cnt = 0;
		bool metal_ok = true;
		NSMutableArray<WarmupItem *> *items = [NSMutableArray array];

		@try {
			id<MTLDevice> device = MTLCreateSystemDefaultDevice();
			NSError *err = nil;
			id<MTLLibrary> lib = nil;
			if (device != nil) {
				lib = [device newLibraryWithURL:[NSURL fileURLWithPath:@QC_METALLIB] error:&err];
			}
			if (device == nil || lib == nil) {
				metal_ok = false;
				printf("shader_warmup: Metal/metallib init failed: %s\n",
				       err != nil ? [[err localizedDescription] UTF8String] : "nil device");
				IOSurfaceLock(surface, 0, NULL);
				uint32_t *pxe = (uint32_t *)IOSurfaceGetBaseAddress(surface);
				if (pxe != NULL) {
					draw_compile_screen(pxe, 0, 1, 0, 1, now_sec() - t_start,
					                    "METAL INIT ERROR - SKIPPING TO IOS", "ERROR");
				}
				IOSurfaceUnlock(surface, 0, NULL);
				present_surface(fbConn, surface);
				sleep(2);
			} else {
				MTLVertexDescriptor *vd48 = make_ca_vd(false);
				MTLVertexDescriptor *vd16 = make_ca_vd(true);
				void (^addPair)(NSString *, NSString *, NSString *, MTLPixelFormat, MTLVertexDescriptor *) =
				    ^(NSString *label, NSString *vname, NSString *fname, MTLPixelFormat fmt, MTLVertexDescriptor *vd) {
					id<MTLFunction> vf = [lib newFunctionWithName:vname];
					id<MTLFunction> ff = [lib newFunctionWithName:fname];
					if (vf != nil && ff != nil) {
						WarmupItem *it = [[WarmupItem alloc] init];
						it.label = label;
						it.vert = vf;
						it.frag = ff;
						it.vd = vd;
						it.colorFmt = fmt;
						[items addObject:it];
					}
				};

				/* 1. Non-specialized CoreAnimation render shaders */
				addPair(@"DOWNSAMPLE 4X BGRA", @"downsample_blur_vert_lph", @"downsample_4_frag_lph", MTLPixelFormatBGRA8Unorm, vd48);
				addPair(@"DOWNSAMPLE 4X FP16", @"downsample_blur_vert_lph", @"downsample_4_frag_lph", MTLPixelFormatRGBA16Float, vd48);
				addPair(@"DOWNSAMPLE 8X BGRA", @"downsample_blur_vert_lph", @"downsample_8_frag_lph", MTLPixelFormatBGRA8Unorm, vd48);
				addPair(@"DOWNSAMPLE 8X FP16", @"downsample_blur_vert_lph", @"downsample_8_frag_lph", MTLPixelFormatRGBA16Float, vd48);
				addPair(@"NARROW BLUR 7 BGRA", @"downsample_blur_vert_lph", @"narrow_blur_7_frag_lph", MTLPixelFormatBGRA8Unorm, vd48);
				addPair(@"NARROW BLUR 11 BGRA", @"downsample_blur_vert_lph", @"narrow_blur_11_frag_lph", MTLPixelFormatBGRA8Unorm, vd48);
				addPair(@"NARROW BLUR 15 BGRA", @"downsample_blur_vert_lph", @"narrow_blur_15_frag_lph", MTLPixelFormatBGRA8Unorm, vd48);
				addPair(@"NARROW BLUR 19 BGRA", @"downsample_blur_vert_lph", @"narrow_blur_19_frag_lph", MTLPixelFormatBGRA8Unorm, vd48);
				addPair(@"NARROW BLUR 23 BGRA", @"downsample_blur_vert_lph", @"narrow_blur_23_frag_lph", MTLPixelFormatBGRA8Unorm, vd48);
				addPair(@"NARROW BLUR 23 FP16", @"downsample_blur_vert_lph", @"narrow_blur_23_frag_lph", MTLPixelFormatRGBA16Float, vd48);
				addPair(@"NARROW BLUR 27 BGRA", @"downsample_blur_vert_lph", @"narrow_blur_27_frag_lph", MTLPixelFormatBGRA8Unorm, vd48);
				addPair(@"SINGLE BLUR 3 BGRA", @"downsample_blur_vert_lph", @"single_pass_blur_3_lph", MTLPixelFormatBGRA8Unorm, vd48);
				addPair(@"ATTACHMENT CLEAR", @"path_blit_vert_lph", @"attachment_clear_frag_lph", MTLPixelFormatBGRA8Unorm, vd48);
				addPair(@"HOME AFFORDANCE", @"std_vert1_lph", @"home_affordance_base_lph", MTLPixelFormatBGRA8Unorm, vd48);

				/* 2. Specialized fixed_vert_lph_spc + fixed_frag_lph_cph variants */
				id<MTLFunction> v_300_5200_5300 = nil;
				id<MTLFunction> v_300_5201_5300 = nil;
				id<MTLFunction> v_300_5201_5301 = nil;
				id<MTLFunction> v_301_5200_5300 = nil;

				NSDictionary<NSString *, MTLFunctionConstant *> *vDict = nil;
				id<MTLFunction> baseFrag = nil;
				{
					id<MTLFunction> bv = [lib newFunctionWithName:@"fixed_vert_lph_spc"];
					if (bv != nil) {
						vDict = [bv functionConstantsDictionary];
					}
					baseFrag = [lib newFunctionWithName:@"fixed_frag_lph_cph"];
				}
				NSDictionary<NSString *, MTLFunctionConstant *> *fDict = [baseFrag functionConstantsDictionary];

				if (vDict != nil) {
					for (size_t i = 0; i < sizeof(kVertFcvals) / sizeof(kVertFcvals[0]); i++) {
						const char *vs = kVertFcvals[i];
						MTLFunctionConstantValues *vcv = make_constant_values(vDict, vs);
						err = nil;
						id<MTLFunction> sv = [lib newFunctionWithName:@"fixed_vert_lph_spc" constantValues:vcv error:&err];
						if (sv == nil) {
							continue;
						}
						if (fc_has_token(vs, "3=01")) {
							v_301_5200_5300 = sv;
						} else if (fc_has_token(vs, "52=01") && fc_has_token(vs, "53=01")) {
							v_300_5201_5301 = sv;
						} else if (fc_has_token(vs, "52=01")) {
							v_300_5201_5300 = sv;
						} else {
							v_300_5200_5300 = sv;
						}
					}
				}

				if (fDict != nil && v_300_5200_5300 != nil) {
					id<MTLFunction> first5200Frag = nil;
					for (size_t i = 0; i < sizeof(kFragFcvals) / sizeof(kFragFcvals[0]); i++) {
						const char *fs = kFragFcvals[i];
						MTLFunctionConstantValues *fcv = make_constant_values(fDict, fs);
						err = nil;
						id<MTLFunction> sf = [lib newFunctionWithName:@"fixed_frag_lph_cph" constantValues:fcv error:&err];
						if (sf == nil) {
							continue;
						}
						bool need3 = fc_has_token(fs, "3=01");
						bool need52 = fc_has_token(fs, "52=01");
						bool need53 = fc_has_token(fs, "53=01");
						id<MTLFunction> v = v_300_5200_5300;
						MTLVertexDescriptor *vd = vd48;
						if (need3 && v_301_5200_5300 != nil) {
							v = v_301_5200_5300;
							vd = vd16;
						} else if (need52 && need53 && v_300_5201_5301 != nil) {
							v = v_300_5201_5301;
						} else if (need52 && v_300_5201_5300 != nil) {
							v = v_300_5201_5300;
						}
						if (!need52 && first5200Frag == nil) {
							first5200Frag = sf;
						}
						WarmupItem *it = [[WarmupItem alloc] init];
						it.label = [NSString stringWithFormat:@"FIXED UBER #%zu / %zu",
						                     i + 1, sizeof(kFragFcvals) / sizeof(kFragFcvals[0])];
						it.vert = v;
						it.frag = sf;
						it.vd = vd;
						it.colorFmt = MTLPixelFormatBGRA8Unorm;
						[items addObject:it];
					}
					if (first5200Frag != nil && v_301_5200_5300 != nil) {
						WarmupItem *it = [[WarmupItem alloc] init];
						it.label = @"FIXED VERT 3=01 VARIANT";
						it.vert = v_301_5200_5300;
						it.frag = first5200Frag;
						it.vd = vd16;
						it.colorFmt = MTLPixelFormatBGRA8Unorm;
						[items addObject:it];
					}
				}

				total = (unsigned)[items count];
				MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];

				for (unsigned idx = 0; idx < total; idx++) {
					WarmupItem *it = items[idx];
					desc.vertexFunction = it.vert;
					desc.fragmentFunction = it.frag;
					desc.vertexDescriptor = it.vd;
					desc.colorAttachments[0].pixelFormat = it.colorFmt;

					err = nil;
					id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:desc error:&err];
					if (pso != nil) {
						ok_cnt++;
					} else {
						err_cnt++;
						printf("shader_warmup: pipeline '%s' err: %s\n", [it.label UTF8String],
						       err != nil ? [[err localizedDescription] UTF8String] : "nil");
					}

					IOSurfaceLock(surface, 0, NULL);
					uint32_t *px = (uint32_t *)IOSurfaceGetBaseAddress(surface);
					if (px != NULL) {
						draw_compile_screen(px, idx + 1, total, ok_cnt, err_cnt,
						                    now_sec() - t_start, [it.label UTF8String], "COMPILING SHADERS...");
					}
					IOSurfaceUnlock(surface, 0, NULL);
					present_surface(fbConn, surface);
				}

				chmod_tree(CACHE_ROOT);
			}
		} @catch (NSException *ex) {
			metal_ok = false;
			printf("shader_warmup: exception: %s\n", [[ex description] UTF8String]);
		}

		if (metal_ok) {
			unsigned final_nir = count_files_in(CACHE_NIR);
			double total_s = now_sec() - t_start;
			printf("shader_warmup: compiled ok=%u err=%u total=%u nir_files=%u in %.1fs\n",
			       ok_cnt, err_cnt, total, final_nir, total_s);

			char done_lbl[96];
			snprintf(done_lbl, sizeof(done_lbl), "CACHE READY: %u NIR SHADERS SAVED", final_nir);
			IOSurfaceLock(surface, 0, NULL);
			uint32_t *px = (uint32_t *)IOSurfaceGetBaseAddress(surface);
			if (px != NULL) {
				draw_compile_screen(px, total, total > 0 ? total : 1, ok_cnt, err_cnt,
				                    total_s, done_lbl, "DONE! BOOTING IOS...");
			}
			IOSurfaceUnlock(surface, 0, NULL);
			present_surface(fbConn, surface);
			sleep(1);
		}

		[items removeAllObjects];
		CFRelease(surface);
		IOServiceClose(fbConn);
		fflush(stdout);
		_exit(0);
	}
	return 0;
}
