#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double now_sec(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void mat4_identity(float m[16]) {
	memset(m, 0, 16u * sizeof(float));
	m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void mat4_mul(float out[16], const float a[16], const float b[16]) {
	float r[16];
	for (int c = 0; c < 4; ++c) {
		for (int row = 0; row < 4; ++row) {
			float s = 0.0f;
			for (int k = 0; k < 4; ++k)
				s += a[k * 4 + row] * b[c * 4 + k];
			r[c * 4 + row] = s;
		}
	}
	memcpy(out, r, sizeof(r));
}

static void mat4_perspective(float m[16], float fovy_rad, float aspect, float zn, float zf) {
	float f = 1.0f / tanf(fovy_rad * 0.5f);
	memset(m, 0, 16u * sizeof(float));
	m[0] = f / aspect;
	m[5] = f;
	m[10] = (zf + zn) / (zn - zf);
	m[11] = -1.0f;
	m[14] = (2.0f * zf * zn) / (zn - zf);
}

static void mat4_translate(float m[16], float x, float y, float z) {
	mat4_identity(m);
	m[12] = x;
	m[13] = y;
	m[14] = z;
}

static void mat4_rotate_xy(float m[16], float ax, float ay) {
	float cx = cosf(ax), sx = sinf(ax);
	float cy = cosf(ay), sy = sinf(ay);
	float rx[16], ry[16];
	mat4_identity(rx);
	rx[5] = cx; rx[6] = sx; rx[9] = -sx; rx[10] = cx;
	mat4_identity(ry);
	ry[0] = cy; ry[2] = -sy; ry[8] = sy; ry[10] = cy;
	mat4_mul(m, ry, rx);
}

static GLuint compile_shader(GLenum type, const char *src) {
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetShaderInfoLog(s, (GLsizei)sizeof(log), NULL, log);
		fprintf(stderr, "shader error: %s\n", log);
		glDeleteShader(s);
		return 0;
	}
	return s;
}

static GLuint link_program(const char *vs_src, const char *fs_src) {
	GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
	GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
	if (!vs || !fs)
		return 0;
	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glLinkProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);
	GLint ok = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetProgramInfoLog(prog, (GLsizei)sizeof(log), NULL, log);
		fprintf(stderr, "link error: %s\n", log);
		glDeleteProgram(prog);
		return 0;
	}
	return prog;
}

/* ---- Scene 1: Blinn-Phong Lit 3D Torus ---- */
static const char *k_phong_vs =
	"#version 300 es\n"
	"layout(location=0) in vec3 a_pos;\n"
	"layout(location=1) in vec3 a_norm;\n"
	"uniform mat4 u_mvp;\n"
	"uniform mat4 u_model;\n"
	"out vec3 v_norm;\n"
	"out vec3 v_pos;\n"
	"void main() {\n"
	"  vec4 wp = u_model * vec4(a_pos, 1.0);\n"
	"  v_pos = wp.xyz;\n"
	"  v_norm = mat3(u_model) * a_norm;\n"
	"  gl_Position = u_mvp * vec4(a_pos, 1.0);\n"
	"}\n";

static const char *k_phong_fs =
	"#version 300 es\n"
	"precision mediump float;\n"
	"in vec3 v_norm;\n"
	"in vec3 v_pos;\n"
	"uniform float u_time;\n"
	"out vec4 fragColor;\n"
	"void main() {\n"
	"  vec3 N = normalize(v_norm);\n"
	"  vec3 L = normalize(vec3(cos(u_time)*3.0, 2.5, sin(u_time)*3.0) - v_pos);\n"
	"  vec3 V = normalize(vec3(0.0, 0.0, 4.0) - v_pos);\n"
	"  vec3 H = normalize(L + V);\n"
	"  float diff = max(dot(N, L), 0.0);\n"
	"  float spec = pow(max(dot(N, H), 0.0), 48.0);\n"
	"  vec3 base = vec3(0.18, 0.68, 0.88) + 0.15 * sin(v_pos * 4.0 + u_time);\n"
	"  vec3 col = base * (0.18 + 0.82 * diff) + vec3(1.0, 0.96, 0.88) * spec * 0.65;\n"
	"  fragColor = vec4(col, 1.0);\n"
	"}\n";

static double run_scene_torus(EGLDisplay dpy, EGLSurface surf, int w, int h, int frames) {
	const int seg_u = 48, seg_v = 32;
	int vcount = (seg_u + 1) * (seg_v + 1);
	int icount = seg_u * seg_v * 6;
	float *verts = malloc((size_t)vcount * 6u * sizeof(float));
	uint16_t *idx = malloc((size_t)icount * sizeof(uint16_t));
	int vi = 0;
	for (int iu = 0; iu <= seg_u; ++iu) {
		float u = (float)iu / (float)seg_u * (float)(2.0 * M_PI);
		float cu = cosf(u), su = sinf(u);
		for (int iv = 0; iv <= seg_v; ++iv) {
			float v = (float)iv / (float)seg_v * (float)(2.0 * M_PI);
			float cv = cosf(v), sv = sinf(v);
			float R = 1.05f, r = 0.42f;
			verts[vi++] = (R + r * cv) * cu;
			verts[vi++] = r * sv;
			verts[vi++] = (R + r * cv) * su;
			verts[vi++] = cv * cu;
			verts[vi++] = sv;
			verts[vi++] = cv * su;
		}
	}
	int ii = 0;
	for (int iu = 0; iu < seg_u; ++iu) {
		for (int iv = 0; iv < seg_v; ++iv) {
			uint16_t a = (uint16_t)(iu * (seg_v + 1) + iv);
			uint16_t b = (uint16_t)((iu + 1) * (seg_v + 1) + iv);
			uint16_t c = (uint16_t)((iu + 1) * (seg_v + 1) + iv + 1);
			uint16_t d = (uint16_t)(iu * (seg_v + 1) + iv + 1);
			idx[ii++] = a; idx[ii++] = b; idx[ii++] = c;
			idx[ii++] = a; idx[ii++] = c; idx[ii++] = d;
		}
	}

	GLuint prog = link_program(k_phong_vs, k_phong_fs);
	GLuint vbo = 0, ebo = 0;
	glGenBuffers(1, &vbo);
	glGenBuffers(1, &ebo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)vcount * 6u * sizeof(float)), verts, GL_STATIC_DRAW);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)((size_t)icount * sizeof(uint16_t)), idx, GL_STATIC_DRAW);
	free(verts);
	free(idx);

	glUseProgram(prog);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * (GLsizei)sizeof(float), (void *)0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * (GLsizei)sizeof(float), (void *)(3 * sizeof(float)));
	GLint u_mvp = glGetUniformLocation(prog, "u_mvp");
	GLint u_model = glGetUniformLocation(prog, "u_model");
	GLint u_time = glGetUniformLocation(prog, "u_time");

	float proj[16], view[16], pv[16];
	mat4_perspective(proj, 0.9f, (float)w / (float)h, 0.1f, 30.0f);
	mat4_translate(view, 0.0f, 0.0f, -3.4f);
	mat4_mul(pv, proj, view);

	glEnable(GL_DEPTH_TEST);
	double t0 = now_sec();
	for (int f = 0; f < frames; ++f) {
		float t = (float)f * 0.04f;
		float model[16], mvp[16];
		mat4_rotate_xy(model, t * 0.9f, t * 1.3f);
		mat4_mul(mvp, pv, model);
		glClearColor(0.04f, 0.06f, 0.11f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glUniformMatrix4fv(u_mvp, 1, GL_FALSE, mvp);
		glUniformMatrix4fv(u_model, 1, GL_FALSE, model);
		glUniform1f(u_time, t);
		glDrawElements(GL_TRIANGLES, icount, GL_UNSIGNED_SHORT, (void *)0);
		eglSwapBuffers(dpy, surf);
	}
	glFinish();
	double dt = now_sec() - t0;
	glDeleteBuffers(1, &vbo);
	glDeleteBuffers(1, &ebo);
	glDeleteProgram(prog);
	return dt > 0.0 ? (double)frames / dt : 0.0;
}

/* ---- Scene 2: Animated 3D Harmonic Wave Terrain ---- */
static const char *k_wave_vs =
	"#version 300 es\n"
	"layout(location=0) in vec2 a_xz;\n"
	"uniform mat4 u_mvp;\n"
	"uniform float u_time;\n"
	"out float v_h;\n"
	"out vec3 v_norm;\n"
	"void main() {\n"
	"  float x = a_xz.x, z = a_xz.y;\n"
	"  float r = length(a_xz);\n"
	"  float y = 0.28 * sin(r * 3.8 - u_time * 3.0) + 0.14 * cos(x * 2.4 + z * 2.1 + u_time * 2.0);\n"
	"  float dx = 0.28 * 3.8 * cos(r * 3.8 - u_time * 3.0) * (x / max(r, 0.01)) - 0.14 * 2.4 * sin(x * 2.4 + z * 2.1 + u_time * 2.0);\n"
	"  float dz = 0.28 * 3.8 * cos(r * 3.8 - u_time * 3.0) * (z / max(r, 0.01)) - 0.14 * 2.1 * sin(x * 2.4 + z * 2.1 + u_time * 2.0);\n"
	"  v_norm = normalize(vec3(-dx, 1.0, -dz));\n"
	"  v_h = y;\n"
	"  gl_Position = u_mvp * vec4(x, y, z, 1.0);\n"
	"}\n";

static const char *k_wave_fs =
	"#version 300 es\n"
	"precision mediump float;\n"
	"in float v_h;\n"
	"in vec3 v_norm;\n"
	"out vec4 fragColor;\n"
	"void main() {\n"
	"  vec3 L = normalize(vec3(0.6, 1.0, 0.5));\n"
	"  float d = max(dot(normalize(v_norm), L), 0.15);\n"
	"  vec3 lo = vec3(0.08, 0.25, 0.58);\n"
	"  vec3 hi = vec3(0.24, 0.92, 0.62);\n"
	"  vec3 col = mix(lo, hi, clamp(v_h * 1.4 + 0.5, 0.0, 1.0)) * d;\n"
	"  fragColor = vec4(col, 1.0);\n"
	"}\n";

static double run_scene_wave(EGLDisplay dpy, EGLSurface surf, int w, int h, int frames) {
	const int N = 40;
	int vcount = (N + 1) * (N + 1);
	int icount = N * N * 6;
	float *verts = malloc((size_t)vcount * 2u * sizeof(float));
	uint16_t *idx = malloc((size_t)icount * sizeof(uint16_t));
	int vi = 0;
	for (int iz = 0; iz <= N; ++iz) {
		for (int ix = 0; ix <= N; ++ix) {
			verts[vi++] = ((float)ix / (float)N - 0.5f) * 4.0f;
			verts[vi++] = ((float)iz / (float)N - 0.5f) * 4.0f;
		}
	}
	int ii = 0;
	for (int iz = 0; iz < N; ++iz) {
		for (int ix = 0; ix < N; ++ix) {
			uint16_t a = (uint16_t)(iz * (N + 1) + ix);
			uint16_t b = (uint16_t)(a + 1u);
			uint16_t c = (uint16_t)(a + (N + 1) + 1u);
			uint16_t d = (uint16_t)(a + (N + 1));
			idx[ii++] = a; idx[ii++] = b; idx[ii++] = c;
			idx[ii++] = a; idx[ii++] = c; idx[ii++] = d;
		}
	}

	GLuint prog = link_program(k_wave_vs, k_wave_fs);
	GLuint vbo = 0, ebo = 0;
	glGenBuffers(1, &vbo);
	glGenBuffers(1, &ebo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)vcount * 2u * sizeof(float)), verts, GL_STATIC_DRAW);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)((size_t)icount * sizeof(uint16_t)), idx, GL_STATIC_DRAW);
	free(verts);
	free(idx);

	glUseProgram(prog);
	glDisableVertexAttribArray(1);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * (GLsizei)sizeof(float), (void *)0);
	GLint u_mvp = glGetUniformLocation(prog, "u_mvp");
	GLint u_time = glGetUniformLocation(prog, "u_time");

	float proj[16], view[16], pv[16];
	mat4_perspective(proj, 0.85f, (float)w / (float)h, 0.1f, 30.0f);
	mat4_translate(view, 0.0f, -0.25f, -4.6f);
	mat4_mul(pv, proj, view);

	double t0 = now_sec();
	for (int f = 0; f < frames; ++f) {
		float t = (float)f * 0.05f;
		float rot[16], mvp[16];
		mat4_rotate_xy(rot, 0.65f, t * 0.4f);
		mat4_mul(mvp, pv, rot);
		glClearColor(0.03f, 0.05f, 0.09f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glUniformMatrix4fv(u_mvp, 1, GL_FALSE, mvp);
		glUniform1f(u_time, t);
		glDrawElements(GL_TRIANGLES, icount, GL_UNSIGNED_SHORT, (void *)0);
		eglSwapBuffers(dpy, surf);
	}
	glFinish();
	double dt = now_sec() - t0;
	glDeleteBuffers(1, &vbo);
	glDeleteBuffers(1, &ebo);
	glDeleteProgram(prog);
	return dt > 0.0 ? (double)frames / dt : 0.0;
}

/* ---- Scene 3: Hardware Instanced 3D Cube Swarm (216 Cubes) ---- */
static const char *k_inst_vs =
	"#version 300 es\n"
	"layout(location=0) in vec3 a_pos;\n"
	"layout(location=1) in vec3 a_norm;\n"
	"uniform mat4 u_mvp;\n"
	"uniform float u_time;\n"
	"out vec3 v_col;\n"
	"void main() {\n"
	"  int id = gl_InstanceID;\n"
	"  int ix = id % 6;\n"
	"  int iy = (id / 6) % 6;\n"
	"  int iz = id / 36;\n"
	"  vec3 ofs = (vec3(float(ix), float(iy), float(iz)) - vec3(2.5)) * 0.55;\n"
	"  float ang = u_time * 1.5 + float(id) * 0.13;\n"
	"  float ca = cos(ang), sa = sin(ang);\n"
	"  vec3 p = a_pos * 0.16;\n"
	"  vec3 rp = vec3(p.x * ca - p.z * sa, p.y, p.x * sa + p.z * ca);\n"
	"  vec3 rn = vec3(a_norm.x * ca - a_norm.z * sa, a_norm.y, a_norm.x * sa + a_norm.z * ca);\n"
	"  float diff = max(dot(rn, normalize(vec3(0.5, 0.8, 0.7))), 0.25);\n"
	"  v_col = vec3(0.2 + 0.15 * float(ix), 0.2 + 0.15 * float(iy), 0.3 + 0.13 * float(iz)) * diff;\n"
	"  gl_Position = u_mvp * vec4(rp + ofs, 1.0);\n"
	"}\n";

static const char *k_inst_fs =
	"#version 300 es\n"
	"precision mediump float;\n"
	"in vec3 v_col;\n"
	"out vec4 fragColor;\n"
	"void main() {\n"
	"  fragColor = vec4(v_col, 1.0);\n"
	"}\n";

static double run_scene_instanced(EGLDisplay dpy, EGLSurface surf, int w, int h, int frames) {
	static const float cube_verts[] = {
		-1,-1, 1, 0,0,1, 1,-1, 1, 0,0,1, 1, 1, 1, 0,0,1, -1, 1, 1, 0,0,1,
		1,-1,-1, 0,0,-1, -1,-1,-1, 0,0,-1, -1, 1,-1, 0,0,-1, 1, 1,-1, 0,0,-1,
		-1, 1, 1, 0,1,0, 1, 1, 1, 0,1,0, 1, 1,-1, 0,1,0, -1, 1,-1, 0,1,0,
		-1,-1,-1, 0,-1,0, 1,-1,-1, 0,-1,0, 1,-1, 1, 0,-1,0, -1,-1, 1, 0,-1,0,
		1,-1, 1, 1,0,0, 1,-1,-1, 1,0,0, 1, 1,-1, 1,0,0, 1, 1, 1, 1,0,0,
		-1,-1,-1,-1,0,0, -1,-1, 1,-1,0,0, -1, 1, 1,-1,0,0, -1, 1,-1,-1,0,0,
	};
	static const uint16_t cube_idx[] = {
		0,1,2, 0,2,3, 4,5,6, 4,6,7, 8,9,10, 8,10,11,
		12,13,14, 12,14,15, 16,17,18, 16,18,19, 20,21,22, 20,22,23
	};
	GLuint prog = link_program(k_inst_vs, k_inst_fs);
	GLuint vbo = 0, ebo = 0;
	glGenBuffers(1, &vbo);
	glGenBuffers(1, &ebo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(cube_verts), cube_verts, GL_STATIC_DRAW);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)sizeof(cube_idx), cube_idx, GL_STATIC_DRAW);

	glUseProgram(prog);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * (GLsizei)sizeof(float), (void *)0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * (GLsizei)sizeof(float), (void *)(3 * sizeof(float)));
	GLint u_mvp = glGetUniformLocation(prog, "u_mvp");
	GLint u_time = glGetUniformLocation(prog, "u_time");

	float proj[16], view[16], pv[16];
	mat4_perspective(proj, 0.9f, (float)w / (float)h, 0.1f, 30.0f);
	mat4_translate(view, 0.0f, 0.0f, -5.8f);
	mat4_mul(pv, proj, view);

	double t0 = now_sec();
	for (int f = 0; f < frames; ++f) {
		float t = (float)f * 0.04f;
		float rot[16], mvp[16];
		mat4_rotate_xy(rot, t * 0.55f, t * 0.85f);
		mat4_mul(mvp, pv, rot);
		glClearColor(0.05f, 0.04f, 0.09f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glUniformMatrix4fv(u_mvp, 1, GL_FALSE, mvp);
		glUniform1f(u_time, t);
		glDrawElementsInstanced(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, (void *)0, 216);
		eglSwapBuffers(dpy, surf);
	}
	glFinish();
	double dt = now_sec() - t0;
	glDeleteBuffers(1, &vbo);
	glDeleteBuffers(1, &ebo);
	glDeleteProgram(prog);
	return dt > 0.0 ? (double)frames / dt : 0.0;
}

/* ---- Scene 4: Full-Screen Fragment ALU Plasma Tunnel ---- */
static const char *k_plasma_vs =
	"#version 300 es\n"
	"layout(location=0) in vec2 a_pos;\n"
	"out vec2 v_uv;\n"
	"void main() {\n"
	"  v_uv = a_pos;\n"
	"  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
	"}\n";

static const char *k_plasma_fs =
	"#version 300 es\n"
	"precision mediump float;\n"
	"in vec2 v_uv;\n"
	"uniform float u_time;\n"
	"out vec4 fragColor;\n"
	"void main() {\n"
	"  vec2 p = v_uv;\n"
	"  float r = length(p) + 0.05;\n"
	"  float a = atan(p.y, p.x);\n"
	"  float v = sin(6.0 / r - u_time * 4.0) + cos(a * 6.0 + u_time * 2.0);\n"
	"  v += sin(p.x * 7.0 + u_time) * cos(p.y * 7.0 - u_time * 1.3);\n"
	"  vec3 col = 0.5 + 0.5 * cos(v * 1.4 + vec3(0.0, 2.1, 4.2));\n"
	"  col *= smoothstep(0.02, 0.45, r);\n"
	"  fragColor = vec4(col, 1.0);\n"
	"}\n";

static double run_scene_plasma(EGLDisplay dpy, EGLSurface surf, int frames) {
	static const float quad[] = {-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
	GLuint prog = link_program(k_plasma_vs, k_plasma_fs);
	GLuint vbo = 0;
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(quad), quad, GL_STATIC_DRAW);

	glDisable(GL_DEPTH_TEST);
	glUseProgram(prog);
	glDisableVertexAttribArray(1);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * (GLsizei)sizeof(float), (void *)0);
	GLint u_time = glGetUniformLocation(prog, "u_time");

	double t0 = now_sec();
	for (int f = 0; f < frames; ++f) {
		glUniform1f(u_time, (float)f * 0.05f);
		glDrawArrays(GL_TRIANGLES, 0, 6);
		eglSwapBuffers(dpy, surf);
	}
	glFinish();
	double dt = now_sec() - t0;
	glDeleteBuffers(1, &vbo);
	glDeleteProgram(prog);
	return dt > 0.0 ? (double)frames / dt : 0.0;
}

int main(int argc, char **argv) {
	int frames = 120;
	int width = 640, height = 480;
	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--frames") && i + 1 < argc)
			frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--width") && i + 1 < argc)
			width = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--height") && i + 1 < argc)
			height = atoi(argv[++i]);
	}
	if (frames < 1)
		frames = 1;

	EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (dpy == EGL_NO_DISPLAY) {
		fprintf(stderr, "eglGetDisplay failed\n");
		return 1;
	}
	EGLint maj = 0, min = 0;
	if (!eglInitialize(dpy, &maj, &min)) {
		fprintf(stderr, "eglInitialize failed\n");
		return 1;
	}
	static const EGLint cfg_attrs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
		EGL_DEPTH_SIZE, 16,
		EGL_NONE
	};
	EGLConfig cfg = NULL;
	EGLint ncfg = 0;
	if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg == 0) {
		static const EGLint fb_attrs[] = {
			EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
			EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
			EGL_NONE
		};
		if (!eglChooseConfig(dpy, fb_attrs, &cfg, 1, &ncfg) || ncfg == 0) {
			fprintf(stderr, "eglChooseConfig failed: 0x%x\n", eglGetError());
			return 1;
		}
	}
	EGLSurface surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)0, NULL);
	static const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
	EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
	if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE || !eglMakeCurrent(dpy, surf, surf, ctx)) {
		fprintf(stderr, "EGL context/surface init failed: 0x%x\n", eglGetError());
		return 1;
	}
	EGLint sw = 0, sh = 0;
	eglQuerySurface(dpy, surf, EGL_WIDTH, &sw);
	eglQuerySurface(dpy, surf, EGL_HEIGHT, &sh);
	if (sw > 0)
		width = sw;
	if (sh > 0)
		height = sh;
	eglSwapInterval(dpy, 0);
	glViewport(0, 0, width, height);

	printf("============================================================\n");
	printf("  CRaft64 Android NDK OpenGL ES 3.0 3D Benchmark (%dx%d)\n", width, height);
	printf("  GL_VENDOR:   %s\n", (const char *)glGetString(GL_VENDOR));
	printf("  GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));
	printf("  GL_VERSION:  %s\n", (const char *)glGetString(GL_VERSION));
	printf("============================================================\n");
	fflush(stdout);

	double fps1 = run_scene_torus(dpy, surf, width, height, frames);
	printf("[phong-torus]     frames=%d  fps=%6.1f  frametime=%5.2f ms\n",
			frames, fps1, fps1 > 0.0 ? 1000.0 / fps1 : 0.0);
	fflush(stdout);
	double fps2 = run_scene_wave(dpy, surf, width, height, frames);
	printf("[wave-terrain]    frames=%d  fps=%6.1f  frametime=%5.2f ms\n",
			frames, fps2, fps2 > 0.0 ? 1000.0 / fps2 : 0.0);
	fflush(stdout);
	double fps3 = run_scene_instanced(dpy, surf, width, height, frames);
	printf("[instanced-cubes] frames=%d  fps=%6.1f  frametime=%5.2f ms\n",
			frames, fps3, fps3 > 0.0 ? 1000.0 / fps3 : 0.0);
	fflush(stdout);
	double fps4 = run_scene_plasma(dpy, surf, frames);
	printf("[plasma-tunnel]   frames=%d  fps=%6.1f  frametime=%5.2f ms\n",
			frames, fps4, fps4 > 0.0 ? 1000.0 / fps4 : 0.0);
	double score = (fps1 + fps2 + fps3 + fps4) * 0.25;
	printf("============================================================\n");
	printf("  GLES3 Benchmark Score: %.1f FPS\n", score);
	printf("============================================================\n");

	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surf);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	return 0;
}
