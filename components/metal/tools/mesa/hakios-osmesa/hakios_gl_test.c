/*
 * hakios_gl_test: OpenGL ES 3 on the phone's Mali through libOSMesa (hakios_osmesa.c): a context, a 64x64
 * window cleared to blue, a triangle drawn green over its middle by a vertex and a fragment shader, then
 * glReadPixels of a corner (blue) and of the centre (green). The line "mali-gl: ok=1" is the verdict.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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
	OSMesaMakeCurrent(NULL, NULL, 0, 0, 0);
	OSMesaDestroyContext(ctx);
	return ok ? 0 : 1;
}
