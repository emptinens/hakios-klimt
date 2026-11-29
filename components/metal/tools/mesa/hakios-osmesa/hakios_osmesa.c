/*
 * OSMesa for HakiOS on Mesa main: the four calls userland/userland/src/gl_osmesa.c makes
 * (OSMesaCreateContextAttribs, OSMesaMakeCurrent, OSMesaGetProcAddress, OSMesaDestroyContext), over
 * Gallium's state tracker and the phone's Mali (panfrost, through the HakiosMali service: src/darwin-drm-mali).
 * Mesa dropped its own OSMesa in 25.1; this is the Haiku frontend's (frontends/hgl) shape with OSMesa's API.
 *
 * The "window" is memory the caller hands over: the colour buffer is the GPU's, and is copied into that
 * memory when the context is flushed to its front buffer (glFlush/glFinish on a single-buffered visual).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "GL/gl.h"
#include "glapi/glapi.h"
#include "pan_public.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "state_tracker/st_context.h"
#include "frontend/api.h"
#include "frontend/winsys_handle.h"
#include "util/driconf.h"
#include "util/u_atomic.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "util/xmlconfig.h"
#include "xf86drm.h"
#include "drm-uapi/drm_fourcc.h"

#define OSMESA_FORMAT                0x22
#define OSMESA_DEPTH_BITS            0x30
#define OSMESA_STENCIL_BITS          0x31
#define OSMESA_ACCUM_BITS            0x32
#define OSMESA_PROFILE               0x33
#define OSMESA_CORE_PROFILE          0x34
#define OSMESA_COMPAT_PROFILE        0x35
#define OSMESA_CONTEXT_MAJOR_VERSION 0x36
#define OSMESA_CONTEXT_MINOR_VERSION 0x37
#define OSMESA_ES_PROFILE            0x38

#define PUBLIC_API __attribute__((visibility("default")))

struct osmesa_buffer {
	struct pipe_frontend_drawable base;
	struct st_visual visual;
	struct pipe_screen *screen;
	struct pipe_resource *textures[ST_ATTACHMENT_COUNT];
	unsigned width, height;
	void *user;                     /* the caller's memory: width * height RGBA8 */
};

typedef struct osmesa_context {
	struct st_context *st;
	struct st_visual visual;
	struct osmesa_buffer *buffer;
} *OSMesaContext;

typedef void (*OSMESAproc)(void);
PUBLIC_API OSMesaContext OSMesaCreateContextAttribs(const int *attribs, OSMesaContext share);
PUBLIC_API GLboolean OSMesaMakeCurrent(OSMesaContext c, void *buffer, GLenum type, GLsizei width, GLsizei height);
PUBLIC_API void OSMesaDestroyContext(OSMesaContext c);
PUBLIC_API OSMESAproc OSMesaGetProcAddress(const char *name);

static const driOptionDescription pan_driconf[] = {
#include "driinfo_panfrost.h"
};

static struct pipe_frontend_screen *fscreen;
static driOptionCache option_info, options;
static uint32_t drawable_id;
static int gpu_fd = -1;

/* OES_EGL_image with the IOSurface's ID as the image (as the Adreno's OSMesa did): a texture made of the surface's pages */
static bool
osmesa_get_egl_image(struct pipe_frontend_screen *fs, void *image, struct st_egl_image *out)
{
	uint32_t surface = (uint32_t)(uintptr_t)image;
	struct hakios_drm_surface s = { .surface = surface };
	if (hakios_drm_surface(gpu_fd, &s) != 0 || s.pixel_format != 0x42475241u /* 'BGRA' */ || s.planes > 1)
		return false;
	struct pipe_resource templ;
	memset(&templ, 0, sizeof(templ));
	templ.target = PIPE_TEXTURE_2D;
	templ.format = PIPE_FORMAT_B8G8R8A8_UNORM;
	templ.width0 = s.width;
	templ.height0 = s.height;
	templ.depth0 = 1;
	templ.array_size = 1;
	templ.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
	struct winsys_handle h;
	memset(&h, 0, sizeof(h));
	h.type = WINSYS_HANDLE_TYPE_FD;
	h.handle = surface;
	h.stride = s.row_bytes;
	h.offset = s.offset;
	h.size = s.size;
	h.modifier = DRM_FORMAT_MOD_LINEAR;
	h.format = templ.format;
	memset(out, 0, sizeof(*out));
	out->texture = fs->screen->resource_from_handle(fs->screen, &templ, &h, 0);
	if (out->texture == NULL) {
		printf("hakios-osmesa: IOSurface %u (%ux%u, %u bytes a row) refused by the driver\n", surface, s.width, s.height, s.row_bytes);
		return false;
	}
	out->format = templ.format;
	return true;
}

static bool
osmesa_validate_egl_image(struct pipe_frontend_screen *fs, void *image)
{
	(void)fs;
	return image != NULL;
}

static struct pipe_frontend_screen *
osmesa_screen(void)
{
	if (fscreen != NULL) {
		return fscreen;
	}
	/* diagnostics: Mesa's own log (and its reasons) on stderr, which is the console here */
	setenv("MESA_DEBUG", "1", 0);
	setenv("MESA_LOG_LEVEL", "debug", 0);
	setenv("MESA_LOG", "stderr", 0);
	/* diagnostics: no transaction elimination (CRC), no AFBC, synchronous submits */
	setenv("PAN_MESA_DEBUG", "nocrc,noafbc,sync", 0);
	int fd = hakios_drm_open();
	if (fd < 0) {
		fprintf(stderr, "hakios-osmesa: no GPU device (HakiosMali)\n");
		return NULL;
	}
	gpu_fd = fd;
	driParseOptionInfo(&option_info, pan_driconf, ARRAY_SIZE(pan_driconf));
	driConfigFileParseParams params = { .driverName = "panfrost", .kernelDriverName = "panthor" };
	driParseConfigFiles(&options, &option_info, &params);
	struct pipe_screen_config config = { .options = &options, .options_info = &option_info };
	struct pipe_screen *screen = panfrost_create_screen(fd, &config, NULL);
	if (screen == NULL) {
		fprintf(stderr, "hakios-osmesa: panfrost_create_screen failed\n");
		return NULL;
	}
	fscreen = CALLOC_STRUCT(pipe_frontend_screen);
	fscreen->screen = screen;
	fscreen->broken_invalidate = true;
	fscreen->get_egl_image = osmesa_get_egl_image;
	fscreen->validate_egl_image = osmesa_validate_egl_image;
	return fscreen;
}

/* the colour attachment, copied into the caller's memory, bottom row first as OSMesa's is */
static bool
osmesa_flush_front(struct st_context *st, struct pipe_frontend_drawable *drawable, enum st_attachment_type statt)
{
	struct osmesa_buffer *b = (struct osmesa_buffer *)drawable;
	struct pipe_resource *res = b->textures[statt];
	struct pipe_context *pipe = st->pipe;

	if (res == NULL || b->user == NULL) {
		return true;
	}
	struct pipe_box box = { .x = 0, .y = 0, .z = 0, .width = (int)b->width, .height = (int)b->height, .depth = 1 };
	struct pipe_transfer *transfer = NULL;
	const uint8_t *map = pipe->texture_map(pipe, res, 0, PIPE_MAP_READ, &box, &transfer);
	if (map == NULL) {
		return false;
	}
	for (unsigned y = 0; y < b->height; y++) {
		memcpy((uint8_t *)b->user + (size_t)(b->height - 1 - y) * b->width * 4,
		    map + (size_t)y * transfer->stride, (size_t)b->width * 4);
	}
	pipe->texture_unmap(pipe, transfer);
	return true;
}

static bool
osmesa_validate(struct st_context *st, struct pipe_frontend_drawable *drawable, const enum st_attachment_type *statts,
    unsigned count, struct pipe_resource **out, struct pipe_resource **resolve)
{
	struct osmesa_buffer *b = (struct osmesa_buffer *)drawable;
	(void)st;
	(void)resolve;

	for (unsigned i = 0; i < count; i++) {
		enum st_attachment_type a = statts[i];
		if (b->textures[a] == NULL) {
			struct pipe_resource templ;
			memset(&templ, 0, sizeof(templ));
			templ.target = PIPE_TEXTURE_2D;
			templ.width0 = b->width;
			templ.height0 = b->height;
			templ.depth0 = 1;
			templ.array_size = 1;
			if (a == ST_ATTACHMENT_DEPTH_STENCIL) {
				templ.format = b->visual.depth_stencil_format;
				templ.bind = PIPE_BIND_DEPTH_STENCIL;
			} else {
				templ.format = b->visual.color_format;
				templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
			}
			if (templ.format == PIPE_FORMAT_NONE) {
				continue;
			}
			b->textures[a] = b->screen->resource_create(b->screen, &templ);
			if (b->textures[a] == NULL) {
				return false;
			}
		}
		pipe_resource_reference(&out[i], b->textures[a]);
	}
	return true;
}

static struct osmesa_buffer *
osmesa_buffer_new(struct st_visual *visual, unsigned width, unsigned height, void *user)
{
	struct osmesa_buffer *b = CALLOC_STRUCT(osmesa_buffer);
	b->visual = *visual;
	b->screen = fscreen->screen;
	b->width = width;
	b->height = height;
	b->user = user;
	b->base.visual = &b->visual;
	b->base.flush_front = osmesa_flush_front;
	b->base.validate = osmesa_validate;
	b->base.fscreen = fscreen;
	p_atomic_set(&b->base.stamp, 1);
	b->base.ID = p_atomic_inc_return(&drawable_id);
	return b;
}

static void
osmesa_buffer_free(struct osmesa_buffer *b)
{
	if (b == NULL) {
		return;
	}
	for (unsigned i = 0; i < ST_ATTACHMENT_COUNT; i++) {
		pipe_resource_reference(&b->textures[i], NULL);
	}
	FREE(b);
}

PUBLIC_API OSMesaContext
OSMesaCreateContextAttribs(const int *attribs, OSMesaContext share)
{
	int depth = 0, stencil = 0, profile = OSMESA_COMPAT_PROFILE, major = 1, minor = 0;

	for (unsigned i = 0; attribs != NULL && attribs[i] != 0; i += 2) {
		switch (attribs[i]) {
		case OSMESA_DEPTH_BITS: depth = attribs[i + 1]; break;
		case OSMESA_STENCIL_BITS: stencil = attribs[i + 1]; break;
		case OSMESA_PROFILE: profile = attribs[i + 1]; break;
		case OSMESA_CONTEXT_MAJOR_VERSION: major = attribs[i + 1]; break;
		case OSMESA_CONTEXT_MINOR_VERSION: minor = attribs[i + 1]; break;
		default: break;             /* (OSMESA_FORMAT: RGBA is the only one) */
		}
	}
	if (osmesa_screen() == NULL) {
		return NULL;
	}

	struct osmesa_context *c = CALLOC_STRUCT(osmesa_context);
	c->visual.color_format = PIPE_FORMAT_R8G8B8A8_UNORM;
	c->visual.depth_stencil_format = depth > 0 || stencil > 0 ? PIPE_FORMAT_Z24_UNORM_S8_UINT : PIPE_FORMAT_NONE;
	c->visual.accum_format = PIPE_FORMAT_NONE;
	c->visual.buffer_mask = ST_ATTACHMENT_FRONT_LEFT_MASK |
	    (c->visual.depth_stencil_format != PIPE_FORMAT_NONE ? ST_ATTACHMENT_DEPTH_STENCIL_MASK : 0);

	struct st_context_attribs a;
	memset(&a, 0, sizeof(a));
	a.visual = c->visual;
	a.major = major;
	a.minor = minor;
	if (profile == OSMESA_ES_PROFILE) {
		a.profile = API_OPENGLES2;
		if (a.major < 2) {
			a.major = 2;
		}
	} else if (profile == OSMESA_CORE_PROFILE) {
		a.profile = API_OPENGL_CORE;
	} else {
		a.profile = API_OPENGL_COMPAT;
	}

	/* diagnostics: can the driver make a pipe context at all (a panthor group and its heap)? */
	struct pipe_context *probe = fscreen->screen->context_create(fscreen->screen, NULL, 0);
	printf("hakios-osmesa: probe context_create=%p profile=%d version=%u.%u\n", (void *)probe, (int)a.profile,
	    a.major, a.minor);
	if (probe != NULL) {
		probe->destroy(probe);
	}

	enum st_context_error error;
	c->st = st_api_create_context(fscreen, &a, &error, share != NULL ? share->st : NULL);
	if (c->st == NULL) {
		printf("hakios-osmesa: st_api_create_context failed (%d) for profile %d %u.%u\n", error, (int)a.profile,
		    a.major, a.minor);
		/* diagnostics: the same with no version asked, then as compatibility GL */
		a.major = 2;
		a.minor = 0;
		c->st = st_api_create_context(fscreen, &a, &error, share != NULL ? share->st : NULL);
		printf("hakios-osmesa: retry ES 2.0: %s (%d)\n", c->st ? "ok" : "failed", error);
		if (c->st == NULL) {
			a.profile = API_OPENGL_COMPAT;
			a.major = 1;
			a.minor = 0;
			c->st = st_api_create_context(fscreen, &a, &error, share != NULL ? share->st : NULL);
			printf("hakios-osmesa: retry compat 1.0: %s (%d)\n", c->st ? "ok" : "failed", error);
		}
		if (c->st == NULL) {
			FREE(c);
			return NULL;
		}
	}
	printf("hakios-osmesa: context made, GL version %u (x10), api %d\n", c->st->ctx->Version, (int)c->st->ctx->API);
	c->st->frontend_context = c;
	return c;
}

PUBLIC_API GLboolean
OSMesaMakeCurrent(OSMesaContext c, void *buffer, GLenum type, GLsizei width, GLsizei height)
{
	(void)type;
	if (c == NULL) {
		return st_api_make_current(NULL, NULL, NULL) ? GL_TRUE : GL_FALSE;
	}
	if (buffer == NULL || width <= 0 || height <= 0) {
		return GL_FALSE;
	}
	if (c->buffer == NULL || c->buffer->user != buffer || c->buffer->width != (unsigned)width ||
	    c->buffer->height != (unsigned)height) {
		struct osmesa_buffer *old = c->buffer;
		c->buffer = osmesa_buffer_new(&c->visual, (unsigned)width, (unsigned)height, buffer);
		if (!st_api_make_current(c->st, &c->buffer->base, &c->buffer->base)) {
			return GL_FALSE;
		}
		osmesa_buffer_free(old);
		return GL_TRUE;
	}
	return st_api_make_current(c->st, &c->buffer->base, &c->buffer->base) ? GL_TRUE : GL_FALSE;
}

PUBLIC_API void
OSMesaDestroyContext(OSMesaContext c)
{
	if (c == NULL) {
		return;
	}
	st_context_flush(c->st, 0, NULL, NULL, NULL);
	st_destroy_context(c->st);
	osmesa_buffer_free(c->buffer);
	FREE(c);
}

PUBLIC_API OSMESAproc
OSMesaGetProcAddress(const char *name)
{
	return (OSMESAproc)_mesa_glapi_get_proc_address(name);
}
