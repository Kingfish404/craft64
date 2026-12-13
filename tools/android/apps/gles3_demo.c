#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *vs_src =
	"#version 300 es\n"
	"layout(location = 0) in vec3 aPos;\n"
	"layout(location = 1) in vec3 aCol;\n"
	"uniform mat4 uMvp;\n"
	"out vec3 vCol;\n"
	"void main() {\n"
	"  gl_Position = uMvp * vec4(aPos, 1.0);\n"
	"  vCol = aCol;\n"
	"}\n";

static const char *fs_src =
	"#version 300 es\n"
	"precision mediump float;\n"
	"in vec3 vCol;\n"
	"out vec4 fragColor;\n"
	"void main() {\n"
	"  fragColor = vec4(vCol, 1.0);\n"
	"}\n";

static double now_sec(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void mat4_mul(float out[16], const float a[16], const float b[16]) {
	for (int c = 0; c < 4; ++c) {
		for (int r = 0; r < 4; ++r) {
			out[c * 4 + r] = a[0 * 4 + r] * b[c * 4 + 0] + a[1 * 4 + r] * b[c * 4 + 1] +
							a[2 * 4 + r] * b[c * 4 + 2] + a[3 * 4 + r] * b[c * 4 + 3];
		}
	}
}

static void mat4_perspective(float m[16], float fovy, float aspect, float zn, float zf) {
	memset(m, 0, 16 * sizeof(float));
	float f = 1.0f / tanf(fovy * 0.5f);
	m[0] = f / aspect;
	m[5] = f;
	m[10] = (zf + zn) / (zn - zf);
	m[11] = -1.0f;
	m[14] = (2.0f * zf * zn) / (zn - zf);
}

static void mat4_rot_xy_trans(float m[16], float ax, float ay, float tz) {
	float cx = cosf(ax), sx = sinf(ax);
	float cy = cosf(ay), sy = sinf(ay);
	float ry[16] = {cy, 0, -sy, 0, 0, 1, 0, 0, sy, 0, cy, 0, 0, 0, 0, 1};
	float rx[16] = {1, 0, 0, 0, 0, cx, sx, 0, 0, -sx, cx, 0, 0, 0, 0, 1};
	float r[16];
	mat4_mul(r, rx, ry);
	memcpy(m, r, sizeof(r));
	m[14] += tz;
}

static GLuint compile_shader(GLenum type, const char *src) {
	GLuint sh = glCreateShader(type);
	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	GLint ok = 0;
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetShaderInfoLog(sh, sizeof(log), NULL, log);
		fprintf(stderr, "shader compile failed: %s\n", log);
		return 0;
	}
	return sh;
}

/* 12 triangles (36 vertices): 6 faces of a vivid 3D RGB cube. */
static const float cube_verts[] = {
	/* Front (+Z): warm red-orange */
	-0.8f, -0.8f, 0.8f, 0.95f, 0.25f, 0.20f,
	0.8f, -0.8f, 0.8f, 0.98f, 0.55f, 0.15f,
	0.8f, 0.8f, 0.8f, 1.00f, 0.85f, 0.20f,
	-0.8f, -0.8f, 0.8f, 0.95f, 0.25f, 0.20f,
	0.8f, 0.8f, 0.8f, 1.00f, 0.85f, 0.20f,
	-0.8f, 0.8f, 0.8f, 0.95f, 0.20f, 0.55f,
	/* Back (-Z): emerald-cyan */
	-0.8f, -0.8f, -0.8f, 0.10f, 0.80f, 0.45f,
	-0.8f, 0.8f, -0.8f, 0.15f, 0.90f, 0.85f,
	0.8f, 0.8f, -0.8f, 0.20f, 0.65f, 0.95f,
	-0.8f, -0.8f, -0.8f, 0.10f, 0.80f, 0.45f,
	0.8f, 0.8f, -0.8f, 0.20f, 0.65f, 0.95f,
	0.8f, -0.8f, -0.8f, 0.15f, 0.95f, 0.30f,
	/* Left (-X): violet-blue */
	-0.8f, -0.8f, -0.8f, 0.35f, 0.25f, 0.95f,
	-0.8f, -0.8f, 0.8f, 0.60f, 0.25f, 0.95f,
	-0.8f, 0.8f, 0.8f, 0.85f, 0.35f, 0.95f,
	-0.8f, -0.8f, -0.8f, 0.35f, 0.25f, 0.95f,
	-0.8f, 0.8f, 0.8f, 0.85f, 0.35f, 0.95f,
	-0.8f, 0.8f, -0.8f, 0.25f, 0.50f, 0.95f,
	/* Right (+X): gold-lime */
	0.8f, -0.8f, -0.8f, 0.95f, 0.80f, 0.15f,
	0.8f, 0.8f, -0.8f, 0.55f, 0.95f, 0.25f,
	0.8f, 0.8f, 0.8f, 0.95f, 0.95f, 0.35f,
	0.8f, -0.8f, -0.8f, 0.95f, 0.80f, 0.15f,
	0.8f, 0.8f, 0.8f, 0.95f, 0.95f, 0.35f,
	0.8f, -0.8f, 0.8f, 0.95f, 0.50f, 0.15f,
	/* Top (+Y): sky-teal */
	-0.8f, 0.8f, -0.8f, 0.20f, 0.85f, 0.95f,
	-0.8f, 0.8f, 0.8f, 0.30f, 0.95f, 0.70f,
	0.8f, 0.8f, 0.8f, 0.70f, 0.95f, 0.85f,
	-0.8f, 0.8f, -0.8f, 0.20f, 0.85f, 0.95f,
	0.8f, 0.8f, 0.8f, 0.70f, 0.95f, 0.85f,
	0.8f, 0.8f, -0.8f, 0.30f, 0.70f, 0.95f,
	/* Bottom (-Y): magenta-coral */
	-0.8f, -0.8f, -0.8f, 0.90f, 0.20f, 0.65f,
	0.8f, -0.8f, -0.8f, 0.95f, 0.35f, 0.45f,
	0.8f, -0.8f, 0.8f, 0.95f, 0.55f, 0.65f,
	-0.8f, -0.8f, -0.8f, 0.90f, 0.20f, 0.65f,
	0.8f, -0.8f, 0.8f, 0.95f, 0.55f, 0.65f,
	-0.8f, -0.8f, 0.8f, 0.75f, 0.25f, 0.85f,
};

int main(int argc, char **argv) {
	int frames = 60;
	const char *dump_ppm = NULL;
	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
			frames = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) {
			dump_ppm = argv[++i];
		} else if (argv[i][0] >= '0' && argv[i][0] <= '9') {
			frames = atoi(argv[i]);
		}
	}
	if (frames < 1)
		frames = 1;

	double t0 = now_sec();
	__android_log_print(ANDROID_LOG_INFO, "CRaft64Android",
						"starting Android GLES3 3D showcase (%d frames)", frames);

	EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (dpy == EGL_NO_DISPLAY) {
		fprintf(stderr, "eglGetDisplay failed\n");
		return 2;
	}
	EGLint maj = 0, min = 0;
	if (!eglInitialize(dpy, &maj, &min)) {
		fprintf(stderr, "eglInitialize failed: 0x%x\n", eglGetError());
		return 3;
	}
	const char *vendor = eglQueryString(dpy, EGL_VENDOR);
	printf("EGL %d.%d vendor=%s\n", maj, min, vendor ? vendor : "?");

	EGLint cfg_attrs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
		EGL_RED_SIZE, 8,
		EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 8,
		EGL_DEPTH_SIZE, 16,
		EGL_NONE
	};
	EGLConfig cfg = NULL;
	EGLint ncfg = 0;
	if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
		/* Fallback without depth/ES3 strict bit for minimal drivers */
		EGLint fb_attrs[] = {
			EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
			EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
			EGL_NONE
		};
		if (!eglChooseConfig(dpy, fb_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
			fprintf(stderr, "eglChooseConfig failed: 0x%x\n", eglGetError());
			return 4;
		}
	}

	EGLSurface surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)0, NULL);
	if (surf == EGL_NO_SURFACE) {
		fprintf(stderr, "eglCreateWindowSurface failed: 0x%x\n", eglGetError());
		return 5;
	}

	EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
	EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
	if (ctx == EGL_NO_CONTEXT) {
		fprintf(stderr, "eglCreateContext failed: 0x%x\n", eglGetError());
		return 6;
	}
	if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
		fprintf(stderr, "eglMakeCurrent failed: 0x%x\n", eglGetError());
		return 7;
	}

	EGLint w = 0, h = 0;
	eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
	eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
	if (w <= 0)
		w = 640;
	if (h <= 0)
		h = 480;
	const char *renderer = (const char *)glGetString(GL_RENDERER);
	const char *version = (const char *)glGetString(GL_VERSION);
	printf("GL_RENDERER=%s\nGL_VERSION=%s\nsurface=%dx%d init_ms=%.1f\n",
		renderer ? renderer : "?", version ? version : "?", w, h, (now_sec() - t0) * 1000.0);

	GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
	GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
	if (!vs || !fs)
		return 8;
	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glLinkProgram(prog);
	GLint linked = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &linked);
	if (!linked) {
		fprintf(stderr, "program link failed\n");
		return 9;
	}
	GLint u_mvp = glGetUniformLocation(prog, "uMvp");

	GLuint vao = 0, vbo = 0;
	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(cube_verts), cube_verts, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)(3 * sizeof(float)));

	glViewport(0, 0, w, h);
	glEnable(GL_DEPTH_TEST);
	glEnable(GL_CULL_FACE);

	float proj[16];
	mat4_perspective(proj, 0.85f, (float)w / (float)h, 0.1f, 20.0f);

	uint8_t center[4] = {0}, corner[4] = {0};
	double t_render = now_sec();
	for (int f = 0; f < frames; ++f) {
		float model[16], mvp[16];
		mat4_rot_xy_trans(model, 0.45f + (float)f * 0.04f, 0.65f + (float)f * 0.06f, -3.2f);
		mat4_mul(mvp, proj, model);
		glClearColor(0.07f, 0.12f, 0.26f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glUseProgram(prog);
		glUniformMatrix4fv(u_mvp, 1, GL_FALSE, mvp);
		glBindVertexArray(vao);
		glDrawArrays(GL_TRIANGLES, 0, 36);
		if (f == frames - 1) {
			glFinish();
			glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center);
			glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
			if (dump_ppm) {
				uint8_t *fb = malloc((size_t)w * (size_t)h * 4u);
				if (fb) {
					glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, fb);
					FILE *fp = fopen(dump_ppm, "wb");
					if (fp) {
						fprintf(fp, "P6\n%d %d\n255\n", w, h);
						for (int y = h - 1; y >= 0; --y) {
							for (int x = 0; x < w; ++x) {
								const uint8_t *p = fb + ((size_t)y * (size_t)w + (size_t)x) * 4u;
								fwrite(p, 1, 3, fp);
							}
						}
						fclose(fp);
					}
					free(fb);
				}
			}
		}
		eglSwapBuffers(dpy, surf);
	}
	double elapsed = now_sec() - t_render;
	double fps = elapsed > 0.0 ? (double)frames / elapsed : 0.0;
	printf("RENDER frames=%d elapsed_ms=%.1f fps=%.1f center=(%u,%u,%u) corner=(%u,%u,%u)\n",
		frames, elapsed * 1000.0, fps, center[0], center[1], center[2],
		corner[0], corner[1], corner[2]);

	glDeleteBuffers(1, &vbo);
	glDeleteVertexArrays(1, &vao);
	glDeleteProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(dpy, ctx);
	eglDestroySurface(dpy, surf);
	eglTerminate(dpy);

	if (corner[2] < 40 || corner[0] > 40) {
		fprintf(stderr, "unexpected corner pixel\n");
		return 10;
	}
	if ((int)center[0] + (int)center[1] + (int)center[2] < 200) {
		fprintf(stderr, "center cube pixel too dark\n");
		return 11;
	}
	printf("ANDROID_GLES3_OK\n");
	return 0;
}
