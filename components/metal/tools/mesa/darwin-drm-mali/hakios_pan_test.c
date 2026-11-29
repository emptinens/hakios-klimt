/*
 * hakios_pan_test: Mesa's panfrost (Gallium) on Darwin, on the phone's Mali, through the HakiosMali
 * service. No API of Mesa's: a screen, a context (which is a panthor group and a tiler heap), a 64x64
 * RGBA8 render target cleared to a colour by the GPU (a fragment job), and the pixels read back.
 * The line "mali-mesa: ok=1" is the verdict.
 */
#include <stdio.h>
#include <string.h>

#include "pan_public.h"
#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/os_time.h"
#include "util/u_inlines.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"
#include "xf86drm.h"

static const driOptionDescription pan_driconf[] = {
#include "driinfo_panfrost.h"
};

int
main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	int fd = hakios_drm_open();
	if (fd < 0) {
		printf("mali-mesa: ok=0 no device\n");
		return 1;
	}
	driOptionCache info, options;
	driParseOptionInfo(&info, pan_driconf, ARRAY_SIZE(pan_driconf));
	driConfigFileParseParams params = { .driverName = "panfrost", .kernelDriverName = "panthor" };
	driParseConfigFiles(&options, &info, &params);
	struct pipe_screen_config config = { .options = &options, .options_info = &info };

	struct pipe_screen *screen = panfrost_create_screen(fd, &config, NULL);
	if (screen == NULL) {
		printf("mali-mesa: ok=0 panfrost_create_screen failed\n");
		return 1;
	}
	printf("mali-mesa: screen \"%s\" by \"%s\"\n", screen->get_name(screen), screen->get_vendor(screen));

	struct pipe_context *ctx = screen->context_create(screen, NULL, 0);
	if (ctx == NULL) {
		printf("mali-mesa: ok=0 context_create failed\n");
		return 1;
	}
	printf("mali-mesa: context up\n");

	struct pipe_resource templ = {
		.target = PIPE_TEXTURE_2D,
		.format = PIPE_FORMAT_R8G8B8A8_UNORM,
		.width0 = 64,
		.height0 = 64,
		.depth0 = 1,
		.array_size = 1,
		.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
		.usage = PIPE_USAGE_DEFAULT,
	};
	struct pipe_resource *rt = screen->resource_create(screen, &templ);
	if (rt == NULL) {
		printf("mali-mesa: ok=0 resource_create failed\n");
		return 1;
	}

	struct pipe_framebuffer_state fb;
	memset(&fb, 0, sizeof(fb));
	fb.width = 64;
	fb.height = 64;
	fb.nr_cbufs = 1;
	fb.cbufs[0].texture = rt;
	fb.cbufs[0].format = templ.format;
	ctx->set_framebuffer_state(ctx, &fb);

	union pipe_color_union colour = { .f = { 1.0f, 0.5f, 0.25f, 1.0f } };
	/* all four channels of colour buffer 0 (4 mask bits per buffer, as GL's ColorMask) */
	ctx->clear(ctx, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &colour, 0.0, 0);

	struct pipe_fence_handle *fence = NULL;
	ctx->flush(ctx, &fence, 0);
	bool done = fence != NULL && screen->fence_finish(screen, NULL, fence, 2000000000ULL);
	printf("mali-mesa: flushed, fence %s\n", done ? "signaled" : "NOT signaled");

	struct pipe_box box = { .x = 0, .y = 0, .z = 0, .width = 64, .height = 64, .depth = 1 };
	struct pipe_transfer *transfer = NULL;
	const uint8_t *px = ctx->texture_map(ctx, rt, 0, PIPE_MAP_READ, &box, &transfer);
	unsigned good = 0, first_bad = 0xffffffffu;
	uint32_t sample = 0;
	if (px != NULL) {
		for (unsigned y = 0; y < 64; y++) {
			const uint8_t *row = px + (size_t)y * transfer->stride;
			for (unsigned x = 0; x < 64; x++) {
				const uint8_t *p = row + x * 4;
				bool ok = p[0] == 0xff && (p[1] == 0x80 || p[1] == 0x7f) && (p[2] == 0x40 || p[2] == 0x3f) && p[3] == 0xff;
				if (ok) {
					good++;
				} else if (first_bad == 0xffffffffu) {
					first_bad = y * 64 + x;
				}
			}
		}
		memcpy(&sample, px, 4);
		ctx->texture_unmap(ctx, transfer);
	}
	printf("mali-mesa: ok=%d pixels_good=%u/4096 first=%#010x first_bad=%d fence=%d\n",
	    done && good == 4096, good, sample, (int)first_bad, done);

	pipe_resource_reference(&rt, NULL);
	screen->fence_reference(screen, &fence, NULL);
	ctx->destroy(ctx);
	screen->destroy(screen);
	return done && good == 4096 ? 0 : 1;
}
