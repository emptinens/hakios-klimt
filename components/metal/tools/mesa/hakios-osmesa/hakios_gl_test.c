/*
 * hakios_gl_test: OpenGL ES 3 on the phone's Mali through libOSMesa (hakios_osmesa.c): a context, a 64x64
 * window cleared to blue, a triangle drawn green over its middle by a vertex and a fragment shader, then
 * glReadPixels of a corner (blue) and of the centre (green). The line "mali-gl: ok=1" is the verdict.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <IOSurface/IOSurfaceRef.h>
#include <CoreFoundation/CoreFoundation.h>

typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef float GLfloat;
typedef char GLchar;
typedef unsigned char GLubyte, GLboolean;

#define GL_COLOR_BUFFER_BIT     0x4000
#define GL_TRIANGLES            0x0004
#define GL_FLOAT                0x1406
#define GL_RGBA                 0x1908
#define GL_UNSIGNED_BYTE        0x1401
#define GL_VERTEX_SHADER        0x8B31
#define GL_FRAGMENT_SHADER      0x8B30
#define GL_COMPILE_STATUS       0x8B81
#define GL_LINK_STATUS          0x8B82
#define GL_ARRAY_BUFFER         0x8892
#define GL_STATIC_DRAW          0x88E4
#define GL_RENDERER             0x1F01
#define GL_VERSION              0x1F02
#define GL_TEXTURE_2D           0x0DE1
#define GL_FRAMEBUFFER          0x8D40
#define GL_COLOR_ATTACHMENT0    0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5

typedef struct osmesa_context *OSMesaContext;
extern OSMesaContext OSMesaCreateContextAttribs(const int *attributes, OSMesaContext share);
extern GLboolean OSMesaMakeCurrent(OSMesaContext context, void *buffer, GLenum type, GLsizei width, GLsizei height);
extern void OSMesaDestroyContext(OSMesaContext context);
extern void (*OSMesaGetProcAddress(const char *name))(void);

#define GL(ret, name, ...) static ret (*name)(__VA_ARGS__)
GL(void, glClearColor, GLfloat, GLfloat, GLfloat, GLfloat);
GL(void, glClear, GLbitfield);
GL(void, glViewport, GLint, GLint, GLsizei, GLsizei);
GL(GLuint, glCreateShader, GLenum);
GL(void, glShaderSource, GLuint, GLsizei, const GLchar *const *, const GLint *);
GL(void, glCompileShader, GLuint);
GL(void, glGetShaderiv, GLuint, GLenum, GLint *);
GL(void, glGetShaderInfoLog, GLuint, GLsizei, GLsizei *, GLchar *);
GL(GLuint, glCreateProgram, void);
GL(void, glAttachShader, GLuint, GLuint);
GL(void, glLinkProgram, GLuint);
GL(void, glGetProgramiv, GLuint, GLenum, GLint *);
GL(void, glUseProgram, GLuint);
GL(void, glGenBuffers, GLsizei, GLuint *);
GL(void, glBindBuffer, GLenum, GLuint);
GL(void, glBufferData, GLenum, intptr_t, const void *, GLenum);
GL(void, glGenVertexArrays, GLsizei, GLuint *);
GL(void, glBindVertexArray, GLuint);
GL(void, glVertexAttribPointer, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
GL(void, glEnableVertexAttribArray, GLuint);
GL(void, glDrawArrays, GLenum, GLint, GLsizei);
GL(void, glFinish, void);
GL(void, glReadPixels, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
GL(const GLubyte *, glGetString, GLenum);
GL(GLenum, glGetError, void);
GL(void, glGenTextures, GLsizei, GLuint *);
GL(void, glBindTexture, GLenum, GLuint);
GL(void, glGenFramebuffers, GLsizei, GLuint *);
GL(void, glBindFramebuffer, GLenum, GLuint);
GL(void, glFramebufferTexture2D, GLenum, GLenum, GLenum, GLuint, GLint);
GL(GLenum, glCheckFramebufferStatus, GLenum);
static void (*glEGLImageTargetTexture2DOES)(GLenum, void *);
static void (*glGetTexLevelParameteriv)(GLenum, GLint, GLenum, GLint *);
static void (*glTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);

#define LOAD(name) (*(void (**)(void))&name = OSMesaGetProcAddress(#name), name != NULL)

static GLuint
shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	GLint ok = 0;
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512] = { 0 };
		glGetShaderInfoLog(s, sizeof(log) - 1, NULL, log);
		printf("mali-gl: shader failed: %s\n", log);
	}
	return s;
}

int
main(void)
{
	static uint8_t window[64 * 64 * 4];
	setvbuf(stdout, NULL, _IONBF, 0);

	const int attributes[] = { 0x22, 0x1908, 0x30, 24, 0x31, 8, 0x33, 0x38, 0x36, 3, 0x37, 0, 0 };
	OSMesaContext ctx = OSMesaCreateContextAttribs(attributes, NULL);
	if (ctx == NULL || !OSMesaMakeCurrent(ctx, window, GL_UNSIGNED_BYTE, 64, 64)) {
		printf("mali-gl: ok=0 no context (%p)\n", (void *)ctx);
		return 1;
	}
	int loaded = LOAD(glClearColor) & LOAD(glClear) & LOAD(glViewport) & LOAD(glCreateShader) & LOAD(glShaderSource) &
	    LOAD(glCompileShader) & LOAD(glGetShaderiv) & LOAD(glGetShaderInfoLog) & LOAD(glCreateProgram) &
	    LOAD(glAttachShader) & LOAD(glLinkProgram) & LOAD(glGetProgramiv) & LOAD(glUseProgram) & LOAD(glGenBuffers) &
	    LOAD(glBindBuffer) & LOAD(glBufferData) & LOAD(glGenVertexArrays) & LOAD(glBindVertexArray) &
	    LOAD(glVertexAttribPointer) & LOAD(glEnableVertexAttribArray) & LOAD(glDrawArrays) & LOAD(glFinish) &
	    LOAD(glReadPixels) & LOAD(glGetString) & LOAD(glGetError);
	if (!loaded) {
		printf("mali-gl: ok=0 missing GL entry points\n");
		return 1;
	}
	printf("mali-gl: renderer \"%s\" version \"%s\"\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));

	GLuint vs = shader(GL_VERTEX_SHADER,
	    "#version 300 es\nlayout(location=0) in vec2 p;\nvoid main(){ gl_Position = vec4(p, 0.0, 1.0); }\n");
	GLuint fs = shader(GL_FRAGMENT_SHADER,
	    "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main(){ c = vec4(0.0, 1.0, 0.0, 1.0); }\n");
	GLuint prog = glCreateProgram();
	GLint linked = 0;
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glLinkProgram(prog);
	glGetProgramiv(prog, GL_LINK_STATUS, &linked);

	static const GLfloat tri[] = { -0.5f, -0.5f, 0.5f, -0.5f, 0.0f, 0.5f };
	GLuint vbo, vao;
	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
	glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, NULL);
	glEnableVertexAttribArray(0);

	glViewport(0, 0, 64, 64);
	glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(prog);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glFinish();

	uint8_t corner[4] = { 0 }, centre[4] = { 0 };
	glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
	glReadPixels(32, 28, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, centre);
	GLenum err = glGetError();
	int ok = linked && err == 0 && corner[0] == 0 && corner[1] == 0 && corner[2] == 0xff && centre[0] == 0 &&
	    centre[1] == 0xff && centre[2] == 0;
	printf("mali-gl: ok=%d linked=%d err=%#x corner=%02x%02x%02x%02x centre=%02x%02x%02x%02x\n", ok, linked, err,
	    corner[0], corner[1], corner[2], corner[3], centre[0], centre[1], centre[2], centre[3]);
	/* the second test: draw into an IOSurface, through an EGLImage made of it */
	int w = 64, h = 64, bpe = 4, fmt = 0x42475241;
	CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFNumberRef nw = CFNumberCreate(NULL, kCFNumberIntType, &w), nh = CFNumberCreate(NULL, kCFNumberIntType, &h);
	CFNumberRef nb = CFNumberCreate(NULL, kCFNumberIntType, &bpe), nf = CFNumberCreate(NULL, kCFNumberIntType, &fmt);
	CFDictionarySetValue(props, kIOSurfaceWidth, nw);
	CFDictionarySetValue(props, kIOSurfaceHeight, nh);
	CFDictionarySetValue(props, kIOSurfaceBytesPerElement, nb);
	CFDictionarySetValue(props, kIOSurfacePixelFormat, nf);
	IOSurfaceRef surf = IOSurfaceCreate(props);
	int loaded2 = LOAD(glGenTextures) & LOAD(glBindTexture) & LOAD(glGenFramebuffers) & LOAD(glBindFramebuffer) &
	    LOAD(glFramebufferTexture2D) & LOAD(glCheckFramebufferStatus) & LOAD(glEGLImageTargetTexture2DOES) &
	    LOAD(glGetTexLevelParameteriv) & LOAD(glTexSubImage2D);
	uint32_t sid = surf != NULL ? IOSurfaceGetID(surf) : 0;
	GLenum err1 = 0, status = 0;
	uint8_t corner2[4] = { 0 }, centre2[4] = { 0 };
	int ok2 = 0;
	if (surf != NULL && loaded2) {
		printf("mali-gl-surface: surface id=%u w=%zu h=%zu bpr=%zu base=%p\n", IOSurfaceGetID(surf), IOSurfaceGetWidth(surf),
		    IOSurfaceGetHeight(surf), IOSurfaceGetBytesPerRow(surf), IOSurfaceGetBaseAddress(surf));
		GLuint tex = 0, fbo = 0;
		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, (void *)(uintptr_t)sid);
		err1 = glGetError();
		{
			GLint tw = 0, th = 0, tf = 0;
			glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1000, &tw);
			glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1001, &th);
			glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, 0x1003, &tf);
			printf("mali-gl-surface: tex w=%d h=%d ifmt=%#x\n", tw, th, tf);
		}
		glGenFramebuffers(1, &fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
		status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		{
			static uint8_t up[64 * 64 * 4];
			static const uint8_t pat[4] = { 0x11, 0x22, 0x33, 0x44 };
			for (size_t i = 0; i < sizeof(up); i++)
				up[i] = pat[i & 3];
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, up);
			glFinish();
			GLenum uerr = glGetError();
			uint8_t s0[4] = { 0 }, smid[4] = { 0 };
			IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
			const uint8_t *ub = IOSurfaceGetBaseAddress(surf);
			size_t us = IOSurfaceGetBytesPerRow(surf);
			memcpy(s0, ub, 4);
			memcpy(smid, ub + 32 * us + 32 * 4, 4);
			IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
			printf("mali-gl-surface: after texsubimage err=%#x surf0=%02x%02x%02x%02x surfmid=%02x%02x%02x%02x\n", uerr,
			    s0[0], s0[1], s0[2], s0[3], smid[0], smid[1], smid[2], smid[3]);
		}
		glViewport(0, 0, 64, 64);
		glClearColor(1.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		{
			glFinish();
			uint8_t cp[4] = { 0 };
			IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
			const uint8_t *cb = IOSurfaceGetBaseAddress(surf);
			size_t cs = IOSurfaceGetBytesPerRow(surf);
			memcpy(cp, cb + 2 * cs + 2 * 4, 4);
			IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
			printf("mali-gl-surface: after clear only px=%02x%02x%02x%02x\n", cp[0], cp[1], cp[2], cp[3]);
		}
		glUseProgram(prog);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		uint8_t rb_corner[4] = { 0 }, rb_centre[4] = { 0 };
		glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rb_corner);
		glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rb_centre);
		printf("mali-gl-surface: fbo readback corner=%02x%02x%02x%02x centre=%02x%02x%02x%02x err=%#x\n", rb_corner[0],
		    rb_corner[1], rb_corner[2], rb_corner[3], rb_centre[0], rb_centre[1], rb_centre[2], rb_centre[3], glGetError());
		IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
		const uint8_t *base = IOSurfaceGetBaseAddress(surf);
		size_t stride = IOSurfaceGetBytesPerRow(surf);
		memcpy(corner2, base + 2 * stride + 2 * 4, 4);
		memcpy(centre2, base + 32 * stride + 32 * 4, 4);
		IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
		ok2 = err1 == 0 && status == GL_FRAMEBUFFER_COMPLETE && corner2[0] == 0 && corner2[1] == 0 && corner2[2] == 0xff &&
		    corner2[3] == 0xff && centre2[0] == 0 && centre2[1] == 0xff && centre2[2] == 0 && centre2[3] == 0xff;
	}
	printf("mali-gl-surface: ok=%d sid=%u eglimage_err=%#x fb_status=%#x corner=%02x%02x%02x%02x centre=%02x%02x%02x%02x\n",
	    ok2, sid, err1, status, corner2[0], corner2[1], corner2[2], corner2[3], centre2[0], centre2[1], centre2[2],
	    centre2[3]);
	OSMesaMakeCurrent(NULL, NULL, 0, 0, 0);
	OSMesaDestroyContext(ctx);
	return ok && ok2 ? 0 : 1;
}
