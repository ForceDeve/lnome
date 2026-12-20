// lnome-wallpaper: ASCII on a generated scene, the way a real text terminal works.
//
// The scene is worked out once per character, not once per screen pixel: on the GPU, into an
// image with one pixel per character (e.g. 160 × 45, or 384 × 108 at 400 columns), which is read
// back. Each character is then chosen here, and only the ones that changed are sent (text_cells);
// niri redraws just those. The scene maths is niri's own shader code
// (src/render_helpers/shaders/scaled_surface.frag, "generated pictures"), compiled in at build
// time (CMakeLists.txt), so there is one copy of every scene.
//
// The GPU context only exists while such a scene is shown.
#include "wallpaper.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <math.h>
#include <string.h>

#include "scene-glsl.h" // SCENE_GLSL: the scene functions, cut from niri's shader

struct GpuCells {
	EGLDisplay dpy;
	EGLContext ctx;
	GLuint prog, vbo, map_tex, fbo, fbo_tex;
	int fbo_w, fbo_h;
	int map_w, map_h; // the map texture holds 1 + map_h rows (row 0: the shader's header row, unused)
	guint map_key;
	GLint u_tex_size, u_elem_size, u_grid, u_g[7], u_origin, u_cell, u_tex;
	// Reading back without waiting: a frame's characters are copied into `pbo` by the GPU, and
	// picked up on the next tick once `fence` says they're there (a wait would make the driver
	// spin the CPU).
	gboolean es3;
	GLuint pbo;
	GLsync fence;
	// How long the GPU works for us (EXT_disjoint_timer_query): Settings shows it.
	GLuint timer;
	gboolean timing, timer_busy;
	gint64 gpu_ns; // since gpu_cells_take_gpu_ns
	int gpu_n;     // frames timed in it
	int pend_w, pend_h;
};

static const char *VERTEX = "#version 100\n"
			    "attribute vec2 pos;\n"
			    "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n";

// What the scene code expects from niri's shader, then the scene code, then one sample per
// character (the framebuffer's pixel (x, y) = character (x, y)).
static const char *FRAG_HEAD = "#version 100\n"
			       "precision highp float;\n"
			       "uniform sampler2D tex;\n"
			       "uniform vec2 tex_size;\n"
			       "uniform vec2 elem_size;\n"
			       "uniform vec2 grid;\n"
			       "uniform vec4 g0, g1, g2, g3, g4, g5, g6;\n"
			       "uniform vec2 cell_origin;\n"
			       "uniform vec2 cell_size;\n"
			       "vec4 texel(vec2 t) { return texture2D(tex, (t + 0.5) / tex_size); }\n";
static const char *FRAG_TAIL = "void main() {\n"
			       "    vec2 c = floor(gl_FragCoord.xy);\n"
			       "    gl_FragColor = vec4(clamp(generate(cell_origin + (c + 0.5) * cell_size), 0.0, 1.0), 1.0);\n"
			       "}\n";

static GLuint compile(GLenum kind, int n, const char **src) {
	GLuint s = glCreateShader(kind);
	glShaderSource(s, n, src, NULL);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[2048];
		glGetShaderInfoLog(s, sizeof log, NULL, log);
		g_warning("text mode: the scene shader didn't compile: %s", log);
		glDeleteShader(s);
		return 0;
	}
	return s;
}

void gpu_cells_free(GpuCells *g) {
	if (!g)
		return;
	if (g->ctx != EGL_NO_CONTEXT) {
		eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx);
		if (g->prog)
			glDeleteProgram(g->prog);
		glDeleteBuffers(1, &g->vbo);
		glDeleteTextures(1, &g->map_tex);
		glDeleteTextures(1, &g->fbo_tex);
		glDeleteFramebuffers(1, &g->fbo);
		if (g->fence)
			glDeleteSync(g->fence);
		if (g->pbo)
			glDeleteBuffers(1, &g->pbo);
		if (g->timer)
			glDeleteQueries(1, &g->timer);
		eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		eglDestroyContext(g->dpy, g->ctx);
	}
	// The display is the Wayland connection's: eglTerminate would end it for anyone else too.
	g_free(g);
}

// A GL context of our own, without a window (g->dpy, g->ctx, g->es3).
static gboolean make_context(GpuCells *g, struct wl_display *wl) {
	g->ctx = EGL_NO_CONTEXT;
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform =
		(PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	g->dpy = get_platform ? get_platform(EGL_PLATFORM_WAYLAND_KHR, wl, NULL) : eglGetDisplay((EGLNativeDisplayType)wl);
	if (g->dpy == EGL_NO_DISPLAY || !eglInitialize(g->dpy, NULL, NULL)) {
		g_warning("text mode: no EGL display");
		return FALSE;
	}
	const char *ext = eglQueryString(g->dpy, EGL_EXTENSIONS);
	if (!ext || !strstr(ext, "EGL_KHR_surfaceless_context")) {
		g_warning("text mode: EGL can't draw without a window here");
		return FALSE;
	}
	eglBindAPI(EGL_OPENGL_ES_API);
	for (int version = 3; version >= 2 && g->ctx == EGL_NO_CONTEXT; version--) {
		EGLint cfg_attr[] = {EGL_RENDERABLE_TYPE, version == 3 ? EGL_OPENGL_ES3_BIT_KHR : EGL_OPENGL_ES2_BIT, EGL_NONE};
		EGLConfig cfg = NULL;
		EGLint ncfg = 0;
		eglChooseConfig(g->dpy, cfg_attr, &cfg, 1, &ncfg);
		EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, version, EGL_NONE};
		g->ctx = eglCreateContext(g->dpy, ncfg ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attr);
		g->es3 = version == 3 && g->ctx != EGL_NO_CONTEXT;
	}
	if (g->ctx == EGL_NO_CONTEXT || !eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx)) {
		g_warning("text mode: no GL context");
		return FALSE;
	}
	return TRUE;
}

GpuCells *gpu_cells_new(struct wl_display *wl) {
	GpuCells *g = g_new0(GpuCells, 1);
	if (!make_context(g, wl)) {
		gpu_cells_free(g);
		return NULL;
	}

	const char *fs[] = {FRAG_HEAD, SCENE_GLSL, FRAG_TAIL};
	GLuint v = compile(GL_VERTEX_SHADER, 1, &VERTEX), f = compile(GL_FRAGMENT_SHADER, 3, fs);
	if (!v || !f) {
		gpu_cells_free(g);
		return NULL;
	}
	g->prog = glCreateProgram();
	glAttachShader(g->prog, v);
	glAttachShader(g->prog, f);
	glBindAttribLocation(g->prog, 0, "pos");
	glLinkProgram(g->prog);
	glDeleteShader(v);
	glDeleteShader(f);
	GLint ok = 0;
	glGetProgramiv(g->prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		g_warning("text mode: the scene shader didn't link");
		gpu_cells_free(g);
		return NULL;
	}
	g->u_tex = glGetUniformLocation(g->prog, "tex");
	g->u_tex_size = glGetUniformLocation(g->prog, "tex_size");
	g->u_elem_size = glGetUniformLocation(g->prog, "elem_size");
	g->u_grid = glGetUniformLocation(g->prog, "grid");
	g->u_origin = glGetUniformLocation(g->prog, "cell_origin");
	g->u_cell = glGetUniformLocation(g->prog, "cell_size");
	for (int i = 0; i < 7; i++) {
		char name[3] = {'g', (char)('0' + i), 0};
		g->u_g[i] = glGetUniformLocation(g->prog, name);
	}

	// One triangle over the whole framebuffer.
	static const float tri[] = {-1, -1, 3, -1, -1, 3};
	glGenBuffers(1, &g->vbo);
	glBindBuffer(GL_ARRAY_BUFFER, g->vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STATIC_DRAW);
	glGenTextures(1, &g->map_tex);
	glGenTextures(1, &g->fbo_tex);
	glGenFramebuffers(1, &g->fbo);
	if (g->es3)
		glGenBuffers(1, &g->pbo);
	const char *gl_ext = (const char *)glGetString(GL_EXTENSIONS);
	g->timing = g->es3 && gl_ext && strstr(gl_ext, "GL_EXT_disjoint_timer_query");
	if (g->timing)
		glGenQueries(1, &g->timer);
	g->map_key = (guint)-1;
	return g;
}

static void tex_params(void) {
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

void gpu_cells_set_map(GpuCells *g, const uint32_t *map, int w, int h, guint key) {
	if (key == g->map_key)
		return;
	eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx);
	g->map_key = key;
	g->map_w = map ? w : 1, g->map_h = map ? h : 0;
	// As niri's buffer: row 0 is the header (unused here), the map below. 0xAARRGGBB → RGBA bytes.
	size_t n = (size_t)g->map_w * (1 + g->map_h);
	uint8_t *rgba = g_malloc0(n * 4);
	for (int y = 0; map && y < h; y++)
		for (int x = 0; x < w; x++) {
			uint32_t v = map[(size_t)y * w + x];
			uint8_t *p = rgba + ((size_t)(y + 1) * w + x) * 4;
			p[0] = v >> 16 & 255, p[1] = v >> 8 & 255, p[2] = v & 255, p[3] = v >> 24;
		}
	glBindTexture(GL_TEXTURE_2D, g->map_tex);
	tex_params();
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g->map_w, 1 + g->map_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	g_free(rgba);
}

// The characters of the frame asked for last time, if the GPU is done with them: copied into
// `rgba`, TRUE. (ES2 only: waits for them instead.)
static gboolean fetch(GpuCells *g, int cols, int rows, uint8_t *rgba) {
	if (!g->fence)
		return FALSE;
	GLenum st = glClientWaitSync(g->fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
	if (st != GL_ALREADY_SIGNALED && st != GL_CONDITION_SATISFIED)
		return FALSE;
	glDeleteSync(g->fence);
	g->fence = NULL;
	if (g->pend_w != cols || g->pend_h != rows)
		return FALSE; // asked for another size: drop it
	glBindBuffer(GL_PIXEL_PACK_BUFFER, g->pbo);
	const void *p = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)cols * rows * 4, GL_MAP_READ_BIT);
	gboolean ok = p != NULL;
	if (ok)
		memcpy(rgba, p, (size_t)cols * rows * 4);
	glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	return ok;
}

gboolean gpu_cells_render(GpuCells *g, const float u[7][4], float pw, float ph, int cols, int rows, float ox, float oy,
	float cw, float ch, uint8_t *rgba) {
	eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx);
	gboolean got = FALSE;
	if (g->timer_busy) {
		GLuint ready = 0;
		glGetQueryObjectuiv(g->timer, GL_QUERY_RESULT_AVAILABLE, &ready);
		if (ready) {
			GLuint ns = 0;
			GLint disjoint = 0;
			glGetQueryObjectuiv(g->timer, GL_QUERY_RESULT, &ns);
			glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
			if (!disjoint) // the GPU changed clocks meanwhile: the number means nothing
				g->gpu_ns += ns, g->gpu_n++;
			g->timer_busy = FALSE;
		}
	}
	if (g->es3) {
		if (g->fence) {
			got = fetch(g, cols, rows, rgba);
			if (g->fence)
				return FALSE; // still working on the last one: don't pile up more
		}
	}
	if (g->fbo_w != cols || g->fbo_h != rows) {
		glBindTexture(GL_TEXTURE_2D, g->fbo_tex);
		tex_params();
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cols, rows, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->fbo_tex, 0);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			return FALSE;
		g->fbo_w = cols, g->fbo_h = rows;
		if (g->es3) {
			glBindBuffer(GL_PIXEL_PACK_BUFFER, g->pbo);
			glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)cols * rows * 4, NULL, GL_STREAM_READ);
			glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		}
	}
	gboolean timed = g->timing && !g->timer_busy;
	if (timed)
		glBeginQuery(GL_TIME_ELAPSED_EXT, g->timer);
	glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
	glViewport(0, 0, cols, rows);
	glUseProgram(g->prog);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, g->map_tex);
	glUniform1i(g->u_tex, 0);
	glUniform2f(g->u_tex_size, (float)g->map_w, (float)(1 + g->map_h));
	glUniform2f(g->u_elem_size, pw, ph);
	glUniform2f(g->u_grid, (float)(g->map_h ? g->map_w : 0), (float)g->map_h);
	glUniform2f(g->u_origin, ox, oy);
	glUniform2f(g->u_cell, cw, ch);
	for (int i = 0; i < 7; i++)
		glUniform4f(g->u_g[i], u[i][0], u[i][1], u[i][2], u[i][3]);
	glBindBuffer(GL_ARRAY_BUFFER, g->vbo);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	// Row y of the read-back = gl_FragCoord.y = character row y.
	if (!g->es3) {
		glReadPixels(0, 0, cols, rows, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		return glGetError() == GL_NO_ERROR;
	}
	glBindBuffer(GL_PIXEL_PACK_BUFFER, g->pbo);
	glReadPixels(0, 0, cols, rows, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	if (timed) {
		glEndQuery(GL_TIME_ELAPSED_EXT);
		g->timer_busy = TRUE;
	}
	g->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	g->pend_w = cols, g->pend_h = rows;
	glFlush();
	return got;
}

// ---- scenes from packages -------------------------------------------------------------------

// What niri puts before a packaged scene (src/render_helpers/scene_pack.rs: PRELUDE): keep in step.
static const char *SCENE_PRELUDE = "\n#define scene_time (g0.y * g1.z)\n"
				   "#define param1 g1.x\n#define param2 g1.y\n#define param3 g1.w\n"
				   "#define param4 g2.x\n#define param5 g2.z\n#define param6 g2.w\n"
				   "vec3 scene_color() {\n"
				   "    return vec3(floor(g2.y / 65536.0), mod(floor(g2.y / 256.0), 256.0), mod(g2.y, 256.0)) / 255.0;\n"
				   "}\n";
static const char *SCENE_TAIL = "\nvoid main() {\n"
				"    vec2 c = floor(gl_FragCoord.xy);\n"
				"    gl_FragColor = vec4(clamp(scene(c * elem_size / vec2(480.0, 270.0)), 0.0, 1.0), 1.0);\n"
				"}\n";

// Draws a scene from a package off screen before niri is asked to: FALSE if it doesn't compile,
// or a 1080p frame of it would take the GPU longer than `budget_ms` (it would hold up the whole
// desktop). `ms` gets the estimate.
gboolean scene_test(struct wl_display *wl, const char *glsl, double budget_ms, double *ms) {
	*ms = -1;
	GpuCells *g = g_new0(GpuCells, 1);
	gboolean ok = make_context(g, wl);
	GLuint v = 0, f = 0;
	if (ok) {
		const char *fs[] = {FRAG_HEAD, SCENE_GLSL, SCENE_PRELUDE, glsl, SCENE_TAIL};
		v = compile(GL_VERTEX_SHADER, 1, &VERTEX), f = compile(GL_FRAGMENT_SHADER, 5, fs);
		ok = v && f;
	}
	if (ok) {
		g->prog = glCreateProgram();
		glAttachShader(g->prog, v);
		glAttachShader(g->prog, f);
		glBindAttribLocation(g->prog, 0, "pos");
		glLinkProgram(g->prog);
		GLint linked = 0;
		glGetProgramiv(g->prog, GL_LINK_STATUS, &linked);
		ok = linked;
	}
	if (v)
		glDeleteShader(v);
	if (f)
		glDeleteShader(f);
	if (ok) {
		static const float tri[] = {-1, -1, 3, -1, -1, 3};
		const int w = 480, h = 270;
		glGenBuffers(1, &g->vbo);
		glBindBuffer(GL_ARRAY_BUFFER, g->vbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STATIC_DRAW);
		glGenTextures(1, &g->fbo_tex);
		glBindTexture(GL_TEXTURE_2D, g->fbo_tex);
		tex_params();
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glGenFramebuffers(1, &g->fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->fbo_tex, 0);
		glViewport(0, 0, w, h);
		glUseProgram(g->prog);
		glUniform2f(glGetUniformLocation(g->prog, "elem_size"), 1920, 1080);
		// Typical numbers: time 100 s, speed 1, parameters 1.
		float u[7][4] = {{100, 100, 0, 0}, {1, 1, 1, 1}, {1, 0xffffff, 1, 1}};
		for (int i = 0; i < 7; i++) {
			char name[3] = {'g', (char)('0' + i), 0};
			glUniform4f(glGetUniformLocation(g->prog, name), u[i][0], u[i][1], u[i][2], u[i][3]);
		}
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
		glDrawArrays(GL_TRIANGLES, 0, 3); // the first one includes the driver's own setup
		glFinish();
		gint64 t0 = g_get_monotonic_time();
		for (int i = 0; i < 4; i++)
			glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		// 1080p has 16 times the pixels.
		*ms = (g_get_monotonic_time() - t0) / 1000.0 / 4 * 16;
		ok = glGetError() == GL_NO_ERROR && *ms <= budget_ms;
	}
	gpu_cells_free(g);
	return ok;
}

double gpu_cells_take_gpu_ms(GpuCells *g) {
	if (!g || !g->timing || !g->gpu_n)
		return -1;
	double ms = g->gpu_ns / 1e6 / g->gpu_n;
	g->gpu_ns = 0, g->gpu_n = 0;
	return ms;
}

// ---- choosing the characters ---------------------------------------------------------------

// A cell's brightness must go `steady` (TextGrid; ascii-steadiness, in steps of the ramp) past the
// edge between two characters before it changes character: stops cells on an edge from
// flickering, and saves redraws. Going dark is never held back: what fades out goes black.

void text_grid_init(TextGrid *g, int cols, int rows) {
	size_t n = (size_t)cols * rows;
	g->cols = cols, g->rows = rows;
	g->keys = g_new0(uint32_t, n);
	g->level = g_new(float, n);
	g->rgba = g_new0(uint8_t, n * 4);
	g->seen = g_new0(uint32_t, n);
	for (size_t i = 0; i < n; i++)
		g->level[i] = -1.0f;
}

void text_grid_free(TextGrid *g) {
	g_free(g->keys);
	g_free(g->level);
	g_free(g->rgba);
	g_free(g->seen);
	g->keys = NULL, g->level = NULL, g->rgba = NULL, g->seen = NULL;
	g->cols = g->rows = 0;
}

// Brightness (luma × 1024, 0..1020) → steps up the ramp, for a ramp of `n` characters. Generated
// scenes are mostly dark: the curve lifts the dim parts (as in niri's shader).
static const float *level_table(int n) {
	static float t[1024];
	static int for_n;
	if (for_n != n) {
		for (int i = 0; i < 1024; i++)
			t[i] = powf(i / 1020.0f, 0.55f) * n;
		for_n = n;
	}
	return t;
}

int text_grid_update(TextGrid *g) {
	int n = g->glyphs, changed = 0;
	const float *lv = level_table(n);
	const uint32_t *px = (const uint32_t *)g->rgba;
	for (int i = 0; i < g->cols * g->rows; i++) {
		// The same colour as last time: the same character (most of a scene, most of the time).
		if (px[i] == g->seen[i] && g->level[i] >= 0.0f)
			continue;
		g->seen[i] = px[i];
		const uint8_t *p = g->rgba + (size_t)i * 4;
		int r = p[0], gr = p[1], b = p[2];
		if (g->snap) {
			uint32_t c = palette_snap(g->snap, r, gr, b);
			r = c >> 16 & 255, gr = c >> 8 & 255, b = c & 255;
		}
		float v = lv[(r * 54 + gr * 183 + b * 19) >> 6];
		int gi = v < n - 1 ? (int)v : n - 1;
		int r5 = r >> 3, g5 = gr >> 3, b5 = b >> 3;
		uint32_t old = g->keys[i];
		gboolean dark = gi == 0 || (r5 | g5 | b5) == 0;
		if (g->level[i] >= 0.0f && !dark && g->steady > 0.0f) {
			int ogi = (int)(old >> 15);
			if (ogi != gi && fabsf(v - (ogi + 0.5f)) < 0.5f + g->steady)
				gi = ogi;
			int or = old >> 10 & 31, og = old >> 5 & 31, ob = old & 31;
			if (abs(r5 - or) <= 1 && abs(g5 - og) <= 1 && abs(b5 - ob) <= 1)
				r5 = or, g5 = og, b5 = ob; // the same colour, give or take a step
		}
		uint32_t key = (uint32_t)gi << 15 | (g->mono ? 0 : (uint32_t)(r5 << 10 | g5 << 5 | b5));
		changed += key != old || g->level[i] < 0.0f;
		g->keys[i] = key;
		g->level[i] = v;
	}
	return changed;
}
