/*
 * csprobe: run a tiny GLES 3.1 compute dispatch through the stock libmali
 * (CSF), then scan this process's own /dev/mali0 CPU mappings for CS
 * instruction words, to see how the vendor driver encodes SYNC_* ops.
 * Read-only diagnostics; runs as an ordinary process on Android.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static sigjmp_buf jb;
static void on_fault(int sig) { (void)sig; siglongjmp(jb, 1); }

static const char *cs_src =
    "#version 310 es\n"
    "layout(local_size_x = 1) in;\n"
    "layout(std430, binding = 0) buffer B { uint v[]; };\n"
    "void main() { v[0] = 0x1337u; }\n";

static int gpu_work(void)
{
	EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(d, NULL, NULL)) { printf("eglInitialize failed\n"); return -1; }
	EGLint cfg_attr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };
	EGLConfig cfg; EGLint n = 0;
	if (!eglChooseConfig(d, cfg_attr, &cfg, 1, &n) || n < 1) { printf("eglChooseConfig failed\n"); return -1; }
	EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_attr);
	EGLint pb_attr[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
	EGLSurface s = eglCreatePbufferSurface(d, cfg, pb_attr);
	if (c == EGL_NO_CONTEXT || s == EGL_NO_SURFACE || !eglMakeCurrent(d, s, s, c)) { printf("egl ctx failed\n"); return -1; }
	printf("GL_RENDERER=%s\n", glGetString(GL_RENDERER));

	GLuint sh = glCreateShader(GL_COMPUTE_SHADER);
	glShaderSource(sh, 1, &cs_src, NULL);
	glCompileShader(sh);
	GLint okc = 0; glGetShaderiv(sh, GL_COMPILE_STATUS, &okc);
	GLuint pr = glCreateProgram();
	glAttachShader(pr, sh); glLinkProgram(pr);
	GLint okl = 0; glGetProgramiv(pr, GL_LINK_STATUS, &okl);
	printf("compile=%d link=%d\n", okc, okl);
	GLuint buf; glGenBuffers(1, &buf);
	glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
	glBufferData(GL_SHADER_STORAGE_BUFFER, 64, NULL, GL_DYNAMIC_COPY);
	glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
	for (int i = 0; i < 4; i++) {
		glUseProgram(pr);
		glDispatchCompute(1, 1, 1);
		glMemoryBarrier(GL_ALL_BARRIER_BITS);
		GLsync f = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		glFlush();
		GLenum w = glClientWaitSync(f, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
		glDeleteSync(f);
		glClearColor(0.1f * i, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
		glFinish();
		if (i == 0) printf("fence wait=%#x\n", w);
	}
	uint32_t *m = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, 4, GL_MAP_READ_BIT);
	printf("ssbo[0]=%#x\n", m ? m[0] : 0xdeadu);
	glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
	return 0; /* keep context alive so mappings stay */
}

static int is_op(unsigned op)
{
	/* opcodes of interest (Mesa genxml v13) */
	switch (op) {
	case 0x04: /* RUN_COMPUTE */
	case 0x22: /* REQ_RESOURCE */
	case 0x25: case 0x26: case 0x27: /* SYNC_ADD32/SET32/WAIT32 */
	case 0x33: case 0x34: case 0x35: /* SYNC_ADD64/SET64/WAIT64 */
		return 1;
	}
	return 0;
}

int main(void)
{
	if (gpu_work() != 0) return 1;
	signal(SIGSEGV, on_fault);
	signal(SIGBUS, on_fault);

	FILE *mf = fopen("/proc/self/maps", "r");
	char line[512];
	unsigned long regions = 0, readable = 0, hits33 = 0;
	while (fgets(line, sizeof line, mf)) {
		if (!strstr(line, "/dev/mali0")) continue;
		unsigned long a, b; char perm[8];
		if (sscanf(line, "%lx-%lx %7s", &a, &b, perm) != 3) continue;
		regions++;
		if (perm[0] != 'r') continue;
		if (b - a > (64UL << 20)) continue;
		volatile uint64_t *p = (volatile uint64_t *)a;
		size_t nw = (b - a) / 8;
		volatile unsigned long cnt_sync = 0, cnt_rc = 0, cnt_rr = 0;
		volatile size_t i = 0;
		/* page-granular fault tolerance */
		while (i < nw) {
			if (sigsetjmp(jb, 1)) { i = (i | 511) + 1; continue; }
			for (; i < nw; i++) {
				uint64_t q = p[i];
				unsigned op = (unsigned)(q >> 56);
				if (op == 0x04) cnt_rc++;
				else if (op == 0x22 && (q & 0x00ffffffffffffe0ULL) == 0) cnt_rr++;
				else if (op >= 0x25 && op <= 0x35 && is_op(op) && ((q >> 53) & 7) == 0 && q != ((uint64_t)op << 56)) cnt_sync++;
			}
		}
		readable++;
		/* global scan: every plausible SYNC_*64 word anywhere */
		i = 0;
		while (i < nw) {
			if (sigsetjmp(jb, 1)) { i = (i | 511) + 1; continue; }
			for (; i < nw; i++) {
				uint64_t q = p[i];
				unsigned op = (unsigned)(q >> 56);
				if (op != 0x33 && op != 0x34 && op != 0x35) continue;
				if (((q >> 53) & 7) != 0 || (q & 0xfff8ULL) != 0) continue;
				if (((q >> 32) & 0xff) > 0x5f || ((q >> 40) & 0xff) > 0x5f) continue;
				printf("  G@%lx op=%#x word=%016llx | ctx:", a + i * 8, op, (unsigned long long)q);
				for (size_t k = (i > 5 ? i - 5 : 0); k <= i + 1 && k < nw; k++)
					printf(" %016llx", (unsigned long long)p[k]);
				printf("\n");
			}
		}
		if (cnt_rr == 0 || cnt_sync == 0) continue;
		printf("region %lx-%lx %s req_res=%lu run_compute=%lu sync=%lu\n", a, b, perm, cnt_rr, cnt_rc, cnt_sync);
		/* dump context around each plausible SYNC word near a REQ_RESOURCE */
		volatile unsigned dumped = 0;
		i = 0;
		while (i < nw && dumped < 24) {
			if (sigsetjmp(jb, 1)) { i = (i | 511) + 1; continue; }
			for (; i < nw && dumped < 24; i++) {
				uint64_t q = p[i];
				unsigned op = (unsigned)(q >> 56);
				if (!(op == 0x33 || op == 0x34 || op == 0x25 || op == 0x26)) continue;
				if (((q >> 53) & 7) != 0) continue;
				/* require a REQ_RESOURCE within 64 words before */
				int near = 0;
				for (size_t k = (i > 64 ? i - 64 : 0); k < i; k++) {
					uint64_t r = p[k];
					if ((r >> 56) == 0x22 && (r & 0x00ffffffffffffe0ULL) == 0) { near = 1; break; }
				}
				if (!near) continue;
				if (op == 0x33) hits33++;
				printf("  @%lx op=%#x word=%016llx | ctx:", a + i * 8, op, (unsigned long long)q);
				for (size_t k = (i > 6 ? i - 6 : 0); k <= i + 2 && k < nw; k++)
					printf(" %016llx", (unsigned long long)p[k]);
				printf("\n");
				dumped++;
			}
		}
	}
	fclose(mf);
	printf("mali0 regions=%lu readable=%lu sync_add64_hits=%lu\n", regions, readable, hits33);
	return 0;
}
