/*
 * GLTest.app: OpenGL ES 3 through iOS's own EAGLContext and CAEAGLLayer, as a game uses them. iOS 27 has no OpenGL driver;
 * libhakios-opengl.dylib (components/opengl, put into this program by etc/inject.conf) hands the calls to Mesa's panfrost.
 */
#define GLES_SILENCE_DEPRECATION 1
#import <OpenGLES/EAGL.h>
#import <OpenGLES/EAGLDrawable.h>
#import <OpenGLES/ES3/gl.h>
#include "app.h"

static const char vertex_text[] =
    "#version 300 es\n"
    "layout(location=0) in vec4 at; layout(location=1) in vec4 color; out highp vec4 c;\n"
    "void main() { gl_Position = at; c = color; }\n";
static const char fragment_text[] =
    "#version 300 es\n"
    "precision highp float; in highp vec4 c; out vec4 o;\n"
    "void main() {\n"
    "  float t = c.z, w = sin(c.x * 6.0 + t) + sin(c.y * 7.0 - t * 1.25) + sin((c.x + c.y) * 5.0 + t * 0.75);\n"
    "  vec3 pattern = 0.1875 + 0.15625 * sin(vec3(0.0, 2.0, 4.0) + w);\n"
    "  o = c.w > 0.5 ? vec4(c.rgb, 1.0) : vec4(pattern, 1.0);\n"
    "}\n";

@implementation SceneView {
	EAGLContext *_context;
	GLuint _framebuffer, _renderbuffer, _program, _buffer[3];
	unsigned _turn;
}

+ (Class)layerClass { return [CAEAGLLayer class]; }

static GLuint
shader(GLenum kind, const char *text)
{
	GLuint s = glCreateShader(kind);
	GLint good = 0;

	glShaderSource(s, 1, &text, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &good);
	if (!good) {
		char log[400] = "";

		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		say("a shader does not compile: %s", log);
	}
	return s;
}

- (NSString *)prepare
{
	CAEAGLLayer *layer = (CAEAGLLayer *)self.layer;
	GLint width = 0, height = 0, good = 0;
	GLenum status;

	layer.opaque = YES;
	layer.contentsScale = UIScreen.mainScreen.nativeScale;
	_context = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3];
	if (_context == nil || ![EAGLContext setCurrentContext:_context]) {
		return @"no OpenGL ES 3 context";
	}
	glGenFramebuffers(1, &_framebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, _framebuffer);
	glGenRenderbuffers(1, &_renderbuffer);
	glBindRenderbuffer(GL_RENDERBUFFER, _renderbuffer);
	if (![_context renderbufferStorage:GL_RENDERBUFFER fromDrawable:layer]) {
		return @"the layer gives no renderbuffer";
	}
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, _renderbuffer);
	glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &width);
	glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &height);
	_pixels = CGSizeMake(width, height);
	if ((status = glCheckFramebufferStatus(GL_FRAMEBUFFER)) != GL_FRAMEBUFFER_COMPLETE) {
		return [NSString stringWithFormat:@"the framebuffer is not complete: %#x", status];
	}
	_program = glCreateProgram();
	glAttachShader(_program, shader(GL_VERTEX_SHADER, vertex_text));
	glAttachShader(_program, shader(GL_FRAGMENT_SHADER, fragment_text));
	glLinkProgram(_program);
	glGetProgramiv(_program, GL_LINK_STATUS, &good);
	if (!good) {
		return @"the shaders do not link";
	}
	glGenBuffers(3, _buffer);
	_ready = YES;
	say("%s | %s | %s", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER),
	    (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));
	return [NSString stringWithFormat:@"%s\n%s", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER)];
}

- (BOOL)drawAt:(double)seconds
{
	struct scene_vertex v[SCENE_MOST];
	unsigned n = scene_make(v, seconds, (float)_pixels.width, (float)_pixels.height);
	static BOOL said;
	GLenum error;

	[EAGLContext setCurrentContext:_context];
	glBindFramebuffer(GL_FRAMEBUFFER, _framebuffer);
	glViewport(0, 0, (GLsizei)_pixels.width, (GLsizei)_pixels.height);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(_program);
	glBindBuffer(GL_ARRAY_BUFFER, _buffer[_turn++ % 3]);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(n * sizeof(v[0])), v, GL_STREAM_DRAW);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(v[0]), (const void *)0);
	glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(v[0]), (const void *)16);
	glDrawArrays(GL_TRIANGLES, 0, (GLsizei)n);
	if (!said && (error = glGetError()) != GL_NO_ERROR) {
		said = YES;
		say("OpenGL error %#x in a frame", error);
	}
	glBindRenderbuffer(GL_RENDERBUFFER, _renderbuffer);
	return [_context presentRenderbuffer:GL_RENDERBUFFER];
}
@end
