// lnome-wallpaper: see wallpaper.h.
//
//   lnome-wallpaper            run (one per Wayland display; a second start exits quietly)
//   LNOME_WALLPAPER_DEBUG=1    print what it costs, once a second
//   SIGUSR1                    write what it costs to $XDG_RUNTIME_DIR/lnome-wallpaper.stats, once
//                              a second for the next 5 seconds (Settings' "What it costs")
//   SIGUSR2                    hold still for 12 seconds: no new frames (Settings measures the
//                              difference)
#define _GNU_SOURCE
#include "video.h"
#include "wallpaper.h"
#include "../lnome-common/extras.h"

#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <malloc.h>
#include <math.h>
#include <gst/video/video.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>
#include <utime.h>
#include <wayland-client.h>

#include "viewporter-client-protocol.h"
#include "lnome-wallpaper-v1-client-protocol.h"
#include <zlib.h>
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

// ---- config ---------------------------------------------------------------------------------

static char *ini_path(void) {
	return g_build_filename(g_get_user_config_dir(), "lnome", "settings.ini", NULL);
}

static char *kf_str(GKeyFile *kf, const char *key, const char *def) {
	char *v = g_key_file_get_string(kf, "wallpaper", key, NULL);
	if (!v || !*v) {
		g_free(v);
		return def ? g_strdup(def) : NULL;
	}
	return v;
}

static int kf_int(GKeyFile *kf, const char *key, int def, int min, int max) {
	GError *e = NULL;
	int v = g_key_file_get_integer(kf, "wallpaper", key, &e);
	if (e) {
		g_error_free(e);
		return def;
	}
	return CLAMP(v, min, max);
}

static gboolean kf_bool(GKeyFile *kf, const char *key, gboolean def) {
	GError *e = NULL;
	gboolean v = g_key_file_get_boolean(kf, "wallpaper", key, &e);
	if (e) {
		g_error_free(e);
		return def;
	}
	return v;
}

// Generated wallpapers, numbered as the shader numbers them (index + 1), with their colour
// choices (the settings key <id>-color).
static const struct {
	const char *id;
	const char *colors[4];
} PROGRAMS[] = {
	{"blackhole", {"gold", "white", "blue", "ember"}},
	{"aurora", {"green", "teal", "pink", "fire"}},
	{"nebula", {"violet", "teal", "crimson", "gold"}},
	{"starfield", {NULL}},
	{"plasma", {"sunset", "ocean", "neon", "candy"}},
	{"meadow", {NULL}}, // any colour: meadow_grass
	{"hands", {NULL}},
};
#define MEADOW 6
#define HANDS 7
#define SCENE_PACKAGED 100 // a scene from a package (lnome-common/extras.h), drawn by niri

static const struct {
	const char *id;
	uint32_t color;
} GRASSES[] = {
	{"green", 0x5f9a32}, {"spring", 0x9cc93c}, {"deep", 0x2f7a45}, {"wheat", 0xd0a94a},
	{"autumn", 0xb8622e}, {"lavender", 0x8f7ad0}, {"pink", 0xd9789a}, {"silver", 0x9fb0a8},
};

// "#rrggbb", maybe with an alpha.
static uint32_t kf_color(GKeyFile *kf, const char *key, uint32_t def) {
	g_autofree char *v = kf_str(kf, key, "");
	g_autofree char *rgb = v[0] == '#' ? g_strndup(v + 1, 6) : g_strdup("");
	char *end;
	uint32_t c = (uint32_t)strtoul(rgb, &end, 16);
	return *rgb && end == rgb + 6 ? c : def;
}

// The grass's colour: one of the above, or "own" with the colour in meadow-own.
static uint32_t meadow_grass(GKeyFile *kf) {
	g_autofree char *id = kf_str(kf, "meadow-grass", "green");
	for (int i = 0; i < (int)G_N_ELEMENTS(GRASSES); i++)
		if (!strcmp(id, GRASSES[i].id))
			return GRASSES[i].color;
	return kf_color(kf, "meadow-own", GRASSES[0].color);
}

static guint lw_version(void);
static struct wl_display *wl_dpy(void);

// A scene from a package: niri draws it (version 5) once it has drawn well here. What was tried is
// remembered for as long as we run, by file: a changed scene.glsl is tried again.
static void packaged_scene(Config *c, GKeyFile *kf) {
	static GHashTable *tried; // "path:size:mtime" -> GINT_TO_POINTER(1 good, 2 not)
	if (lw_version() < 5)
		return;
	LnomeExtra *e = lnome_extra_find("scenes", c->generated);
	g_autofree char *glsl = e ? lnome_extra_text(e, "scene.glsl", 64 * 1024) : NULL;
	g_autofree char *path = e ? g_build_filename(e->dir, "scene.glsl", NULL) : NULL;
	GStatBuf st;
	if (!glsl || g_stat(path, &st)) {
		if (e)
			g_warning("wallpaper scene %s: no scene.glsl", e->id);
		lnome_extra_free(e);
		return;
	}
	g_autofree char *key = g_strdup_printf("%s:%lld:%lld", path, (long long)st.st_size, (long long)st.st_mtime);
	if (!tried)
		tried = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	int seen = GPOINTER_TO_INT(g_hash_table_lookup(tried, key));
	if (!seen) {
		double ms = -1;
		gboolean ok = !strchr(glsl, '#') && wl_dpy() && scene_test(wl_dpy(), glsl, 8.0, &ms);
		if (!ok)
			g_warning("wallpaper scene %s: doesn't compile or is too slow (%.1f ms a 1080p frame); not shown", e->id, ms);
		g_hash_table_insert(tried, g_strdup(key), GINT_TO_POINTER(ok ? 1 : 2));
		seen = ok ? 1 : 2;
	}
	if (seen == 1) {
		c->gen_program = SCENE_PACKAGED;
		c->scene = g_strdup(e->id);
		g_autoptr(GPtrArray) opts = lnome_scene_options(e);
		int n = 0;
		for (guint i = 0; i < opts->len; i++) {
			const LnomeSceneOption *o = g_ptr_array_index(opts, i);
			if (o->color) {
				char hex[8];
				uint32_t def = 0xffffff;
				g_autofree char *d = g_key_file_get_string(e->kf, o->group, "default", NULL);
				if (d && d[0] == '#' && strlen(d) == 7) {
					g_strlcpy(hex, d + 1, sizeof hex);
					def = (uint32_t)strtoul(hex, NULL, 16);
				}
				c->scene_color = kf_color(kf, o->key, def);
			} else if (n < 6) {
				g_autofree char *v = kf_str(kf, o->key, NULL);
				double x = v ? g_ascii_strtod(v, NULL) : o->def;
				c->scene_params[n++] = (uint32_t)lround(CLAMP(x, o->min, o->max) * 1000);
			}
		}
		for (; n < 6; n++)
			c->scene_params[n] = 1000;
	}
	lnome_extra_free(e);
}

// Defaults match lnome-settings' table.
void config_load(Config *c) {
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_autofree char *path = ini_path();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
	c->file = kf_str(kf, "file", NULL);
	if (c->file && g_str_has_prefix(c->file, "file://")) {
		char *p = g_filename_from_uri(c->file, NULL, NULL);
		g_free(c->file);
		c->file = p;
	}
	c->generated = kf_str(kf, "generated", NULL);
	c->gen_program = 0;
	for (int i = 0; i < (int)G_N_ELEMENTS(PROGRAMS); i++)
		if (c->generated && !strcmp(c->generated, PROGRAMS[i].id)) {
			c->gen_program = i + 1;
			g_autofree char *key = g_strdup_printf("%s-color", PROGRAMS[i].id);
			g_autofree char *v = kf_str(kf, key, NULL);
			c->gen_variant = 0;
			for (int k = 0; k < 4 && PROGRAMS[i].colors[k]; k++)
				if (v && !strcmp(v, PROGRAMS[i].colors[k]))
					c->gen_variant = k;
		}
	if (!c->gen_program && c->generated)
		packaged_scene(c, kf);
	if (!c->gen_program)
		g_clear_pointer(&c->generated, g_free);
	c->gen_speed = kf_int(kf, "gen-speed", 100, 10, 400);
	c->gen_stars = kf_int(kf, "gen-stars", 100, 0, 300);
	c->gen_scale = kf_int(kf, "gen-scale", 100, 25, 400);
	c->gen_drift = kf_bool(kf, "gen-drift", TRUE);
	g_autofree char *hour = kf_str(kf, "meadow-hour", "10");
	c->meadow_hour = CLAMP(g_ascii_strtod(hour, NULL), 0, 24);
	c->meadow_clock = kf_bool(kf, "meadow-clock", FALSE);
	c->meadow_wind = kf_int(kf, "meadow-wind", 100, 0, 250);
	c->meadow_clouds = kf_int(kf, "meadow-clouds", 100, 0, 175);
	c->meadow_grass = meadow_grass(kf);
	c->hands_angle = kf_int(kf, "hands-angle", 0, 0, 360);
	c->hands_random = kf_bool(kf, "hands-random", FALSE);
	g_autofree char *behind = kf_str(kf, "hands-background", "color");
	c->hands_picture = !strcmp(behind, "picture");
	c->hands_color = kf_color(kf, "hands-color", 0xc5c1b7);
	c->bh_size = kf_int(kf, "bh-size", 100, 30, 300);
	c->bh_x = kf_int(kf, "bh-x", 50, 0, 100);
	c->bh_y = kf_int(kf, "bh-y", 50, 0, 100);
	c->bh_tilt = kf_int(kf, "bh-tilt", 5, 1, 60);
	g_autofree char *fit = kf_str(kf, "fit", "fill"), *style = kf_str(kf, "style", "normal");
	c->fit = !strcmp(fit, "fit") ? FIT_FIT : !strcmp(fit, "stretch") ? FIT_STRETCH : FIT_FILL;
	c->style = !strcmp(style, "dither") ? STYLE_DITHER : !strcmp(style, "ascii") ? STYLE_ASCII : STYLE_NORMAL;
	c->resolution = kf_int(kf, "resolution", 100, 5, 100);
	c->sharp = kf_bool(kf, "sharp", FALSE);
	c->fps = kf_int(kf, "fps", 30, 0, 240);
	c->palette_source = kf_str(kf, "palette-source", "auto");
	c->colors = kf_int(kf, "colors", 16, 2, 256);
	c->palette = kf_str(kf, "palette", "pico8");
	c->custom_palette = kf_str(kf, "custom-palette", NULL);
	c->dither = kf_str(kf, "dither", "bayer8");
	c->columns = kf_int(kf, "columns", 160, 20, 400);
	c->ascii_fps = kf_int(kf, "ascii-fps", 12, 1, 60);
	c->ascii_steady = kf_int(kf, "ascii-steadiness", 20, 0, 50);
	c->pixel_size = kf_int(kf, "pixel-size", 3, 1, 32);
	c->charset = kf_str(kf, "charset", "classic");
	c->ascii_color = kf_str(kf, "ascii-color", "true");
	c->ascii_bg = kf_bool(kf, "ascii-bg", FALSE);
	c->pause_on_battery = kf_bool(kf, "pause-on-battery", FALSE);
	c->slow_in_saver = kf_bool(kf, "slow-in-saver", TRUE);
	c->stop_below = kf_int(kf, "stop-below", 25, 0, 100);
	c->hw_decode = kf_bool(kf, "hardware-decode", FALSE);
}

void config_clear(Config *c) {
	g_free(c->file);
	g_free(c->generated);
	g_clear_pointer(&c->scene, g_free);
	g_free(c->palette);
	g_free(c->palette_source);
	g_free(c->custom_palette);
	g_free(c->dither);
	g_free(c->charset);
	g_free(c->ascii_color);
	memset(c, 0, sizeof *c);
}

gboolean config_equal(const Config *a, const Config *b) {
	return !g_strcmp0(a->file, b->file) && !g_strcmp0(a->generated, b->generated) && a->gen_variant == b->gen_variant &&
	       a->gen_speed == b->gen_speed && a->gen_stars == b->gen_stars && a->gen_scale == b->gen_scale &&
	       a->gen_drift == b->gen_drift && a->meadow_hour == b->meadow_hour && a->meadow_clock == b->meadow_clock &&
	       a->meadow_wind == b->meadow_wind && a->meadow_clouds == b->meadow_clouds && a->meadow_grass == b->meadow_grass &&
	       a->hands_angle == b->hands_angle && a->hands_random == b->hands_random && a->hands_picture == b->hands_picture &&
	       a->hands_color == b->hands_color && a->bh_size == b->bh_size && a->bh_x == b->bh_x && a->bh_y == b->bh_y &&
	       a->bh_tilt == b->bh_tilt && a->fit == b->fit && a->style == b->style && a->resolution == b->resolution &&
	       a->sharp == b->sharp && a->fps == b->fps && !g_strcmp0(a->palette, b->palette) && !g_strcmp0(a->palette_source, b->palette_source) &&
	       a->colors == b->colors && !g_strcmp0(a->custom_palette, b->custom_palette) &&
	       !g_strcmp0(a->dither, b->dither) && a->columns == b->columns && a->ascii_fps == b->ascii_fps && a->ascii_steady == b->ascii_steady && a->pixel_size == b->pixel_size && !g_strcmp0(a->charset, b->charset) &&
	       !g_strcmp0(a->ascii_color, b->ascii_color) && a->ascii_bg == b->ascii_bg &&
	       a->pause_on_battery == b->pause_on_battery && a->slow_in_saver == b->slow_in_saver && a->stop_below == b->stop_below && a->hw_decode == b->hw_decode;
}

// ---- state ----------------------------------------------------------------------------------

typedef struct {
	struct wl_buffer *wl;
	uint8_t *data;
	size_t size;
	int w, h, stride;
	gboolean busy;
	uint32_t *cells; // ASCII: what this buffer holds
	int ncells;
	uint64_t layout; // GPU text cells: the header + font this buffer holds (0 = none)
	uint32_t format; // WL_SHM_FORMAT_*
} Buffer;

typedef struct {
	uint32_t name;
	struct wl_output *wl;
	int mode_w, mode_h, transform, scale;
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	struct wp_viewport *viewport;
	int log_w, log_h;
	gboolean configured;
	struct wl_callback *frame_cb;
	gint64 frame_req;
	Buffer bufs[2];
	uint32_t *shown; // ASCII: what's on screen
	int nshown;
	gboolean dirty; // has content it hasn't shown yet
	int scaling;    // lnome_wallpaper_v1 scaling asked for this surface
	gboolean cropped; // viewport source set (sharp pixel-size blocks)
	gboolean drawn;   // has had a picture at all
	// ASCII on a generated scene (text mode): this screen's characters (scenes.c).
	TextGrid text;
	char *scene; // the packaged scene niri was told this surface shows

} Output;

static struct {
	GMainLoop *loop;
	struct wl_display *dpy;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct wp_viewporter *viewporter;
	struct lnome_wallpaper_v1 *lw; // niri draws text cells / sharp pixels on the GPU (lnome's niri)
	GList *outputs;

	Config cfg;
	char *uri;        // what we show (file:// of the original), NULL = plain colour
	MediaInfo media;  // of `uri`
	char *media_uri;  // the uri `media` belongs to
	Video *video;
	gboolean save_first; // the next decoded frame is the first one: keep it (first_save)
	Bake *bake;
	GstSample *last;  // the frame being shown (Normal / Dithered; ASCII: its source)
	uint32_t *keys;   // ASCII: the frame being shown, one key per character (keys_w × keys_h)
	int keys_w, keys_h;
	int frame_w, frame_h; // what the decoder delivers
	Ascii *ascii;
	Palette *pal;     // dither
	Hist *hist;       // dither, auto: still learning the palette from frames
	int hist_frames;
	char *pal_key;    // dither, auto: where the learnt palette is remembered
	int grid_off_x, grid_off_y; // ASCII, for the primary output
	guint tick;
	guint reload_idle, trim_timer;
	gboolean on_battery, hidden;
	gboolean slow; // Power Saver: fewer frames (fps_now)
	gboolean bh_started, bh_waiting; // the first black hole: being traced, nothing shown meanwhile
	guint bh_wait_timer;
	GSettings *gnome_bg;

	// LNOME_WALLPAPER_DEBUG, and what Settings is shown (SIGUSR1)
	gboolean debug;
	gint64 report_until, stats_at;
	guint stats_id;
	gint64 held_until; // SIGUSR2: no frames until then
	guint held_id;
	int st_frames, st_commits;
	gint64 st_render_us, st_scene_us; // st_scene_us: text mode, working out the scene
	long st_cells; // text mode: cells looked at
	long st_damage_px, st_screen_px;
	// Loop cache: the first time through an animation, keep a copy of every frame; when it wraps
	// around, stop GStreamer and play the copies (no decoding at all from then on). ASCII frames
	// are kept as their character keys, XOR'd with the frame before and zlib'd: a few kB each, so
	// minutes of video fit where Normal fits seconds.
	GPtrArray *fcache;      // LoopFrame *, in pts order; NULL = not capturing
	uint32_t *cap_prev;     // ASCII: keys of the last captured frame
	guint keys_idx;         // ASCII, playing from the cache: the frame `keys` holds
	gsize loop_bytes;
	GstClockTime loop_last; // pts of the last captured frame
	gboolean cached;        // playing from `loop`
	gint64 loop_len;        // µs
	gint64 loop_t0;         // monotonic µs when the loop (virtually) started
	gint64 loop_hidden_at;
	guint loop_idx;
	guint ascii_gen;    // new font/grid each reload (GPU text cells re-send the font)
	guint lw_version;
	GpuCells *cells; // ASCII on a generated scene: our GPU context (only while one is shown)
	// Generated (black hole): where each pixel's light ray ends, traced once in a thread.
	uint32_t *bh_map;
	int bh_w, bh_h;
	BhParams bh_params; // what bh_map was traced with: the camera, the screen, the characters
	int bh_pw, bh_ph;
	BhGrid bh_grid;
	guint bh_gen;       // bumped on every reload: a trace that finishes late is dropped
	char *hands_key, *hands_want; // what the hands' map has behind them: the one in bh_map, the one asked for
	int hands_pw, hands_ph;       // that picture's size, 0 = none
	gint64 gen_t0;      // monotonic µs at time 0
} W;

static guint lw_version(void) {
	return W.lw ? W.lw_version : 0;
}
static struct wl_display *wl_dpy(void) {
	return W.dpy;
}

// Power Saver: the fewest frames a second that still look smooth (film).
#define SAVER_FPS 24

// Frames a second now: the chosen ones (0: `fallback`), at most SAVER_FPS in Power Saver.
static int fps_now(int fallback) {
	int fps = W.cfg.fps > 0 ? W.cfg.fps : fallback;
	return W.slow && (fps <= 0 || fps > SAVER_FPS) ? SAVER_FPS : fps;
}


static void schedule_reload(void);
static gboolean trim_later(gpointer data);
static void learn_palette(GstSample *s);
static void first_save(GstSample *s);

// ---- buffers --------------------------------------------------------------------------------

static void buffer_release(void *data, struct wl_buffer *b) {
	((Buffer *)data)->busy = FALSE;
}
static const struct wl_buffer_listener buffer_listener = {buffer_release};

static void buffer_destroy(Buffer *b) {
	if (b->wl)
		wl_buffer_destroy(b->wl);
	if (b->data)
		munmap(b->data, b->size);
	g_free(b->cells);
	memset(b, 0, sizeof *b);
}

static gboolean buffer_create(Buffer *b, int w, int h, uint32_t format) {
	int stride = w * 4;
	size_t size = (size_t)stride * h;
	int fd = memfd_create("lnome-wallpaper", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, (off_t)size) < 0) {
		if (fd >= 0)
			close(fd);
		return FALSE;
	}
	void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return FALSE;
	}
	struct wl_shm_pool *pool = wl_shm_create_pool(W.shm, fd, (int32_t)size);
	b->wl = wl_shm_pool_create_buffer(pool, 0, w, h, stride, format);
	wl_shm_pool_destroy(pool);
	close(fd);
	wl_buffer_add_listener(b->wl, &buffer_listener, b);
	b->data = data, b->size = size, b->w = w, b->h = h, b->stride = stride, b->busy = FALSE, b->format = format;
	return TRUE;
}

// A buffer of w × h in `format` that the compositor isn't using.
static Buffer *get_buffer_fmt(Output *o, int w, int h, uint32_t format) {
	for (int i = 0; i < 2; i++) {
		Buffer *b = &o->bufs[i];
		if (b->busy)
			continue;
		if (b->wl && (b->w != w || b->h != h || b->format != format))
			buffer_destroy(b);
		if (!b->wl && !buffer_create(b, w, h, format))
			return NULL;
		return b;
	}
	return NULL;
}

static Buffer *get_buffer(Output *o, int w, int h) {
	return get_buffer_fmt(o, w, h, WL_SHM_FORMAT_XRGB8888);
}

static void cells_reset(uint32_t **cells, int *n, int want) {
	if (*n != want) {
		g_free(*cells);
		*cells = g_new(uint32_t, MAX(want, 1));
		*n = want;
	}
	memset(*cells, 0xff, sizeof(uint32_t) * MAX(want, 1));
}

// ---- outputs --------------------------------------------------------------------------------

static void phys_size(const Output *o, int *w, int *h) {
	int mw = o->mode_w, mh = o->mode_h;
	if (o->transform & 1) { // 90° / 270°
		int t = mw;
		mw = mh, mh = t;
	}
	if (mw <= 0 || mh <= 0)
		mw = o->log_w * MAX(o->scale, 1), mh = o->log_h * MAX(o->scale, 1);
	*w = MAX(mw, 1), *h = MAX(mh, 1);
}

static Output *primary(void) {
	Output *best = NULL;
	long best_area = -1;
	for (GList *l = W.outputs; l; l = l->next) {
		Output *o = l->data;
		if (!o->configured)
			continue;
		int w, h;
		phys_size(o, &w, &h);
		if ((long)w * h > best_area)
			best = o, best_area = (long)w * h;
	}
	return best;
}

static gboolean on_tick(gpointer data);
static gboolean gen_ready(void);
static gboolean gen_text(void);
static int gen_fps(void);
static guint gen_tick_ms(void);
static gboolean gen_clock(void);
static void draw_dirty(void);

static void frame_done(void *data, struct wl_callback *cb, uint32_t t) {
	Output *o = data;
	wl_callback_destroy(cb);
	o->frame_cb = NULL;
	if (W.hidden) { // niri asks for frames again: we're visible
		W.hidden = FALSE;
		if (W.video && !W.on_battery)
			video_set_paused(W.video, FALSE);
		if (W.cached) { // carry on where it stopped
			W.loop_t0 += g_get_monotonic_time() - W.loop_hidden_at;
			if (!W.tick)
				W.tick = g_idle_add(on_tick, NULL);
		}
		if (W.cfg.generated && gen_ready() && !W.tick && !W.on_battery)
			W.tick = g_timeout_add(gen_tick_ms(), on_tick, NULL);
	}
	if (o->dirty && W.cfg.generated && gen_clock())
		draw_dirty(); // changed while the last picture wasn't on screen yet
}
static const struct wl_callback_listener frame_listener = {frame_done};

typedef struct {
	Output *o;
	long px;
} DamageCtx;

static void add_damage(void *data, int x, int y, int w, int h) {
	DamageCtx *d = data;
	wl_surface_damage_buffer(d->o->surface, x, y, w, h);
	d->px += (long)w * h;
}

// How niri should scale this surface's next buffer, and which part of it to show.
static void set_scaling(Output *o, int scaling, double src_w, double src_h) {
	if (!W.lw)
		return;
	if (o->scaling != scaling) {
		lnome_wallpaper_v1_set_scaling(W.lw, o->surface, (uint32_t)scaling);
		o->scaling = scaling;
	}
	if (src_w > 0) {
		wp_viewport_set_source(o->viewport, 0, 0, wl_fixed_from_double(src_w), wl_fixed_from_double(src_h));
		o->cropped = TRUE;
	} else if (o->cropped) {
		wp_viewport_set_source(o->viewport, wl_fixed_from_int(-1), wl_fixed_from_int(-1), wl_fixed_from_int(-1),
			wl_fixed_from_int(-1));
		o->cropped = FALSE;
	}
}

static void commit(Output *o, Buffer *b, gboolean full_damage) {
	o->drawn = TRUE;
	wl_surface_attach(o->surface, b->wl, 0, 0);
	if (full_damage)
		wl_surface_damage_buffer(o->surface, 0, 0, INT32_MAX, INT32_MAX);
	o->frame_cb = wl_surface_frame(o->surface);
	wl_callback_add_listener(o->frame_cb, &frame_listener, o);
	o->frame_req = g_get_monotonic_time();
	wl_surface_commit(o->surface);
	b->busy = TRUE;
	W.st_commits++;
}

// Plain colour (no picture, or it failed): a 1×1 buffer the compositor stretches. Black while a
// generated wallpaper is being worked out.
static void draw_plain(Output *o) {
	Buffer *b = get_buffer(o, 1, 1);
	if (!b)
		return;
	set_scaling(o, LNOME_WALLPAPER_V1_SCALING_SMOOTH, 0, 0);
	*(uint32_t *)b->data = W.cfg.generated ? 0xff000000 : 0xff303030;
	commit(o, b, TRUE);
	o->dirty = FALSE;
}

// Pixels actually computed for a pw × ph screen: Dithered = one per pixel-size block (rounded
// up, the rest is cut), Normal = the resolution share.
static void render_size(int pw, int ph, int *w, int *h) {
	if (W.cfg.style == STYLE_DITHER) {
		int k = MAX(W.cfg.pixel_size, 1);
		*w = (pw + k - 1) / k, *h = (ph + k - 1) / k;
	} else {
		*w = MAX(1, pw * W.cfg.resolution / 100), *h = MAX(1, ph * W.cfg.resolution / 100);
	}
}

// Reused frame-sized scratch memory (the drawing happens on one thread).
static uint8_t *scratch_px(size_t size) {
	static uint8_t *mem;
	static size_t have;
	if (size > have) {
		g_free(mem);
		mem = g_malloc(size);
		have = size;
	}
	return mem;
}

// Normal / Dithered: copy `canvas` into `b`, each canvas pixel as an f×f block, touching only
// pixels that differ from what `b` already holds, and damaging only what differs from what's on
// screen (bands of at least 16 screen rows: a few dozen rectangles, not thousands). Returns the
// damaged buffer pixels. Stored values drop the unused 4th byte, so they never equal the
// "unknown" filler (0xffffffff) that cells_reset writes.
static long blit_changed(Output *o, Buffer *b, const Image *canvas, int f) {
	int n = canvas->w * canvas->h;
	if (b->ncells != n)
		cells_reset(&b->cells, &b->ncells, n);
	if (o->nshown != n)
		cells_reset(&o->shown, &o->nshown, n);
	int band = MAX(1, 16 / f);
	long px = 0;
	for (int y0 = 0; y0 < canvas->h; y0 += band) {
		int first = INT32_MAX, last = -1;
		int y1 = MIN(y0 + band, canvas->h);
		for (int y = y0; y < y1; y++) {
			const uint32_t *row = (const uint32_t *)(canvas->data + (size_t)y * canvas->stride);
			uint32_t *held = b->cells + (size_t)y * canvas->w, *shown = o->shown + (size_t)y * canvas->w;
			for (int x = 0; x < canvas->w; x++) {
				uint32_t v = row[x] & 0x00ffffff;
				gboolean differs = FALSE;
				if (held[x] != v) {
					held[x] = v;
					differs = TRUE;
					uint32_t pv = v | 0xff000000;
					int bx = x * f, by = y * f;
					int ex = MIN(bx + f, b->w), ey = MIN(by + f, b->h);
					for (int yy = by; yy < ey; yy++) {
						uint32_t *d = (uint32_t *)(b->data + (size_t)yy * b->stride);
						for (int xx = bx; xx < ex; xx++)
							d[xx] = pv;
					}
				}
				if (shown[x] != v) {
					shown[x] = v;
					differs = TRUE;
				}
				if (differs) {
					first = MIN(first, x);
					last = MAX(last, x);
				}
			}
		}
		if (last >= 0) {
			int x = first * f, w = MIN((last + 1) * f, b->w) - x;
			int y = y0 * f, h = MIN(y1 * f, b->h) - y;
			if (w > 0 && h > 0) {
				wl_surface_damage_buffer(o->surface, x, y, w, h);
				px += (long)w * h;
			}
		}
	}
	return px;
}

// Unchanged characters in a row that split its damage in two. Splitting saves screen pixels but
// costs niri more than it saves (measured: niri's CPU went from 14 % to 20 % at a gap of 12), so
// only very long gaps do.
#define DAMAGE_GAP 120

// ASCII on lnome's niri: like a text-mode video card. The buffer holds one texel per character
// cell (glyph << 15 | rgb555), a header and the font; niri's shader draws the characters. A
// frame costs a few kB of upload instead of a full screen of pixels. Returns damaged screen px.
static long draw_text_cells(Output *o, const uint32_t *keys, int gw, int gh, int ox, int oy, int pw, int ph,
	const char *color, gboolean *ok) {
	const Ascii *a = W.ascii;
	int cw = ascii_cell_w(a), ch = ascii_cell_h(a), n = ascii_glyph_count(a);
	int bw = MAX(MAX(gw, n * cw), 9), bh = 1 + gh + ch;
	Buffer *b = get_buffer(o, bw, bh);
	if (!b) {
		*ok = FALSE;
		return 0;
	}
	uint32_t mono = !g_strcmp0(color, "green")   ? 0x33ff66
			: !g_strcmp0(color, "amber") ? 0xffb000
			: !g_strcmp0(color, "white") ? 0xe8e8e8
						     : 0;
	set_scaling(o, LNOME_WALLPAPER_V1_SCALING_TEXT_CELLS, 0, 0);

	g_autofree char *desc =
		g_strdup_printf("%u %d %d %d %d %d %d %d %u %d", W.ascii_gen, gw, gh, cw, ch, ox, oy, W.cfg.ascii_bg, mono, n);
	uint64_t layout = g_str_hash(desc) | 1ull << 40;
	gboolean full = b->layout != layout;
	int ncells = gw * gh;
	if (full) {
		// Header, then the font below the grid (coverage in red); the grid follows below.
		memset(b->data, 0, b->size);
		uint32_t *hdr = (uint32_t *)b->data;
		uint32_t vals[9] = {0x4c4e4d, (uint32_t)gw, (uint32_t)gh, (uint32_t)(cw << 8 | ch), (uint32_t)ox & 0xffffff,
			(uint32_t)oy & 0xffffff, W.cfg.ascii_bg ? 1u : 0u, mono, (uint32_t)n};
		for (int i = 0; i < 9; i++)
			hdr[i] = vals[i] | 0xff000000;
		for (int i = 0; i < n; i++) {
			const uint8_t *g = ascii_glyph(a, i);
			for (int y = 0; y < ch; y++) {
				uint32_t *row = (uint32_t *)(b->data + (size_t)(1 + gh + y) * b->stride) + i * cw;
				for (int x = 0; x < cw; x++)
					row[x] = 0xff000000 | (uint32_t)g[y * cw + x] << 16;
			}
		}
		b->layout = layout;
		cells_reset(&b->cells, &b->ncells, ncells);
	}
	if (b->ncells != ncells)
		cells_reset(&b->cells, &b->ncells, ncells);
	if (o->nshown != ncells)
		cells_reset(&o->shown, &o->nshown, ncells);

	long cells = 0;
	// One rectangle around all the changes, or one per changed row (DAMAGE_ROWS, for comparing):
	// niri pays a fixed cost per rectangle (an upload and a draw each), so fewer is cheaper.
	static int per_row = -1;
	if (per_row < 0)
		per_row = g_getenv("LNOME_WALLPAPER_DAMAGE_ROWS") != NULL;
	int bx0 = gw, by0 = gh, bx1 = -1, by1 = -1;
	for (int gy = 0; gy < gh; gy++) {
		const uint32_t *src = keys + (size_t)gy * gw;
		uint32_t *row = (uint32_t *)(b->data + (size_t)(1 + gy) * b->stride);
		uint32_t *held = b->cells + (size_t)gy * gw, *shown = o->shown + (size_t)gy * gw;
		int first = -1, last = -1;
		for (int gx = 0; gx < gw; gx++) {
			uint32_t key = src[gx];
			gboolean differs = FALSE;
			if (held[gx] != key) {
				held[gx] = key;
				row[gx] = key | 0xff000000;
				differs = TRUE;
			}
			if (shown[gx] != key) {
				shown[gx] = key;
				differs = TRUE;
			}
			if (differs) {
				// A long enough stretch that stayed the same splits the row's damage.
				if (first >= 0 && gx - last > DAMAGE_GAP) {
					if (!full && per_row)
						wl_surface_damage_buffer(o->surface, first, 1 + gy, last - first + 1, 1);
					cells += last - first + 1;
					bx0 = MIN(bx0, first), bx1 = MAX(bx1, last), by0 = MIN(by0, gy), by1 = MAX(by1, gy);
					first = -1;
				}
				if (first < 0)
					first = gx;
				last = gx;
			}
		}
		if (first >= 0) {
			if (!full && per_row)
				wl_surface_damage_buffer(o->surface, first, 1 + gy, last - first + 1, 1);
			cells += last - first + 1;
			bx0 = MIN(bx0, first), bx1 = MAX(bx1, last), by0 = MIN(by0, gy), by1 = MAX(by1, gy);
		}
	}
	if (!full && !per_row && bx1 >= 0) {
		wl_surface_damage_buffer(o->surface, bx0, 1 + by0, bx1 - bx0 + 1, by1 - by0 + 1);
		cells = (long)(bx1 - bx0 + 1) * (by1 - by0 + 1);
	}
	if (full) {
		commit(o, b, TRUE);
		return (long)pw * ph;
	}
	if (cells > 0)
		commit(o, b, FALSE);
	return MIN(cells * cw * ch, (long)pw * ph);
}

#define GEN_MAGIC 0x4c4e47
#define GEN_HEADER 29
#define GEN_PALETTE_AT 32

static gboolean gen_on_gpu(void) {
	return W.lw && W.lw_version >= 2;
}
static gboolean gen_text(void);
static int gen_fps(void);
// niri moves the scene's time on by itself (version 4): nothing for us to do between changes.
static gboolean gen_clock(void) {
	return W.lw && W.lw_version >= 4 && !gen_text();
}
// What it's told: frames a second, 0 = hold still.
static uint32_t gen_clock_fps(void) {
	return gen_clock() && !W.on_battery && !W.held_until ? (uint32_t)CLAMP(gen_fps(), 1, 240) : 0;
}

// Ready to draw: the black hole once its map is traced, the hands once they're read; the others straight away.
static gboolean gen_ready(void) {
	return W.cfg.gen_program && ((W.cfg.gen_program != 1 && W.cfg.gen_program != HANDS) || W.bh_map || (W.cfg.gen_program == HANDS && !gen_on_gpu() && !gen_text()));
}

static void gen_layout(int pw, int ph, int *cols, int *rows, int *ox, int *oy) {
	int cw = ascii_cell_w(W.ascii), ch = ascii_cell_h(W.ascii);
	*cols = MAX(pw / cw, 1), *rows = MAX(ph / ch, 1);
	*ox = (pw - *cols * cw) / 2, *oy = (ph - *rows * ch) / 2;
}

// Hours since midnight, for the meadow's sky.
static double meadow_hour(void) {
	if (!W.cfg.meadow_clock)
		return W.cfg.meadow_hour;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	return g_date_time_get_hour(now) + g_date_time_get_minute(now) / 60.0 + g_date_time_get_seconds(now) / 3600.0;
}

// The generated header (row 0 of the buffer niri reads; resources/lnome-wallpaper-v1.xml): the
// program, its parameters, the style, and this frame's time. Text mode turns the same numbers
// into the shader's uniforms (gen_uniforms), so both ways draw the same scene.
static void gen_header(uint32_t vals[GEN_HEADER], int pw, int ph, int npal, int map_w, int map_h) {
	gboolean ascii = W.cfg.style == STYLE_ASCII && W.ascii;
	gboolean dither = W.cfg.style == STYLE_DITHER && W.pal;
	int cw = ascii ? ascii_cell_w(W.ascii) : 0, ch = ascii ? ascii_cell_h(W.ascii) : 0;
	int nglyph = ascii ? ascii_glyph_count(W.ascii) : 0;
	int cols = 0, rows = 0, ox = 0, oy = 0;
	uint32_t mono = 0;
	if (ascii) {
		gen_layout(pw, ph, &cols, &rows, &ox, &oy);
		const char *color = W.cfg.ascii_color;
		mono = !g_strcmp0(color, "green") ? 0x33ff66 : !g_strcmp0(color, "amber") ? 0xffb000
			: !g_strcmp0(color, "white") ? 0xe8e8e8 : 0;
	}
	const char *dm = W.cfg.dither;
	uint32_t matrix = !g_strcmp0(dm, "none") ? 0 : !g_strcmp0(dm, "bayer4") ? 4 : 8; // diffusion: 8 (per pixel only)
	// Bits 8-15: steadiness in hundredths of a level (version 3: niri chooses the characters).
	uint32_t flags = (W.cfg.ascii_bg ? 1u : 0u) | (ascii && npal ? 2u : 0u) | (uint32_t)CLAMP(W.cfg.ascii_steady, 0, 255) << 8;
	uint32_t ms = (uint32_t)((g_get_monotonic_time() - W.gen_t0) / 1000) & 0xffffff;
	uint32_t v[GEN_HEADER] = {
		GEN_MAGIC, (uint32_t)W.cfg.gen_program, ms, (uint32_t)map_w, (uint32_t)map_h,
		(uint32_t)lround(BH_R_IN * 1000), (uint32_t)lround(BH_R_OUT * 1000),
		(uint32_t)lround(BH_SPEED * W.cfg.gen_speed * 1000), (uint32_t)lround(BH_BEAMING * 1000),
		(uint32_t)lround(BH_EXPOSURE * 1000), (uint32_t)W.cfg.gen_variant, (uint32_t)(W.cfg.gen_stars * 10),
		(uint32_t)(W.cfg.gen_scale * 10), W.cfg.gen_drift ? 6u : 0u,
		ascii ? 2u : dither ? 1u : 0u, (uint32_t)MAX(W.cfg.pixel_size, 1), matrix, (uint32_t)npal, (uint32_t)nglyph,
		(uint32_t)cw, (uint32_t)ch, (uint32_t)ox & 0xffffff, (uint32_t)oy & 0xffffff, (uint32_t)cols, (uint32_t)rows,
		flags, mono, W.pal ? (uint32_t)CLAMP(palette_spread(W.pal), 0, 255) : 0, gen_clock_fps()};
	if (W.cfg.gen_program == MEADOW) {
		v[5] = (uint32_t)lround(meadow_hour() * 1000);
		v[6] = (uint32_t)W.cfg.meadow_wind * 10;
		v[7] = (uint32_t)W.cfg.gen_speed * 1000;
		v[8] = (uint32_t)W.cfg.meadow_clouds * 10;
		v[10] = W.cfg.meadow_grass;
	}
	if (W.cfg.gen_program == SCENE_PACKAGED) {
		static const int at[6] = {5, 6, 8, 9, 11, 12};
		for (int i = 0; i < 6; i++)
			v[at[i]] = W.cfg.scene_params[i];
		v[7] = (uint32_t)W.cfg.gen_speed * 1000;
		v[10] = W.cfg.scene_color;
	}
	if (W.cfg.gen_program == HANDS) {
		v[5] = (uint32_t)W.cfg.hands_angle * 1000;
		v[6] = W.cfg.hands_random ? 1000 : 0;
		v[7] = (uint32_t)W.cfg.gen_speed * 1000;
		v[9] = (uint32_t)W.hands_ph * 1000;
		v[11] = (uint32_t)W.hands_pw * 1000;
		v[10] = W.cfg.hands_color;
	}
	memcpy(vals, v, sizeof v);
}

// Generated, on lnome's niri: the header (program, parameters, style), the black hole's map, and
// for ASCII the font, go up once; after that a frame is the time in the header (one row of
// damage) and the GPU draws the rest, working the picture out once per character or dithered
// pixel in those styles.
static gboolean draw_generated_gpu(Output *o, int pw, int ph) {
	gboolean ascii = W.cfg.style == STYLE_ASCII && W.ascii;
	gboolean dither = W.cfg.style == STYLE_DITHER && W.pal;
	const uint32_t *pal = NULL;
	int npal = (dither || (ascii && !g_strcmp0(W.cfg.ascii_color, "palette"))) && W.pal ? palette_colors(W.pal, &pal) : 0;
	gboolean map = W.bh_map && (W.cfg.gen_program == 1 || W.cfg.gen_program == HANDS);
	int map_w = map ? W.bh_w : 0, map_h = map ? W.bh_h : 0;
	int cw = ascii ? ascii_cell_w(W.ascii) : 0, ch = ascii ? ascii_cell_h(W.ascii) : 0;
	int nglyph = ascii ? ascii_glyph_count(W.ascii) : 0;
	int w = MAX(MAX(map_w, GEN_PALETTE_AT + npal), MAX(nglyph * cw, GEN_HEADER));
	int h = 1 + map_h + ch;
	Buffer *b = get_buffer_fmt(o, w, h, WL_SHM_FORMAT_ARGB8888);
	if (!b)
		return FALSE;
	set_scaling(o, LNOME_WALLPAPER_V1_SCALING_GENERATED, 0, 0);
	if (W.cfg.gen_program == SCENE_PACKAGED && g_strcmp0(o->scene, W.cfg.scene)) {
		lnome_wallpaper_v1_set_scene(W.lw, o->surface, W.cfg.scene);
		g_free(o->scene);
		o->scene = g_strdup(W.cfg.scene);
	}
	uint32_t *hdr = (uint32_t *)b->data;
	uint32_t vals[GEN_HEADER];
	gen_header(vals, pw, ph, npal, map_w, map_h);
	uint64_t layout = (uint64_t)W.bh_gen << 32 | 3;
	gboolean full = b->layout != layout;
	if (full) {
		memset(b->data, 0, b->size);
		for (int y = 0; y < map_h; y++)
			memcpy(b->data + (size_t)(y + 1) * b->stride, W.bh_map + (size_t)y * W.bh_w, (size_t)W.bh_w * 4);
		for (int i = 0; ascii && i < nglyph; i++) {
			const uint8_t *g = ascii_glyph(W.ascii, i);
			for (int y = 0; y < ch; y++) {
				uint32_t *row = (uint32_t *)(b->data + (size_t)(1 + map_h + y) * b->stride) + i * cw;
				for (int x = 0; x < cw; x++)
					row[x] = 0xff000000 | (uint32_t)g[y * cw + x] << 16;
			}
		}
		for (int i = 0; i < GEN_HEADER; i++)
			hdr[i] = vals[i] | 0xff000000;
		for (int i = 0; i < npal; i++)
			hdr[GEN_PALETTE_AT + i] = pal[i] | 0xff000000;
		b->layout = layout;
	}
	hdr[2] = vals[2] | 0xff000000;
	hdr[28] = vals[28] | 0xff000000;
	if (W.cfg.gen_program == MEADOW)
		hdr[5] = vals[5] | 0xff000000;
	if (!full)
		wl_surface_damage_buffer(o->surface, 0, 0, GEN_HEADER, 1);
	commit(o, b, full);
	W.st_damage_px += (long)pw * ph;
	return TRUE;
}

// The shader's uniforms g0..g6 from the header: the same as niri's GenLayout::uniforms
// (src/render_helpers/scaled_surface.rs). Keep in step.
static void gen_uniforms(const uint32_t h[GEN_HEADER], float u[7][4]) {
	float s21 = (float)(((int32_t)(h[21] << 8)) >> 8), s22 = (float)(((int32_t)(h[22] << 8)) >> 8);
	uint32_t flags = h[25], mono = h[26];
	float g[7][4] = {
		{(float)h[1], h[2] / 1000.0f, (float)h[13], (float)h[14]},
		{h[5] / 1000.0f, h[6] / 1000.0f, h[7] / 100000.0f, h[8] / 1000.0f},
		{h[9] / 1000.0f, (float)h[10], h[11] / 1000.0f, h[12] / 1000.0f},
		{(float)h[15], (float)h[16], (float)h[17], (float)h[18]},
		{(float)h[19], (float)h[20], s21, s22},
		{(float)(flags & 3), (mono >> 16 & 255) / 255.0f, (mono >> 8 & 255) / 255.0f, (mono & 255) / 255.0f},
		{(float)h[23], (float)h[24], (float)h[27], 0.0f},
	};
	memcpy(u, g, sizeof g);
}

// ASCII on a generated scene, as a text terminal: the scene once per character on the GPU, here
// (cells.c), and only characters that changed are sent; niri redraws just those. Needs text_cells
// (lnome_wallpaper_v1 version 1) and a GPU for us; without one, niri does it (draw_generated_gpu).
static gboolean gen_text(void) {
	return W.cfg.style == STYLE_ASCII && W.ascii && W.lw && W.cells;
}

// Version 3 of lnome_wallpaper_v1: niri works ASCII out once per character itself, only when we
// send a new time, and keeps the steadiness (src/render_helpers/gen_cells.rs): nothing for us to
// do but the clock. LNOME_WALLPAPER_TEXT_CLIENT=1 keeps our own text mode, for comparing.
static gboolean niri_cells(void) {
	return W.lw && W.lw_version >= 3 && !g_getenv("LNOME_WALLPAPER_TEXT_CLIENT");
}

// Frames a second for a generated scene. Text mode has its own rate: characters move in steps,
// so a dozen a second looks as smooth as more would.
static int gen_fps(void) {
	if (gen_text() || (W.cfg.style == STYLE_ASCII && W.ascii && niri_cells()))
		return W.slow ? MIN(W.cfg.ascii_fps, SAVER_FPS) : W.cfg.ascii_fps;
	return fps_now(30);
}

// How often we draw a generated scene ourselves, in ms. When niri moves it, only the meadow's hour
// is left to tell.
static guint gen_tick_ms(void) {
	return gen_clock() ? 30 * 1000 : (guint)MAX(1000 / gen_fps(), 4);
}
static gboolean gen_ticks(void) {
	return gen_clock() ? W.cfg.gen_program == MEADOW && W.cfg.meadow_clock : gen_on_gpu() || gen_text();
}

static gboolean draw_generated_text(Output *o, int pw, int ph) {
	int cols, rows, ox, oy;
	gen_layout(pw, ph, &cols, &rows, &ox, &oy);
	int cw = ascii_cell_w(W.ascii), ch = ascii_cell_h(W.ascii);
	TextGrid *g = &o->text;
	if (g->cols != cols || g->rows != rows) {
		text_grid_free(g);
		text_grid_init(g, cols, rows);
	}
	const char *color = W.cfg.ascii_color;
	gboolean snap = !g_strcmp0(color, "palette") && W.pal;
	g->glyphs = ascii_glyph_count(W.ascii);
	g->steady = W.cfg.ascii_steady / 100.0f;
	g->mono = !g_strcmp0(color, "green") || !g_strcmp0(color, "amber") || !g_strcmp0(color, "white");
	g->snap = snap ? W.pal : NULL;

	gboolean map = W.bh_map && (W.cfg.gen_program == 1 || W.cfg.gen_program == HANDS);
	uint32_t vals[GEN_HEADER];
	gen_header(vals, pw, ph, 0, map ? W.bh_w : 0, map ? W.bh_h : 0);
	float u[7][4];
	gen_uniforms(vals, u);
	gint64 t0 = g_get_monotonic_time();
	gpu_cells_set_map(W.cells, map ? W.bh_map : NULL, W.bh_w, W.bh_h, map ? W.bh_gen : 0);
	if (!gpu_cells_render(W.cells, u, (float)pw, (float)ph, cols, rows, (float)ox, (float)oy, (float)cw, (float)ch, g->rgba))
		return TRUE; // nothing new this time
	W.st_cells += text_grid_update(g);
	W.st_scene_us += g_get_monotonic_time() - t0;

	// OLED care: the whole grid wanders a few pixels, slowly (a full redraw when it moves).
	if (W.cfg.gen_drift) {
		float time = vals[2] / 1000.0f;
		ox -= (int)floor(6.0 * sin(time * 0.011) + 0.5);
		oy -= (int)floor(6.0 * sin(time * 0.017 + 1.3) + 0.5);
	}
	gboolean ok = TRUE;
	W.st_damage_px += draw_text_cells(o, g->keys, cols, rows, ox, oy, pw, ph, snap ? "true" : color, &ok);
	return ok;
}

// Generated, anywhere else: the black hole as one still frame drawn on the CPU (a frame costs
// ~0.3 s there); the others need lnome's niri and show black.
static gboolean draw_generated_cpu(Output *o, int pw, int ph) {
	if (W.cfg.gen_program != 1) {
		draw_plain(o);
		return TRUE;
	}
	Buffer *b = get_buffer(o, pw, ph);
	if (!b)
		return FALSE;
	set_scaling(o, LNOME_WALLPAPER_V1_SCALING_SMOOTH, 0, 0);
	Image dst = {b->data, b->w, b->h, b->stride};
	bh_shade(W.bh_map, W.bh_w, W.bh_h, 30.0, W.cfg.gen_variant, BH_SPEED * W.cfg.gen_speed / 100.0, &dst);
	commit(o, b, TRUE);
	W.st_damage_px += (long)pw * ph;
	return TRUE;
}

// Draws the current frame on `o`. Returns FALSE if it has to wait (buffers busy).
static gboolean draw_output(Output *o) {
	if (W.cfg.generated) {
		if (!gen_ready()) {
			// The black hole is on its way: nothing at all yet, rather than black and then it. (The
			// desktop fades in once the wallpaper is there; it doesn't wait more than a few seconds.)
			if (!o->drawn && W.bh_waiting)
				return TRUE;
			draw_plain(o);
			return TRUE;
		}
		int pw, ph;
		phys_size(o, &pw, &ph);
		W.st_screen_px += (long)pw * ph;
		gint64 t0 = g_get_monotonic_time();
		gboolean ok = gen_text() ? draw_generated_text(o, pw, ph) : gen_on_gpu() ? draw_generated_gpu(o, pw, ph) : draw_generated_cpu(o, pw, ph);
		W.st_render_us += g_get_monotonic_time() - t0;
		if (ok) {
			W.st_frames++;
			o->dirty = FALSE;
		}
		return ok;
	}
	gboolean ascii = W.cfg.style == STYLE_ASCII;
	if (ascii ? !W.keys || !W.ascii : !W.last) {
		if (!W.uri || (W.video && video_failed(W.video)))
			draw_plain(o);
		return TRUE;
	}
	GstVideoInfo vi;
	GstBuffer *gb = NULL;
	GstMapInfo map;
	Image src = {0};
	if (!ascii) {
		GstCaps *caps = gst_sample_get_caps(W.last);
		gb = gst_sample_get_buffer(W.last);
		if (!caps || !gb || !gst_video_info_from_caps(&vi, caps) || !gst_buffer_map(gb, &map, GST_MAP_READ))
			return TRUE;
		src = (Image){map.data, GST_VIDEO_INFO_WIDTH(&vi), GST_VIDEO_INFO_HEIGHT(&vi), GST_VIDEO_INFO_PLANE_STRIDE(&vi, 0)};
	}
	gint64 t0 = g_get_monotonic_time();
	gboolean ok = TRUE;
	int pw, ph;
	phys_size(o, &pw, &ph);
	W.st_screen_px += (long)pw * ph;

	if (ascii) {
		int cw = ascii_cell_w(W.ascii), ch = ascii_cell_h(W.ascii);
		// Palette colours are already in the keys.
		const char *color = !g_strcmp0(W.cfg.ascii_color, "palette") ? "true" : W.cfg.ascii_color;
		if (W.lw) {
			W.st_damage_px += draw_text_cells(o, W.keys, W.keys_w, W.keys_h, (pw - W.keys_w * cw) / 2, (ph - W.keys_h * ch) / 2, pw, ph, color, &ok);
			goto counted;
		}
		set_scaling(o, LNOME_WALLPAPER_V1_SCALING_SMOOTH, 0, 0);
		Buffer *b = get_buffer(o, pw, ph);
		if (!b) {
			ok = FALSE;
			goto out;
		}
		int ncells = W.keys_w * W.keys_h;
		if (b->ncells != ncells)
			cells_reset(&b->cells, &b->ncells, ncells);
		if (o->nshown != ncells)
			cells_reset(&o->shown, &o->nshown, ncells);
		Image dst = {b->data, b->w, b->h, b->stride};
		int ox = (pw - W.keys_w * cw) / 2, oy = (ph - W.keys_h * ch) / 2;
		DamageCtx d = {o, 0};
		int n = ascii_render(W.ascii, W.keys, W.keys_w, W.keys_h, &dst, ox, oy, color, W.cfg.ascii_bg, b->cells,
			o->shown, add_damage, &d);
		if (n > 0) {
			commit(o, b, FALSE);
			W.st_damage_px += d.px;
		}
	} else {
		int cw, chh, k = W.cfg.style == STYLE_DITHER ? W.cfg.pixel_size : 0;
		render_size(pw, ph, &cw, &chh);
		gboolean upscale = k > 1 || (k == 0 && W.cfg.sharp && (cw < pw || chh < ph));
		if (W.lw && upscale) {
			// lnome's niri scales it with sharp pixels on the GPU: send just the small picture.
			// Pixel size: show exactly pw/k × ph/k of it, so every pixel is exactly k × k.
			Buffer *b = get_buffer(o, cw, chh);
			if (!b) {
				ok = FALSE;
				goto out;
			}
			if (k > 1)
				set_scaling(o, LNOME_WALLPAPER_V1_SCALING_SHARP, (double)pw / k, (double)ph / k);
			else
				set_scaling(o, LNOME_WALLPAPER_V1_SCALING_SHARP, 0, 0);
			// Small, so written straight through: checking what changed costs more than the
			// upload it would save.
			Image canvas = {b->data, b->w, b->h, b->stride};
			effect_place(&src, &canvas, W.cfg.fit);
			if (W.cfg.style == STYLE_DITHER)
				effect_dither(&canvas, W.pal, W.cfg.dither);
			commit(o, b, TRUE);
			W.st_damage_px += (long)pw * ph;
			goto counted;
		}
		set_scaling(o, LNOME_WALLPAPER_V1_SCALING_SMOOTH, 0, 0);
		Buffer *b = get_buffer(o, upscale ? pw : cw, upscale ? ph : chh);
		if (!b) {
			ok = FALSE;
			goto out;
		}
		Image dst = {b->data, b->w, b->h, b->stride};
		// Checking what changed only pays off when we upscale on the CPU (a full-screen buffer
		// for a small picture). A buffer the size of the picture is written straight through:
		// checking costs more than it saves (at 1280×800: 5 ms instead of 0.5 ms a frame; at
		// 320×200 it tripled the CPU of a smooth low-resolution video).
		gboolean whole = upscale && k <= 1; // sharp at a scale that isn't a whole number
		gboolean direct = !upscale;
		if (whole || direct) {
			Image canvas = dst;
			if (whole)
				canvas = (Image){scratch_px((size_t)cw * chh * 4), cw, chh, cw * 4};
			effect_place(&src, &canvas, W.cfg.fit);
			if (W.cfg.style == STYLE_DITHER)
				effect_dither(&canvas, W.pal, W.cfg.dither);
			if (whole)
				effect_upscale_nearest(&canvas, &dst);
			// Neither this buffer nor the screen match the change records any more.
			b->ncells = 0;
			g_clear_pointer(&b->cells, g_free);
			o->nshown = 0;
			g_clear_pointer(&o->shown, g_free);
			commit(o, b, TRUE);
			W.st_damage_px += (long)pw * ph;
		} else {
			Image canvas = {scratch_px((size_t)cw * chh * 4), cw, chh, cw * 4};
			effect_place(&src, &canvas, W.cfg.fit);
			if (W.cfg.style == STYLE_DITHER)
				effect_dither(&canvas, W.pal, W.cfg.dither);
			long px = blit_changed(o, b, &canvas, upscale ? k : 1);
			if (px > 0) {
				commit(o, b, FALSE);
				W.st_damage_px += px * ((long)pw * ph) / ((long)b->w * b->h);
			}
		}
	}
counted:
	W.st_frames++;
out:
	W.st_render_us += g_get_monotonic_time() - t0;
	if (gb)
		gst_buffer_unmap(gb, &map);
	if (ok)
		o->dirty = FALSE;
	return ok;
}

static void draw_dirty(void) {
	if (W.held_until && !(W.cfg.generated && gen_clock()))
		return; // held still (SIGUSR2): drawn when it ends
	for (GList *l = W.outputs; l; l = l->next) {
		Output *o = l->data;
		if (o->configured && o->dirty && !o->frame_cb)
			draw_output(o);
	}
	wl_display_flush(W.dpy);
}

static gboolean all_drawn(void) {
	for (GList *l = W.outputs; l; l = l->next)
		if (((Output *)l->data)->configured && ((Output *)l->data)->dirty)
			return FALSE;
	return TRUE;
}

static void mark_all_dirty(void) {
	for (GList *l = W.outputs; l; l = l->next)
		((Output *)l->data)->dirty = TRUE;
}

// Biggest animation kept in memory (decoded, at the size it's drawn: e.g. 100 frames of a
// 160×45 ASCII grid = 2.9 MB). Longer or bigger ones keep streaming.
#define LOOP_CACHE_MAX (64u << 20)

typedef struct {
	GstClockTime pts;
	GstSample *sample; // Normal / Dithered: a copy of the decoded frame
	uint8_t *z;        // ASCII: keys XOR the previous frame's, deflated
	uLong zlen;
} LoopFrame;

static void loop_frame_free(LoopFrame *f) {
	if (f->sample)
		gst_sample_unref(f->sample);
	g_free(f->z);
	g_free(f);
}

static void loop_clear(void) {
	g_clear_pointer(&W.fcache, g_ptr_array_unref);
	g_clear_pointer(&W.cap_prev, g_free);
	W.loop_bytes = 0;
	W.loop_last = GST_CLOCK_TIME_NONE;
	W.cached = FALSE;
}

static void loop_start(void) {
	loop_clear();
	W.fcache = g_ptr_array_new_with_free_func((GDestroyNotify)loop_frame_free);
}

// ASCII: the current keys, as a delta from the previous captured frame, deflated.
static gboolean loop_store_keys(LoopFrame *f) {
	size_t n = (size_t)W.keys_w * W.keys_h;
	if (!W.keys || !n)
		return FALSE;
	if (!W.cap_prev)
		W.cap_prev = g_new0(uint32_t, n);
	uint32_t *delta = (uint32_t *)scratch_px(n * 4);
	for (size_t i = 0; i < n; i++)
		delta[i] = W.keys[i] ^ W.cap_prev[i];
	memcpy(W.cap_prev, W.keys, n * 4);
	uLong cap = compressBound(n * 4);
	f->z = g_malloc(cap);
	f->zlen = cap;
	if (compress2(f->z, &f->zlen, (const Bytef *)delta, n * 4, 1) != Z_OK)
		return FALSE;
	f->z = g_realloc(f->z, MAX(f->zlen, 1));
	return TRUE;
}

// A new frame from the decoder, already shown (ASCII: its keys are in W.keys). Returns TRUE when
// it wrapped around and we switched to the cache.
static gboolean loop_capture(GstSample *s) {
	if (!W.fcache)
		return FALSE;
	GstBuffer *b = gst_sample_get_buffer(s);
	GstClockTime pts = b ? GST_BUFFER_PTS(b) : GST_CLOCK_TIME_NONE;
	if (!GST_CLOCK_TIME_IS_VALID(pts)) {
		loop_clear(); // no timestamps: can't loop it ourselves
		return FALSE;
	}
	// Wait for the start of the video; ASCII in learnt palette colours also waits until the
	// palette is final (the keys hold the colours).
	gboolean ascii = W.cfg.style == STYLE_ASCII;
	if (W.fcache->len == 0 && (pts > GST_SECOND / 5 || (ascii && W.hist)))
		return FALSE;
	if (W.fcache->len > 0 && pts <= W.loop_last) { // wrapped around: the whole loop is here
		if (W.fcache->len < 2) {
			loop_clear();
			return FALSE;
		}
		GstClockTime avg = W.loop_last / (W.fcache->len - 1);
		W.loop_len = (gint64)((W.loop_last + MAX(avg, GST_MSECOND)) / GST_USECOND);
		W.cached = TRUE;
		W.loop_t0 = g_get_monotonic_time();
		W.loop_idx = G_MAXUINT;
		video_free(W.video);
		W.video = NULL;
		malloc_trim(0);
		W.keys_idx = G_MAXUINT;
		g_clear_pointer(&W.cap_prev, g_free);
		if (ascii && W.last) {
			gst_sample_unref(W.last); // from here on only the keys are shown
			W.last = NULL;
		}
		if (W.debug)
			g_printerr("lnome-wallpaper: loop cached (%u frames, %.1f s, %.1f MB), decoder stopped\n", W.fcache->len,
				W.loop_len / 1e6, W.loop_bytes / 1048576.0);
		return TRUE;
	}
	LoopFrame *f = g_new0(LoopFrame, 1);
	f->pts = pts;
	if (ascii) {
		if (!loop_store_keys(f)) {
			loop_frame_free(f);
			loop_clear();
			return FALSE;
		}
		W.loop_bytes += f->zlen + sizeof *f;
	} else {
		GstBuffer *copy = gst_buffer_copy_deep(b); // the decoder's own buffers go back to its pool
		f->sample = gst_sample_new(copy, gst_sample_get_caps(s), NULL, NULL);
		gst_buffer_unref(copy);
		W.loop_bytes += gst_buffer_get_size(b) + sizeof *f;
	}
	g_ptr_array_add(W.fcache, f);
	if (W.loop_bytes > LOOP_CACHE_MAX) {
		loop_clear();
		return FALSE;
	}
	W.loop_last = pts;
	return FALSE;
}

// ASCII, playing from the cache: rebuild frame i's keys (from frame 0 again after a wrap).
static void loop_show_keys(guint i) {
	size_t n = (size_t)W.keys_w * W.keys_h;
	if (W.keys_idx == G_MAXUINT || i < W.keys_idx) {
		memset(W.keys, 0, n * 4);
		W.keys_idx = G_MAXUINT;
	}
	uint32_t *delta = (uint32_t *)scratch_px(n * 4);
	for (guint j = W.keys_idx == G_MAXUINT ? 0 : W.keys_idx + 1; j <= i; j++) {
		LoopFrame *f = g_ptr_array_index(W.fcache, j);
		uLongf len = n * 4;
		if (uncompress((Bytef *)delta, &len, f->z, f->zlen) != Z_OK || len != n * 4)
			continue;
		for (size_t k = 0; k < n; k++)
			W.keys[k] ^= delta[k];
	}
	W.keys_idx = i;
	mark_all_dirty();
}

static uint32_t *keys_for(int w, int h) {
	if (!W.keys || W.keys_w != w || W.keys_h != h) {
		g_free(W.keys);
		W.keys = g_new0(uint32_t, (size_t)w * h);
		W.keys_w = w, W.keys_h = h;
		g_clear_pointer(&W.cap_prev, g_free);
	}
	return W.keys;
}

// ASCII: the characters for a decoded frame (in the palette's colours if asked).
static void ascii_frame(GstSample *s) {
	GstVideoInfo vi;
	GstBuffer *gb = gst_sample_get_buffer(s);
	GstMapInfo map;
	if (!W.ascii || !gb || !gst_video_info_from_caps(&vi, gst_sample_get_caps(s)) ||
	    !gst_buffer_map(gb, &map, GST_MAP_READ))
		return;
	Image grid = {map.data, GST_VIDEO_INFO_WIDTH(&vi), GST_VIDEO_INFO_HEIGHT(&vi), GST_VIDEO_INFO_PLANE_STRIDE(&vi, 0)};
	if (!g_strcmp0(W.cfg.ascii_color, "palette") && W.pal) {
		// Characters in the palette's colours: snap the (tiny) grid to it first.
		Image snap = {scratch_px((size_t)grid.w * grid.h * 4), grid.w, grid.h, grid.w * 4};
		for (int y = 0; y < grid.h; y++)
			memcpy(snap.data + (size_t)y * snap.stride, grid.data + (size_t)y * grid.stride, (size_t)grid.w * 4);
		effect_dither(&snap, W.pal, "none");
		ascii_keys(W.ascii, &snap, keys_for(grid.w, grid.h));
	} else {
		ascii_keys(W.ascii, &grid, keys_for(grid.w, grid.h));
	}
	gst_buffer_unmap(gb, &map);
}

static void show_sample(GstSample *s) {
	if (W.last)
		gst_sample_unref(W.last);
	W.last = s;
	learn_palette(s);
	if (W.cfg.style == STYLE_ASCII)
		ascii_frame(s);
	mark_all_dirty();
}

static gint64 loop_pts(guint i) {
	return (gint64)(((LoopFrame *)g_ptr_array_index(W.fcache, i))->pts / GST_USECOND);
}

// Playing from the cache: show the frame for now, then sleep until the next one is due.
static gboolean loop_tick(void) {
	gint64 t = (g_get_monotonic_time() - W.loop_t0) % W.loop_len;
	guint i = 0;
	while (i + 1 < W.fcache->len && loop_pts(i + 1) <= t)
		i++;
	if (i != W.loop_idx) {
		W.loop_idx = i;
		LoopFrame *f = g_ptr_array_index(W.fcache, i);
		if (f->sample)
			show_sample(gst_sample_ref(f->sample));
		else
			loop_show_keys(i);
	}
	draw_dirty();
	gint64 next = i + 1 < W.fcache->len ? loop_pts(i + 1) : W.loop_len;
	W.tick = g_timeout_add(MAX((guint)((next - t + 999) / 1000), 4), on_tick, NULL);
	return G_SOURCE_REMOVE;
}

static gboolean on_tick(gpointer _) {
	if (W.cfg.generated) {
		if (!gen_ready() || W.on_battery) {
			W.tick = 0;
			return G_SOURCE_REMOVE;
		}
		// Covered (no frame callback for a second anywhere): stop until niri asks again.
		gboolean waiting = W.outputs != NULL;
		gint64 now = g_get_monotonic_time();
		for (GList *l = W.outputs; l; l = l->next) {
			Output *o = l->data;
			if (o->configured && (!o->frame_cb || now - o->frame_req < G_USEC_PER_SEC))
				waiting = FALSE;
		}
		if (waiting && !gen_clock()) {
			W.hidden = TRUE;
			W.tick = 0;
			return G_SOURCE_REMOVE;
		}
		// A frame where the last one was shown; still pictures don't tick.
		for (GList *l = W.outputs; l; l = l->next) {
			Output *o = l->data;
			if (o->configured && !o->frame_cb && (gen_on_gpu() || gen_text()))
				o->dirty = TRUE;
		}
		draw_dirty();
		if (!gen_ticks()) {
			W.tick = 0;
			return G_SOURCE_REMOVE;
		}
		return G_SOURCE_CONTINUE;
	}
	if (W.cached) {
		W.tick = 0;
		gboolean waiting = W.outputs != NULL;
		gint64 now = g_get_monotonic_time();
		for (GList *l = W.outputs; l; l = l->next) {
			Output *o = l->data;
			if (o->configured && (!o->frame_cb || now - o->frame_req < G_USEC_PER_SEC))
				waiting = FALSE;
		}
		if (waiting) { // covered: no timer at all until niri asks for a frame again (frame_done)
			W.hidden = TRUE;
			W.loop_hidden_at = now;
			return G_SOURCE_REMOVE;
		}
		return loop_tick();
	}
	if (W.video) {
		// No frame callback for a second on every output: we're covered (or the screen is off).
		gboolean waiting = W.outputs != NULL;
		gint64 now = g_get_monotonic_time();
		for (GList *l = W.outputs; l; l = l->next) {
			Output *o = l->data;
			if (o->configured && (!o->frame_cb || now - o->frame_req < G_USEC_PER_SEC))
				waiting = FALSE;
		}
		if (waiting && !W.hidden) {
			W.hidden = TRUE;
			video_set_paused(W.video, TRUE);
		}

		GstSample *s = video_pull(W.video);
		if (s) {
			GstVideoInfo vi;
			GstCaps *caps = gst_sample_get_caps(s);
			if (caps && gst_video_info_from_caps(&vi, caps) && GST_VIDEO_INFO_WIDTH(&vi) == W.frame_w &&
			    GST_VIDEO_INFO_HEIGHT(&vi) == W.frame_h) {
				show_sample(s);
				if (W.save_first) {
					W.save_first = FALSE;
					draw_dirty();
					first_save(s);
				}
				if (loop_capture(s)) {
					// The cache runs its own timer from here (this tick's source goes away
					// by returning REMOVE; loop_tick sets the next one).
					W.tick = 0;
					return loop_tick();
				}
			} else {
				gst_sample_unref(s);
			}
		}
	}
	draw_dirty();

	// A still picture is on every screen: drop the decoder and the frame (nothing to redo).
	if ((W.video ? video_done(W.video) : W.media.image) && (W.last || W.keys) && all_drawn()) {
		video_free(W.video);
		W.video = NULL;
		g_clear_pointer(&W.last, gst_sample_unref);
		if (W.tick) {
			g_source_remove(W.tick);
			W.tick = 0;
		}
		if (W.debug)
			g_printerr("lnome-wallpaper: still picture shown, decoder stopped\n");
	}
	return G_SOURCE_CONTINUE;
}

// ---- what to play, and at what size ---------------------------------------------------------

static char *gnome_uri(void) {
	if (!W.gnome_bg)
		return NULL;
	g_autoptr(GSettings) iface = g_settings_new("org.gnome.desktop.interface");
	g_autofree char *scheme = g_settings_get_string(iface, "color-scheme");
	char *uri = g_settings_get_string(W.gnome_bg, !g_strcmp0(scheme, "prefer-dark") ? "picture-uri-dark" : "picture-uri");
	if (!uri || !*uri) {
		g_free(uri);
		return NULL;
	}
	return uri;
}

// Pre-rendered copies live here (small: a few hundred kB per minute of video).
static char *bake_dir(void) {
	return g_build_filename(g_get_user_state_dir(), "lnome", "wallpaper", NULL);
}

// Keep the newest few pre-rendered files.
static void prune(const char *suffix) {
	g_autofree char *dir = bake_dir();
	GDir *d = g_dir_open(dir, 0, NULL);
	if (!d)
		return;
	GPtrArray *files = g_ptr_array_new_with_free_func(g_free);
	const char *n;
	while ((n = g_dir_read_name(d)))
		if (g_str_has_suffix(n, suffix))
			g_ptr_array_add(files, g_build_filename(dir, n, NULL));
	g_dir_close(d);
	while (files->len > 6) {
		guint oldest = 0;
		time_t ot = G_MAXINT64;
		for (guint i = 0; i < files->len; i++) {
			GStatBuf st;
			if (g_stat(files->pdata[i], &st) == 0 && st.st_mtime < ot)
				ot = st.st_mtime, oldest = i;
		}
		g_unlink(files->pdata[oldest]);
		g_ptr_array_remove_index(files, oldest);
	}
	g_ptr_array_free(files, TRUE);
}

static void bake_prune(void) {
	prune(".webm");
	prune(".first");
}

// What a file is (size, still or not), remembered so a restart doesn't have to open the big
// original with a full decoder just to find out. Key: path + size + modification time.
static char *media_key(const char *uri) {
	g_autofree char *path = g_filename_from_uri(uri, NULL, NULL);
	GStatBuf st;
	if (!path || g_stat(path, &st) != 0)
		return NULL;
	g_autofree char *text = g_strdup_printf("%s|%lld|%lld", path, (long long)st.st_size, (long long)st.st_mtime);
	return g_compute_checksum_for_string(G_CHECKSUM_SHA1, text, -1);
}

static char *media_ini(void) {
	g_autofree char *dir = bake_dir();
	return g_build_filename(dir, "media.ini", NULL);
}

static gboolean media_cached(const char *uri, MediaInfo *mi) {
	g_autofree char *key = media_key(uri), *path = media_ini();
	g_autoptr(GKeyFile) kf = g_key_file_new();
	if (!key || !g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL))
		return FALSE;
	gsize n = 0;
	g_autofree gint *v = g_key_file_get_integer_list(kf, "media", key, &n, NULL);
	if (!v || n != 3 || v[0] <= 0 || v[1] <= 0)
		return FALSE;
	mi->w = v[0], mi->h = v[1], mi->image = v[2] != 0;
	return TRUE;
}

static void media_remember(const char *uri, const MediaInfo *mi) {
	g_autofree char *key = media_key(uri), *path = media_ini(), *dir = bake_dir();
	if (!key || g_mkdir_with_parents(dir, 0700) != 0)
		return;
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
	gint v[3] = {mi->w, mi->h, mi->image};
	g_key_file_set_integer_list(kf, "media", key, v, 3);
	gsize len;
	g_autofree char *data = g_key_file_to_data(kf, &len, NULL);
	g_file_set_contents(path, data, (gssize)len, NULL);
}

// ---- dither palette -------------------------------------------------------------------------

// The palette last built from a picture, one "#rrggbb" per line: lnome Settings offers it as the
// starting point for "My palette".
static void write_auto_palette(const Palette *p) {
	const uint32_t *c;
	int n = palette_colors(p, &c);
	GString *s = g_string_new(NULL);
	for (int i = 0; i < n; i++)
		g_string_append_printf(s, "#%06x\n", c[i]);
	g_autofree char *dir = bake_dir();
	g_autofree char *path = g_build_filename(dir, "palette-auto.txt", NULL);
	if (g_mkdir_with_parents(dir, 0700) == 0)
		g_file_set_contents(path, s->str, (gssize)s->len, NULL);
	g_string_free(s, TRUE);
}

static char *remembered_palette(const char *key) {
	g_autofree char *path = media_ini();
	g_autoptr(GKeyFile) kf = g_key_file_new();
	if (!key || !g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL))
		return NULL;
	return g_key_file_get_string(kf, "palette", key, NULL);
}

static void remember_palette(const char *key, const Palette *p) {
	g_autofree char *path = media_ini(), *dir = bake_dir();
	if (!key || g_mkdir_with_parents(dir, 0700) != 0)
		return;
	const uint32_t *c;
	int n = palette_colors(p, &c);
	GString *s = g_string_new(NULL);
	for (int i = 0; i < n; i++)
		g_string_append_printf(s, "%s#%06x", i ? ";" : "", c[i]);
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
	g_key_file_set_string(kf, "palette", key, s->str);
	g_string_free(s, TRUE);
	gsize len;
	g_autofree char *data = g_key_file_to_data(kf, &len, NULL);
	g_file_set_contents(path, data, (gssize)len, NULL);
}

static void setup_palette(void) {
	if (W.cfg.style != STYLE_DITHER && !(W.cfg.style == STYLE_ASCII && !g_strcmp0(W.cfg.ascii_color, "palette")))
		return;
	if (!g_strcmp0(W.cfg.palette_source, "preset")) {
		W.pal = palette_preset(W.cfg.palette);
		return;
	}
	if (!g_strcmp0(W.cfg.palette_source, "custom") && (W.pal = palette_parse(W.cfg.custom_palette)))
		return;
	// Built from the picture (also: "custom" with no colours yet). Remembered per file and colour
	// count, so it's the same every time (and a restart doesn't have to learn it again).
	g_autofree char *mk = W.uri ? media_key(W.uri) : NULL;
	W.pal_key = mk ? g_strdup_printf("%s-%d", mk, W.cfg.colors) : NULL;
	g_autofree char *saved = remembered_palette(W.pal_key);
	if ((W.pal = palette_parse(saved))) {
		write_auto_palette(W.pal);
		return;
	}
	W.hist = hist_new();
	W.hist_frames = 0;
}

// Auto palette: learn from the first frames (the first 2 seconds of a video, the picture
// itself), rebuilding as it goes, then freeze it so it never flickers.
static void learn_palette(GstSample *s) {
	if (!W.hist)
		return;
	GstVideoInfo vi;
	GstBuffer *gb = gst_sample_get_buffer(s);
	GstMapInfo map;
	if (!gb || !gst_video_info_from_caps(&vi, gst_sample_get_caps(s)) || !gst_buffer_map(gb, &map, GST_MAP_READ))
		return;
	Image img = {map.data, GST_VIDEO_INFO_WIDTH(&vi), GST_VIDEO_INFO_HEIGHT(&vi), GST_VIDEO_INFO_PLANE_STRIDE(&vi, 0)};
	hist_add(W.hist, &img);
	gst_buffer_unmap(gb, &map);
	W.hist_frames++;

	int learn = W.media.image ? 1 : 2 * (W.cfg.fps > 0 ? W.cfg.fps : 30);
	gboolean freeze = W.hist_frames >= learn;
	if (W.hist_frames == 1 || W.hist_frames % 10 == 0 || freeze) {
		uint32_t c[256];
		int n = hist_palette(W.hist, W.cfg.colors, c);
		if (n > 0) {
			palette_free(W.pal);
			W.pal = palette_new(c, n);
		}
	}
	if (freeze && W.pal) {
		remember_palette(W.pal_key, W.pal);
		write_auto_palette(W.pal);
		hist_free(W.hist);
		W.hist = NULL;
		if (W.debug)
			g_printerr("lnome-wallpaper: palette of %d colours built from %d frames\n", W.cfg.colors, W.hist_frames);
	}
}

static void on_baked(gboolean ok, gpointer _) {
	W.bake = NULL;
	if (W.debug)
		g_printerr("lnome-wallpaper: pre-render %s\n", ok ? "done, switching to it" : "failed");
	if (ok) {
		bake_prune();
		schedule_reload();
	}
}

static void stop_playback(void) {
	if (W.tick) {
		g_source_remove(W.tick);
		W.tick = 0;
	}
	video_free(W.video);
	W.video = NULL;
	video_bake_cancel(W.bake);
	W.bake = NULL;
	loop_clear();
	if (W.last) {
		gst_sample_unref(W.last);
		W.last = NULL;
	}
	g_clear_pointer(&W.keys, g_free);
	W.keys_w = W.keys_h = 0;
	ascii_free(W.ascii);
	palette_free(W.pal);
	W.pal = NULL;
	hist_free(W.hist);
	W.hist = NULL;
	g_clear_pointer(&W.pal_key, g_free);
	W.ascii = NULL;
	W.hidden = FALSE;
}

typedef struct {
	guint gen;
	int w, h;
	BhParams params;
	BhGrid grid; // ASCII drawn by niri: one ray per character; all 0 = one per pixel
	uint32_t *map;
	gint64 started;
} BhTrace;

static int bh_map_w(const BhTrace *t) {
	return t->grid.cols > 0 ? t->grid.cols : t->w;
}
static int bh_map_h(const BhTrace *t) {
	return t->grid.cols > 0 ? t->grid.rows : t->h;
}

// The characters a black hole on this screen needs rays for. Several screens share the map, so
// only if they're all the same size.
static BhGrid bh_grid_for(int pw, int ph) {
	BhGrid g = {0};
	if (!(W.cfg.style == STYLE_ASCII && W.ascii && gen_clock()))
		return g;
	for (GList *l = W.outputs; l; l = l->next) {
		int w, h;
		phys_size(l->data, &w, &h);
		if (((Output *)l->data)->configured && (w != pw || h != ph))
			return g;
	}
	g.cw = ascii_cell_w(W.ascii), g.ch = ascii_cell_h(W.ascii);
	gen_layout(pw, ph, &g.cols, &g.rows, &g.ox, &g.oy);
	return g;
}

static void gen_go(void) {
	mark_all_dirty();
	draw_dirty();
	if (!W.tick && !W.on_battery && gen_ticks()) {
		W.tick = g_timeout_add(gen_tick_ms(), on_tick, NULL);
	}
}

static gboolean bh_traced(gpointer data) {
	BhTrace *t = data;
	if (t->gen == W.bh_gen && W.cfg.gen_program == 1) {
		g_free(W.bh_map);
		W.bh_map = t->map, W.bh_w = bh_map_w(t), W.bh_h = bh_map_h(t), W.bh_params = t->params;
		W.bh_pw = t->w, W.bh_ph = t->h, W.bh_grid = t->grid;
		t->map = NULL;
		W.bh_waiting = FALSE;
		if (W.debug)
			g_printerr("lnome-wallpaper: black hole traced at %dx%d in %.2f s%s\n", W.bh_w, W.bh_h,
				(g_get_monotonic_time() - t->started) / 1e6, gen_on_gpu() ? ", drawn by niri" : ", still picture (CPU)");
		gen_go();
	}
	g_free(t->map);
	g_free(t);
	return G_SOURCE_REMOVE;
}

// The last black hole traced, kept for the next login (tracing takes a moment, longer on a slow
// processor). In the state folder, not the cache one: lnome leaves ~/.cache alone.
typedef struct {
	char magic[8];
	int32_t w, h;
	BhParams params;
	BhGrid grid;
} BhSaved;

static char *bh_saved_path(void) {
	return g_build_filename(g_get_user_state_dir(), "lnome", "blackhole.map", NULL);
}

static uint32_t *bh_load(const BhTrace *t) {
	g_autofree char *path = bh_saved_path(), *data = NULL;
	gsize len = 0;
	BhSaved want = {"lnbh2", t->w, t->h, t->params, t->grid};
	gsize n = (gsize)bh_map_w(t) * bh_map_h(t) * 4;
	if (!g_file_get_contents(path, &data, &len, NULL) || len != sizeof want + n ||
		memcmp(data, &want, sizeof want))
		return NULL;
	return g_memdup2(data + sizeof want, n);
}

static void bh_save(const BhTrace *t) {
	g_autofree char *path = bh_saved_path(), *dir = g_path_get_dirname(path);
	gsize n = (gsize)bh_map_w(t) * bh_map_h(t) * 4;
	g_autofree char *data = g_malloc(sizeof(BhSaved) + n);
	BhSaved head = {"lnbh2", t->w, t->h, t->params, t->grid};
	memcpy(data, &head, sizeof head);
	memcpy(data + sizeof head, t->map, n);
	g_mkdir_with_parents(dir, 0700);
	g_file_set_contents(path, data, sizeof head + n, NULL);
}

static gpointer bh_thread(gpointer data) {
	BhTrace *t = data;
	t->map = bh_load(t);
	if (!t->map) {
		t->map = bh_trace(t->w, t->h, &t->params, &t->grid);
		bh_save(t);
	}
	g_idle_add(bh_traced, t);
	return NULL;
}

static gboolean bh_wait_over(gpointer _) {
	W.bh_wait_timer = 0;
	if (W.bh_waiting) {
		W.bh_waiting = FALSE;
		mark_all_dirty();
		draw_dirty();
	}
	return G_SOURCE_REMOVE;
}

// The meadow's colours: its own grass, dark to light, then the sky and the clouds at any hour.
static Palette *meadow_palette(void) {
	uint32_t c[24] = {0x050810, 0x101a30, 0x22304f, 0x3d4f7c, 0x2c68c0, 0x4a86d8, 0x78aeea, 0xa8d4f6, 0xd8ecfa, 0xffffff,
		0xf8f2dc, 0xffcf8a, 0xf59a62, 0xc76a5a, 0x7d5070, 0xb4c4d8};
	static const int SHADES[] = {12, 25, 40, 55, 75, 100, 125, 155};
	for (int i = 0; i < 8; i++) {
		int r = MIN((int)(W.cfg.meadow_grass >> 16 & 255) * SHADES[i] / 100, 255);
		int g = MIN((int)(W.cfg.meadow_grass >> 8 & 255) * SHADES[i] / 100, 255);
		int b = MIN((int)(W.cfg.meadow_grass & 255) * SHADES[i] / 100, 255);
		c[16 + i] = (uint32_t)(r << 16 | g << 8 | b);
	}
	return palette_new(c, G_N_ELEMENTS(c));
}

// Skin, and what's behind it.
static Palette *hands_palette(void) {
	if (W.cfg.hands_picture)
		return palette_preset("rgb64");
	uint32_t c[] = {0x2a1512, 0x4a2720, 0x6d3d30, 0x8f543f, 0xb26d52, 0xd08a69, 0xe6a884, 0xf2c5a2, 0xfbe2c8, 0xffffff,
		W.cfg.hands_color};
	return palette_new(c, G_N_ELEMENTS(c));
}

static void hands_forget(void) {
	if (W.hands_key)
		g_clear_pointer(&W.bh_map, g_free);
	g_clear_pointer(&W.hands_key, g_free);
	g_clear_pointer(&W.hands_want, g_free);
}

// Built from the picture, for generated wallpapers: a palette chosen for each.
static Palette *gen_auto_palette(void) {
	static const uint32_t bh[] = {0x000000, 0x0b0604, 0x1d0d06, 0x34160a, 0x52200c, 0x75300f, 0x9a4312, 0xbd5a18,
		0xd9772a, 0xeb9443, 0xf5b062, 0xfac888, 0xfddcae, 0xfeedd2, 0xffffff, 0x8890a8};
	static const uint32_t aurora[] = {0x000208, 0x020a1a, 0x06152e, 0x0b2540, 0x0f3d3a, 0x10603f, 0x13894a, 0x1cb35a,
		0x3fd47a, 0x7ff0a8, 0xc3ffd9, 0x3a1e5c, 0x5c2d8a, 0x8a44b8, 0xb67be0, 0xffffff};
	static const uint32_t nebula[] = {0x000000, 0x0a0514, 0x170a2a, 0x2a0f45, 0x45155e, 0x661c72, 0x8c2a80, 0xb3418a,
		0xd76a99, 0xf09ab0, 0x2a3f8f, 0x3f6fd0, 0x6fa8ff, 0xb0d4ff, 0xfff0f5, 0xffffff};
	static const uint32_t stars[] = {0x000000, 0x101018, 0x202434, 0x3a4058, 0x5a6480, 0x8090b0, 0xb0c0e0, 0xe0e8ff,
		0xffffff, 0xffe8c0};
	switch (W.cfg.gen_program) {
	case 1: return palette_new(bh, G_N_ELEMENTS(bh));
	case 2: return palette_new(aurora, G_N_ELEMENTS(aurora));
	case 3: return palette_new(nebula, G_N_ELEMENTS(nebula));
	case 4: return palette_new(stars, G_N_ELEMENTS(stars));
	case MEADOW: return meadow_palette();
	case HANDS: return hands_palette();
	default: return palette_preset("pico8");
	}
}

// Dithered / ASCII on a generated wallpaper: the font and the palette.
static void gen_setup_style(int pw) {
	if (W.cfg.style == STYLE_ASCII) {
		int cw = MAX(2, (pw + W.cfg.columns / 2) / W.cfg.columns);
		W.ascii = ascii_new(2 * cw, W.cfg.charset);
		W.ascii_gen++; // text mode sends the new font
	}
	gboolean wants = W.cfg.style == STYLE_DITHER || (W.cfg.style == STYLE_ASCII && !g_strcmp0(W.cfg.ascii_color, "palette"));
	if (!wants)
		return;
	if (!g_strcmp0(W.cfg.palette_source, "preset"))
		W.pal = palette_preset(W.cfg.palette);
	else if (!g_strcmp0(W.cfg.palette_source, "custom"))
		W.pal = palette_parse(W.cfg.custom_palette);
	if (!W.pal)
		W.pal = gen_auto_palette();
}

// The hands (resources/hands.png), and maybe the picture behind them above: read in a thread,
// into one map of w x h premultiplied pixels.
#define HANDS_W 1370
#define HANDS_H 1034

typedef struct {
	char *key, *uri; // the picture, NULL = none
	int pw, ph;      // its size here: the screen's
	int w, h;
	uint32_t *px;
} HandsMap;

static gboolean hands_read(gpointer data) {
	HandsMap *t = data;
	if (t->px && !g_strcmp0(t->key, W.hands_want) && W.cfg.gen_program == HANDS) {
		g_free(W.bh_map);
		W.bh_map = g_steal_pointer(&t->px), W.bh_w = t->w, W.bh_h = t->h;
		W.hands_pw = t->uri ? t->pw : 0, W.hands_ph = t->uri ? t->ph : 0;
		g_free(W.hands_key);
		W.hands_key = g_strdup(t->key);
		W.bh_gen++; // sent again, with it
		gen_go();
	}
	g_free(t->px);
	g_free(t->key);
	g_free(t->uri);
	g_free(t);
	return G_SOURCE_REMOVE;
}

static char *hands_file(void) {
	g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
	g_autofree char *bin = g_path_get_dirname(exe ? exe : "/usr/bin/x");
	g_autofree char *prefix = g_path_get_dirname(bin);
	char *f = g_build_filename(prefix, "share/lnome/hands.png", NULL);
	if (g_file_test(f, G_FILE_TEST_EXISTS))
		return f;
	g_free(f);
	return g_strdup(LNOME_RESOURCES "/hands.png"); // run from where it was built
}

static gpointer hands_thread(gpointer data) {
	HandsMap *t = data;
	uint32_t *behind = NULL;
	if (t->uri) {
		GError *err = NULL;
		MediaInfo mi;
		if (video_probe(t->uri, &mi, &err)) {
			double s = MAX((double)t->pw / mi.w, (double)t->ph / mi.h);
			int sw = MAX((int)lround(mi.w * s), t->pw), sh = MAX((int)lround(mi.h * s), t->ph);
			behind = video_still(t->uri, sw, sh, (sw - t->pw) / 2, (sh - t->ph) / 2, t->pw, t->ph);
		}
		if (!behind) {
			g_warning("%s: %s", t->uri, err ? err->message : "can't read it");
			g_clear_pointer(&t->uri, g_free); // the colour, then
		}
		g_clear_error(&err);
	}
	g_autofree char *file = hands_file();
	g_autofree char *uri = g_filename_to_uri(file, NULL, NULL);
	uint32_t *hands = uri ? video_still(uri, HANDS_W, HANDS_H, 0, 0, HANDS_W, HANDS_H) : NULL;
	if (hands) {
		int top = behind ? t->ph : 0;
		t->w = MAX(HANDS_W, behind ? t->pw : 0), t->h = top + HANDS_H;
		t->px = g_new0(uint32_t, (gsize)t->w * t->h);
		for (int y = 0; y < top; y++)
			for (int x = 0; x < t->pw; x++)
				t->px[(gsize)y * t->w + x] = behind[(gsize)y * t->pw + x] | 0xff000000;
		for (int y = 0; y < HANDS_H; y++)
			for (int x = 0; x < HANDS_W; x++) {
				uint32_t c = hands[(gsize)y * HANDS_W + x], a = c >> 24;
				uint32_t r = (c >> 16 & 255) * a / 255, g = (c >> 8 & 255) * a / 255, b = (c & 255) * a / 255;
				t->px[(gsize)(top + y) * t->w + x] = a << 24 | r << 16 | g << 8 | b;
			}
	} else {
		g_warning("%s: can't read it", file);
	}
	g_free(hands);
	g_free(behind);
	g_idle_add(hands_read, t);
	return NULL;
}

static void hands_start(int w, int h) {
	g_autofree char *uri = NULL;
	if (W.cfg.hands_picture)
		uri = W.cfg.file && g_file_test(W.cfg.file, G_FILE_TEST_IS_REGULAR) ? g_filename_to_uri(W.cfg.file, NULL, NULL) : gnome_uri();
	g_autofree char *key = uri ? g_strdup_printf("%dx%d %s", w, h, uri) : g_strdup("plain");
	if (W.bh_map && !g_strcmp0(key, W.hands_key))
		return;
	hands_forget();
	g_clear_pointer(&W.bh_map, g_free);
	W.hands_want = g_strdup(key);
	HandsMap *t = g_new0(HandsMap, 1);
	t->key = g_steal_pointer(&key), t->uri = g_steal_pointer(&uri), t->pw = w, t->ph = h;
	g_thread_unref(g_thread_new("lnome-hands", hands_thread, t));
	draw_dirty(); // black meanwhile
}

static void start_generated(Output *p) {
	int pw, ph;
	phys_size(p, &pw, &ph);
	W.gen_t0 = g_get_monotonic_time();
	W.bh_gen++;
	for (GList *l = W.outputs; l; l = l->next) // text mode: start from a clean grid
		text_grid_free(&((Output *)l->data)->text);
	gen_setup_style(pw);
	// Text mode needs our own small GPU context; nothing else does.
	gboolean want_cells = W.cfg.style == STYLE_ASCII && W.lw && !niri_cells();
	if (want_cells && !W.cells && !(W.cells = gpu_cells_new(W.dpy)))
		g_warning("ASCII: no GPU here for text mode, niri draws it instead");
	if (!want_cells)
		g_clear_pointer(&W.cells, gpu_cells_free);
	gboolean hands = W.cfg.gen_program == HANDS && (gen_on_gpu() || gen_text());
	if (!hands)
		hands_forget();
	if (W.cfg.gen_program != 1) {
		if (hands) {
			hands_start(pw, ph);
			if (!W.bh_map)
				return; // hands_read goes on
		} else {
			g_clear_pointer(&W.bh_map, g_free);
		}
		gen_go();
		return;
	}
	BhParams bp = {W.cfg.bh_size / 100.0, W.cfg.bh_x / 100.0, W.cfg.bh_y / 100.0, W.cfg.bh_tilt, W.cfg.gen_stars / 100.0};
	BhGrid grid = bh_grid_for(pw, ph);
	if (W.bh_map && W.bh_pw == pw && W.bh_ph == ph && !memcmp(&bp, &W.bh_params, sizeof bp) &&
	    !memcmp(&grid, &W.bh_grid, sizeof grid)) {
		gen_go(); // same screen and camera: keep the map
		return;
	}
	g_clear_pointer(&W.bh_map, g_free);
	BhTrace *t = g_new0(BhTrace, 1);
	t->gen = W.bh_gen, t->w = pw, t->h = ph, t->params = bp, t->grid = grid, t->started = g_get_monotonic_time();
	g_thread_unref(g_thread_new("lnome-bh-trace", bh_thread, t));
	// First time: nothing meanwhile (draw_output), for 3 s at most; afterwards black.
	if (!W.bh_started) {
		W.bh_started = W.bh_waiting = TRUE;
		W.bh_wait_timer = g_timeout_add(3000, bh_wait_over, NULL);
	}
	draw_dirty();
}

// ---- the first picture ------------------------------------------------------------------------
//
// Decoding a large picture (or starting a video) takes 0.1 s and more, and at login the desktop
// waits for it. So the first frame is kept on disk as it's drawn, at the size it's decoded to.

static char *first_path(void) {
	g_autofree char *mk = W.uri ? media_key(W.uri) : NULL;
	if (!mk)
		return NULL;
	g_autofree char *dir = bake_dir();
	g_autofree char *name = g_strdup_printf("%s-%dx%d.first", mk, W.frame_w, W.frame_h);
	return g_build_filename(dir, name, NULL);
}

static GstSample *bgrx_sample(void *px, gsize len) {
	GstCaps *caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "BGRx", "width", G_TYPE_INT, W.frame_w,
		"height", G_TYPE_INT, W.frame_h, "framerate", GST_TYPE_FRACTION, 0, 1, NULL);
	GstBuffer *b = gst_buffer_new_wrapped(px, len);
	GstSample *s = gst_sample_new(b, caps, NULL, NULL);
	gst_buffer_unref(b);
	gst_caps_unref(caps);
	return s;
}

static GstSample *first_load(void) {
	g_autofree char *path = first_path();
	char *px = NULL;
	gsize len = 0;
	if (!path || !g_file_get_contents(path, &px, &len, NULL))
		return NULL;
	if (len != (gsize)W.frame_w * W.frame_h * 4) {
		g_free(px);
		return NULL;
	}
	g_utime(path, NULL); // most recently used
	return bgrx_sample(px, len);
}

static void first_save(GstSample *s) {
	GstVideoInfo vi;
	GstBuffer *gb = gst_sample_get_buffer(s);
	GstMapInfo map;
	g_autofree char *path = first_path(), *dir = bake_dir();
	if (!path || !gb || !gst_video_info_from_caps(&vi, gst_sample_get_caps(s)) || g_mkdir_with_parents(dir, 0700) != 0 ||
	    !gst_buffer_map(gb, &map, GST_MAP_READ))
		return;
	int w = GST_VIDEO_INFO_WIDTH(&vi), h = GST_VIDEO_INFO_HEIGHT(&vi), stride = GST_VIDEO_INFO_PLANE_STRIDE(&vi, 0);
	if (w == W.frame_w && h == W.frame_h && (gsize)stride * (h - 1) + (gsize)w * 4 <= map.size) {
		g_autofree char *px = g_malloc((gsize)w * h * 4);
		for (int y = 0; y < h; y++)
			memcpy(px + (gsize)y * w * 4, map.data + (gsize)y * stride, (gsize)w * 4);
		g_file_set_contents_full(path, px, (gssize)w * h * 4, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
		bake_prune();
	}
	gst_buffer_unmap(gb, &map);
}

static gboolean reload(gpointer _) {
	W.reload_idle = 0;
	W.save_first = FALSE;
	stop_playback();
	if (W.cfg.generated) {
		g_clear_pointer(&W.uri, g_free);
		Output *p = primary();
		if (!p)
			return G_SOURCE_REMOVE;
		for (GList *l = W.outputs; l; l = l->next)
			((Output *)l->data)->dirty = TRUE;
		start_generated(p);
		return G_SOURCE_REMOVE;
	}
	hands_forget();
	g_clear_pointer(&W.cells, gpu_cells_free);
	g_clear_pointer(&W.bh_map, g_free);
	W.bh_gen++;
	video_set_hw_decode(W.cfg.hw_decode);
	g_clear_pointer(&W.uri, g_free);

	if (W.cfg.file) {
		if (g_file_test(W.cfg.file, G_FILE_TEST_IS_REGULAR))
			W.uri = g_filename_to_uri(W.cfg.file, NULL, NULL);
		else
			g_warning("%s: no such file", W.cfg.file);
	}
	if (!W.uri)
		W.uri = gnome_uri();

	Output *p = primary();
	if (!p)
		return G_SOURCE_REMOVE; // no screen yet: reloaded when one is configured
	for (GList *l = W.outputs; l; l = l->next) {
		Output *o = l->data;
		o->dirty = TRUE;
		for (int i = 0; i < 2; i++)
			if (o->bufs[i].cells)
				cells_reset(&o->bufs[i].cells, &o->bufs[i].ncells, o->bufs[i].ncells);
		if (o->shown)
			cells_reset(&o->shown, &o->nshown, o->nshown);
	}

	if (W.uri && g_strcmp0(W.uri, W.media_uri)) {
		GError *err = NULL;
		if (media_cached(W.uri, &W.media)) {
			g_free(W.media_uri);
			W.media_uri = g_strdup(W.uri);
		} else if (video_probe(W.uri, &W.media, &err)) {
			media_remember(W.uri, &W.media);
			g_free(W.media_uri);
			W.media_uri = g_strdup(W.uri);
		} else {
			g_warning("%s: %s", W.uri, err ? err->message : "can't read it");
			g_clear_error(&err);
			g_clear_pointer(&W.uri, g_free);
		}
	}
	setup_palette();
	if (!W.uri) {
		draw_dirty();
		return G_SOURCE_REMOVE;
	}

	// Frame size: the target in decoded pixels for the primary screen.
	int pw, ph;
	phys_size(p, &pw, &ph);
	double sw = W.media.w, sh = W.media.h;
	int unit_w = 1, unit_h = 1, tw = pw, th = ph; // target in px, and px per decoded pixel
	if (W.cfg.style == STYLE_ASCII) {
		// Characters across → character width; height is twice that.
		int cw = MAX(2, (pw + W.cfg.columns / 2) / W.cfg.columns);
		W.ascii = ascii_new(2 * cw, W.cfg.charset);
		W.ascii_gen++;
		unit_w = ascii_cell_w(W.ascii), unit_h = ascii_cell_h(W.ascii);
	} else {
		render_size(pw, ph, &tw, &th);
	}
	double scale_w = tw / sw, scale_h = th / sh;
	double s = W.cfg.fit == FIT_FILL ? MAX(scale_w, scale_h) : MIN(scale_w, scale_h);
	double fw = W.cfg.fit == FIT_STRETCH ? tw : sw * s, fh = W.cfg.fit == FIT_STRETCH ? th : sh * s;
	W.frame_w = MAX(1, (int)(W.cfg.fit == FIT_FILL ? ceil(fw / unit_w) : fw / unit_w + 0.5));
	W.frame_h = MAX(1, (int)(W.cfg.fit == FIT_FILL ? ceil(fh / unit_h) : fh / unit_h + 0.5));

	// Small target from a big video: play a pre-rendered copy at exactly this size (made once,
	// in the background; until then the original plays).
	const char *play = W.uri;
	g_autofree char *baked_uri = NULL;
	gboolean small = (double)W.frame_w * W.frame_h * 4 <= sw * sh;
	if (!W.media.image && small) {
		g_autofree char *path = g_filename_from_uri(W.uri, NULL, NULL);
		GStatBuf st;
		if (path && g_stat(path, &st) == 0) {
			g_autofree char *keytext = g_strdup_printf("v3|%s|%lld|%lld|%dx%d", path, (long long)st.st_size,
				(long long)st.st_mtime, W.frame_w, W.frame_h);
			g_autofree char *key = g_compute_checksum_for_string(G_CHECKSUM_SHA1, keytext, -1);
			g_autofree char *dir = bake_dir();
			g_autofree char *name = g_strdup_printf("%s.webm", key);
			g_autofree char *out = g_build_filename(dir, name, NULL);
			if (g_file_test(out, G_FILE_TEST_IS_REGULAR)) {
				baked_uri = g_filename_to_uri(out, NULL, NULL);
				play = baked_uri;
				g_utime(out, NULL); // most recently used
			} else if (g_mkdir_with_parents(dir, 0700) == 0) {
				W.bake = video_bake(W.uri, W.frame_w, W.frame_h, out, on_baked, NULL);
			}
		}
	}
	if (W.debug)
		g_printerr("lnome-wallpaper: screen %dx%d (logical %dx%d), %s %dx%d -> frames %dx%d (%s)%s\n", pw, ph,
			p->log_w, p->log_h, W.media.image ? "image" : "video", W.media.w, W.media.h, W.frame_w, W.frame_h, play == W.uri ? "original" : "pre-rendered",
			W.bake ? ", pre-rendering in the background" : "");

	// The kept first frame right away. That's all there is to a picture; a video starts behind it.
	static gboolean any; // has something been shown since the start?
	GstSample *first = W.media.image || !W.hist ? first_load() : NULL;
	if (!first && W.on_battery && !any && !W.media.image) {
		uint32_t *px = video_still(W.uri, W.frame_w, W.frame_h, 0, 0, W.frame_w, W.frame_h);
		first = px ? bgrx_sample(px, (gsize)W.frame_w * W.frame_h * 4) : NULL;
	}
	gboolean kept = first != NULL;
	if (kept && (!any || W.media.image)) {
		show_sample(first);
		draw_dirty();
	} else if (kept) {
		gst_sample_unref(first);
	}
	any = TRUE;
	if (W.on_battery && !W.media.image)
		return G_SOURCE_REMOVE; // the last picture stays
	if (kept && W.media.image) {
		W.tick = g_timeout_add(16, on_tick, NULL); // until it's on every screen
		return G_SOURCE_REMOVE;
	}
	W.save_first = !kept;

	W.video = video_new(play, W.frame_w, W.frame_h, W.media.image ? 0 : W.cfg.fps > 0 ? fps_now(0) : W.slow ? SAVER_FPS : 0);
	// Probing (and any previous pipeline) used big decoder buffers; glibc keeps freed memory, so
	// hand it back once the new pipeline has settled.
	malloc_trim(0);
	if (!W.trim_timer)
		W.trim_timer = g_timeout_add_seconds(3, trim_later, NULL);
	int fps = fps_now(60);
	if (!W.media.image)
		loop_start();
	W.tick = g_timeout_add(MAX(1000 / fps, 4), on_tick, NULL);
	return G_SOURCE_REMOVE;
}

static gboolean trim_later(gpointer _) {
	W.trim_timer = 0;
	malloc_trim(0);
	return G_SOURCE_REMOVE;
}

static void schedule_reload(void) {
	if (!W.reload_idle)
		W.reload_idle = g_idle_add(reload, NULL);
}

// ---- Wayland --------------------------------------------------------------------------------

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
	Output *o = data;
	zwlr_layer_surface_v1_ack_configure(l, serial);
	gboolean changed = !o->configured || o->log_w != (int)w || o->log_h != (int)h;
	o->log_w = (int)w, o->log_h = (int)h;
	o->configured = TRUE;
	if (changed) {
		wp_viewport_set_destination(o->viewport, o->log_w, o->log_h);
		struct wl_region *r = wl_compositor_create_region(W.compositor);
		wl_region_add(r, 0, 0, o->log_w, o->log_h);
		wl_surface_set_opaque_region(o->surface, r);
		wl_region_destroy(r);
		schedule_reload();
	}
}

static void output_destroy_surface(Output *o) {
	for (int i = 0; i < 2; i++)
		buffer_destroy(&o->bufs[i]);
	if (o->frame_cb)
		wl_callback_destroy(o->frame_cb);
	if (o->viewport)
		wp_viewport_destroy(o->viewport);
	if (o->layer)
		zwlr_layer_surface_v1_destroy(o->layer);
	if (o->surface)
		wl_surface_destroy(o->surface);
	g_free(o->shown);
	text_grid_free(&o->text);
	g_clear_pointer(&o->scene, g_free);
	o->shown = NULL, o->nshown = 0;
	o->frame_cb = NULL, o->viewport = NULL, o->layer = NULL, o->surface = NULL, o->configured = FALSE;
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *l) {
	output_destroy_surface(data);
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {layer_configure, layer_closed};

static void output_create_surface(Output *o) {
	if (o->surface || !W.compositor || !W.layer_shell || !W.viewporter)
		return;
	o->surface = wl_compositor_create_surface(W.compositor);
	o->viewport = wp_viewporter_get_viewport(W.viewporter, o->surface);
	struct wl_region *none = wl_compositor_create_region(W.compositor);
	wl_surface_set_input_region(o->surface, none);
	wl_region_destroy(none);
	o->layer = zwlr_layer_shell_v1_get_layer_surface(W.layer_shell, o->surface, o->wl,
		ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "wallpaper");
	zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o);
	zwlr_layer_surface_v1_set_anchor(o->layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
						       ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(o->layer, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(o->layer, 0);
	wl_surface_commit(o->surface);
}

static void output_geometry(void *data, struct wl_output *wl, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub,
	const char *make, const char *model, int32_t transform) {
	((Output *)data)->transform = transform;
}
static void output_mode(void *data, struct wl_output *wl, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
	Output *o = data;
	if (flags & WL_OUTPUT_MODE_CURRENT) {
		gboolean changed = o->mode_w != w || o->mode_h != h;
		o->mode_w = w, o->mode_h = h;
		if (changed && o->configured)
			schedule_reload();
	}
}
static void output_done(void *data, struct wl_output *wl) {
}
static void output_scale(void *data, struct wl_output *wl, int32_t s) {
	((Output *)data)->scale = s;
}
static const struct wl_output_listener output_listener = {
	.geometry = output_geometry, .mode = output_mode, .done = output_done, .scale = output_scale};

static void registry_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
	if (!strcmp(iface, wl_compositor_interface.name)) {
		W.compositor = wl_registry_bind(r, name, &wl_compositor_interface, MIN(version, 4));
	} else if (!strcmp(iface, wl_shm_interface.name)) {
		W.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	} else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
		W.layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, MIN(version, 4));
	} else if (!strcmp(iface, wp_viewporter_interface.name)) {
		W.viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
	} else if (!strcmp(iface, lnome_wallpaper_v1_interface.name) && !g_getenv("LNOME_WALLPAPER_NO_GPU")) {
		W.lw_version = MIN(version, 5u);
		W.lw = wl_registry_bind(r, name, &lnome_wallpaper_v1_interface, W.lw_version);
	} else if (!strcmp(iface, wl_output_interface.name)) {
		Output *o = g_new0(Output, 1);
		o->name = name;
		o->scale = 1;
		o->wl = wl_registry_bind(r, name, &wl_output_interface, MIN(version, 2));
		wl_output_add_listener(o->wl, &output_listener, o);
		W.outputs = g_list_append(W.outputs, o);
		output_create_surface(o);
	}
}

static void registry_remove(void *data, struct wl_registry *r, uint32_t name) {
	for (GList *l = W.outputs; l; l = l->next) {
		Output *o = l->data;
		if (o->name == name) {
			output_destroy_surface(o);
			wl_output_destroy(o->wl);
			W.outputs = g_list_delete_link(W.outputs, l);
			g_free(o);
			schedule_reload();
			return;
		}
	}
}
static const struct wl_registry_listener registry_listener = {registry_global, registry_remove};

// GLib source for the Wayland connection (the prepare_read / read_events dance).
typedef struct {
	GSource base;
	GPollFD pfd;
	gboolean reading;
} WlSource;

static gboolean wl_prepare(GSource *s, int *timeout) {
	WlSource *ws = (WlSource *)s;
	*timeout = -1;
	if (ws->reading)
		return FALSE;
	while (wl_display_prepare_read(W.dpy) != 0)
		wl_display_dispatch_pending(W.dpy);
	ws->reading = TRUE;
	wl_display_flush(W.dpy);
	return FALSE;
}

static gboolean wl_check(GSource *s) {
	WlSource *ws = (WlSource *)s;
	if (!ws->reading)
		return FALSE;
	ws->reading = FALSE;
	if (ws->pfd.revents & G_IO_IN) {
		if (wl_display_read_events(W.dpy) < 0)
			g_main_loop_quit(W.loop);
		return TRUE;
	}
	wl_display_cancel_read(W.dpy);
	if (ws->pfd.revents & (G_IO_ERR | G_IO_HUP))
		g_main_loop_quit(W.loop);
	return FALSE;
}

static gboolean wl_dispatch(GSource *s, GSourceFunc cb, gpointer data) {
	if (wl_display_dispatch_pending(W.dpy) < 0)
		g_main_loop_quit(W.loop);
	return G_SOURCE_CONTINUE;
}

static GSourceFuncs wl_funcs = {wl_prepare, wl_check, wl_dispatch, NULL, NULL, NULL};

// ---- watching settings and power ------------------------------------------------------------

static void on_ini_changed(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent ev, gpointer _) {
	if (ev != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT && ev != G_FILE_MONITOR_EVENT_CREATED &&
	    ev != G_FILE_MONITOR_EVENT_RENAMED && ev != G_FILE_MONITOR_EVENT_MOVED_IN)
		return;
	Config c = {0};
	config_load(&c);
	if (config_equal(&c, &W.cfg)) {
		config_clear(&c);
		return;
	}
	config_clear(&W.cfg);
	W.cfg = c;
	schedule_reload();
}

static void on_gnome_bg(GSettings *s, const char *key, gpointer _) {
	if (!W.cfg.file)
		schedule_reload();
}

static gboolean read_on_battery(void) {
	GDir *d = g_dir_open("/sys/class/power_supply", 0, NULL);
	if (!d)
		return FALSE;
	gboolean has_mains = FALSE, online = FALSE;
	const char *n;
	while ((n = g_dir_read_name(d))) {
		g_autofree char *tp = g_build_filename("/sys/class/power_supply", n, "type", NULL);
		g_autofree char *type = NULL;
		if (!g_file_get_contents(tp, &type, NULL, NULL) || !g_str_has_prefix(type, "Mains"))
			continue;
		has_mains = TRUE;
		g_autofree char *op = g_build_filename("/sys/class/power_supply", n, "online", NULL);
		g_autofree char *on = NULL;
		if (g_file_get_contents(op, &on, NULL, NULL) && on[0] == '1')
			online = TRUE;
	}
	g_dir_close(d);
	return has_mains && !online;
}

// Power Saver on (power-profiles-daemon)?
static GDBusProxy *profiles;

static gboolean in_saver(void) {
	g_autoptr(GVariant) v = profiles ? g_dbus_proxy_get_cached_property(profiles, "ActiveProfile") : NULL;
	return v && !g_strcmp0(g_variant_get_string(v, NULL), "power-saver");
}

// The lowest charge of the batteries, in %; -1: none.
static int battery_level(void) {
	GDir *d = g_dir_open("/sys/class/power_supply", 0, NULL);
	if (!d)
		return -1;
	int level = -1;
	const char *n;
	while ((n = g_dir_read_name(d))) {
		g_autofree char *tp = g_build_filename("/sys/class/power_supply", n, "type", NULL);
		g_autofree char *type = NULL, *cap = NULL;
		if (!g_file_get_contents(tp, &type, NULL, NULL) || !g_str_has_prefix(type, "Battery"))
			continue;
		g_autofree char *cp = g_build_filename("/sys/class/power_supply", n, "capacity", NULL);
		if (g_file_get_contents(cp, &cap, NULL, NULL) && (level < 0 || atoi(cap) < level))
			level = atoi(cap);
	}
	g_dir_close(d);
	return level;
}

static gboolean paused_for_power(void) {
	if (!W.cfg.pause_on_battery && !W.cfg.stop_below)
		return FALSE;
	if (!read_on_battery())
		return FALSE;
	int level = W.cfg.stop_below ? battery_level() : -1;
	return W.cfg.pause_on_battery || (level >= 0 && level < W.cfg.stop_below);
}

static gboolean on_power_tick(gpointer _) {
	gboolean b = paused_for_power(), slow = W.cfg.slow_in_saver && in_saver();
	if (b != W.on_battery || slow != W.slow) {
		W.on_battery = b;
		W.slow = slow;
		if (W.debug)
			g_printerr("lnome-wallpaper: %s\n", b ? "saving power: paused" : slow ? "power saver: 24 fps" : "playing");
		schedule_reload(); // on battery: keeps the last picture, stops decoding
	}
	return G_SOURCE_CONTINUE;
}

// What it's doing, for Settings: how niri shows it decides most of the cost.
static const char *stats_mode(void) {
	if (W.held_until)
		return "held";
	if (W.on_battery)
		return "paused";
	if (W.hidden)
		return "hidden";
	if (W.cfg.generated)
		return gen_text() ? "text" : !gen_on_gpu() ? "cpu"
			: niri_cells() && W.cfg.style != STYLE_NORMAL ? "niri-cells" : "shader";
	return W.video ? "video" : W.cached ? "loop" : "still";
}

static gboolean on_stats(gpointer _) {
	gint64 now = g_get_monotonic_time();
	double secs = W.stats_at ? (now - W.stats_at) / 1e6 : 1.0;
	W.stats_at = now;
	double gpu_ms = gen_text() ? gpu_cells_take_gpu_ms(W.cells) : -1;
	double fps = W.cfg.generated && gen_clock() ? gen_clock_fps() : W.st_commits / MAX(secs, 0.001);
	double cpu_ms = W.st_frames ? W.st_render_us / 1000.0 / W.st_frames : 0.0;
	double damage = W.st_screen_px ? 100.0 * W.st_damage_px / W.st_screen_px : 0.0;
	long cells = W.st_frames ? W.st_cells / W.st_frames : 0;
	if (W.debug) {
		g_autofree char *gpu = gpu_ms >= 0 ? g_strdup_printf(", GPU %.2f ms", gpu_ms) : g_strdup("");
		g_printerr("lnome-wallpaper: %d frames drawn, %d commits, %.2f ms/frame (scene %.2f ms%s, %ld cells changed), "
			   "damage %.1f%% of the screen [%s]\n",
			W.st_frames, W.st_commits, cpu_ms, W.st_frames ? W.st_scene_us / 1000.0 / W.st_frames : 0.0, gpu,
			cells, damage, stats_mode());
	}
	if (now < W.report_until) {
		g_autofree char *path = g_build_filename(g_get_user_runtime_dir(), "lnome-wallpaper.stats", NULL);
		g_autofree char *text = g_strdup_printf("mode=%s\nfps=%.1f\ncpu_ms=%.2f\ngpu_ms=%.3f\ncells=%ld\ncols=%d\nrows=%d\n"
							"damage=%.1f\n",
			stats_mode(), fps, cpu_ms, gpu_ms, cells, W.outputs ? ((Output *)W.outputs->data)->text.cols : 0,
			W.outputs ? ((Output *)W.outputs->data)->text.rows : 0, damage);
		g_file_set_contents(path, text, -1, NULL);
	}
	W.st_frames = W.st_commits = 0;
	W.st_render_us = W.st_scene_us = 0;
	W.st_cells = 0;
	W.st_damage_px = W.st_screen_px = 0;
	if (!W.debug && now >= W.report_until) {
		W.stats_id = 0;
		W.stats_at = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static gboolean on_report(gpointer _) {
	W.report_until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	if (!W.stats_id) {
		W.stats_at = g_get_monotonic_time();
		W.st_frames = W.st_commits = 0;
		W.st_render_us = W.st_scene_us = 0;
		W.st_cells = 0;
		W.st_damage_px = W.st_screen_px = 0;
		gpu_cells_take_gpu_ms(W.cells);
		W.stats_id = g_timeout_add_seconds(1, on_stats, NULL);
	}
	return G_SOURCE_CONTINUE;
}

static void hold_redraw(void) {
	if (W.cfg.generated && gen_clock()) // niri has to be told
		mark_all_dirty();
	draw_dirty();
}

static gboolean on_hold_end(gpointer _) {
	W.held_id = 0;
	W.held_until = 0;
	if (W.video && !W.on_battery && !W.hidden)
		video_set_paused(W.video, FALSE);
	hold_redraw();
	return G_SOURCE_REMOVE;
}

static gboolean on_hold(gpointer _) {
	W.held_until = g_get_monotonic_time() + 12 * G_USEC_PER_SEC;
	if (W.video)
		video_set_paused(W.video, TRUE);
	if (W.held_id)
		g_source_remove(W.held_id);
	W.held_id = g_timeout_add_seconds(12, on_hold_end, NULL);
	if (W.cfg.generated && gen_clock())
		hold_redraw();
	return G_SOURCE_CONTINUE;
}

static gboolean on_signal(gpointer _) {
	g_main_loop_quit(W.loop);
	return G_SOURCE_REMOVE;
}

int main(int argc, char **argv) {
	gst_init(&argc, &argv);
	W.debug = g_getenv("LNOME_WALLPAPER_DEBUG") != NULL;

	W.dpy = wl_display_connect(NULL);
	if (!W.dpy) {
		g_printerr("lnome-wallpaper: no Wayland display\n");
		return 1;
	}

	// One per display.
	g_autofree char *lockname = g_strdup_printf("lnome-wallpaper-%s.lock", g_getenv("WAYLAND_DISPLAY") ?: "wayland-0");
	g_autofree char *lockpath = g_build_filename(g_get_user_runtime_dir(), lockname, NULL);
	int lockfd = open(lockpath, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lockfd >= 0 && flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
		if (W.debug)
			g_printerr("lnome-wallpaper: already running\n");
		return 0;
	}

	config_load(&W.cfg);
	GSettingsSchema *schema = g_settings_schema_source_lookup(g_settings_schema_source_get_default(),
		"org.gnome.desktop.background", TRUE);
	if (schema) {
		g_settings_schema_unref(schema);
		W.gnome_bg = g_settings_new("org.gnome.desktop.background");
		g_signal_connect(W.gnome_bg, "changed", G_CALLBACK(on_gnome_bg), NULL);
	}

	// At login niri answers only once the graphics card is set up: until then, what doesn't need it.
	profiles = g_dbus_proxy_new_for_bus_sync(G_BUS_TYPE_SYSTEM, G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START, NULL,
		"net.hadess.PowerProfiles", "/net/hadess/PowerProfiles", "net.hadess.PowerProfiles", NULL, NULL);
	if (profiles)
		g_signal_connect_swapped(profiles, "g-properties-changed", G_CALLBACK(on_power_tick), NULL);
	W.on_battery = paused_for_power();
	W.slow = W.cfg.slow_in_saver && in_saver();
	if (W.cfg.style == STYLE_ASCII && !W.cfg.generated)
		ascii_free(ascii_new(16, W.cfg.charset)); // looks through the fonts

	struct wl_registry *reg = wl_display_get_registry(W.dpy);
	wl_registry_add_listener(reg, &registry_listener, NULL);
	wl_display_roundtrip(W.dpy);
	if (!W.compositor || !W.shm || !W.layer_shell || !W.viewporter) {
		g_printerr("lnome-wallpaper: the compositor lacks wlr-layer-shell or wp_viewporter\n");
		return 1;
	}
	if (W.lw_version >= 5) { // packaged scenes need to know niri can draw them
		config_clear(&W.cfg);
		memset(&W.cfg, 0, sizeof W.cfg);
		config_load(&W.cfg);
	}
	for (GList *l = W.outputs; l; l = l->next)
		output_create_surface(l->data);
	wl_display_roundtrip(W.dpy);

	W.loop = g_main_loop_new(NULL, FALSE);
	GSource *src = g_source_new(&wl_funcs, sizeof(WlSource));
	WlSource *ws = (WlSource *)src;
	ws->pfd.fd = wl_display_get_fd(W.dpy);
	ws->pfd.events = G_IO_IN | G_IO_ERR | G_IO_HUP;
	g_source_add_poll(src, &ws->pfd);
	g_source_attach(src, NULL);

	g_autofree char *ini = ini_path();
	g_autoptr(GFile) inif = g_file_new_for_path(ini);
	g_autoptr(GFileMonitor) mon = g_file_monitor_file(inif, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
	if (mon)
		g_signal_connect(mon, "changed", G_CALLBACK(on_ini_changed), NULL);

	g_timeout_add_seconds(10, on_power_tick, NULL);
	if (W.debug)
		W.stats_id = g_timeout_add_seconds(1, on_stats, NULL);
	g_unix_signal_add(SIGUSR1, on_report, NULL);
	g_unix_signal_add(SIGUSR2, on_hold, NULL);
	g_unix_signal_add(SIGTERM, on_signal, NULL);
	g_unix_signal_add(SIGINT, on_signal, NULL);

	schedule_reload();
	g_main_loop_run(W.loop);

	stop_playback();
	return 0;
}
