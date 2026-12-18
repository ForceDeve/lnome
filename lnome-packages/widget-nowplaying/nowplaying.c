// The now-playing widget: the song on the desktop, in a few styles, with a visualiser.
// What's playing and what it sounds like come from lnome-common/media.c and spectrum.c; all the
// now-playing widgets share one of each, and the sound is only listened to while one can be seen.
#include "media.h"
#include "spectrum.h"
#include "widget.h"

#include <math.h>
#include <string.h>

#define BARS 40

typedef enum { B_NONE, B_PREV, B_TOGGLE, B_NEXT, B_SEEK, B_RAISE } Button;

typedef struct {
	double x, y, w, h;
	Button b;
} Hit;

typedef struct {
	double r, g, b;
} Rgb;

// What moves: drawn every frame, over a picture of all the rest.
typedef struct {
	enum { M_BARS, M_RING, M_LABEL } what;
	double x, y, w, h; // ring, label: middle, radius and the bars' length
	Rgb color;
	double alpha;
} Moving;

typedef struct {
	LnomeWidget *w;
	cairo_surface_t *still;
	double still_w, still_h;
	gint64 still_at;
	gboolean stale; // it's to be drawn again
	Moving moving[4];
	int n_moving;
	Hit hits[8];
	int n_hits;
	Button hover;
	gboolean inside, seen;
	guint clock; // how far the song is, when nothing else draws
	double angle; // the record's
	gint64 turned_at;
	gboolean listening;
} Now;

static struct {
	GPtrArray *all; // Now*
	Media *media;
	Spectrum *spectrum;
	int listeners;
	float bars[BARS];
	gint64 read_at;
	char *art_path;
	cairo_surface_t *art;
} S;

static const MediaState *song(void) {
	return media_state(S.media);
}

// ---- what moves -----------------------------------------------------------------------------------

static void redraw_all(Now *n) {
	n->stale = TRUE;
	widget_redraw(n->w);
}

static gboolean on_clock(gpointer data) {
	redraw_all(data);
	return G_SOURCE_CONTINUE;
}

static gboolean has_visualiser(Now *n) {
	return !widget_option_is(n->w, "visualiser", "off") || widget_option_is(n->w, "style", "bars");
}

// Listens, animates and ticks only as far as what's shown needs it.
static void follow(Now *n) {
	gboolean live = n->seen && song()->present && song()->playing;
	gboolean listen = live && has_visualiser(n);
	gboolean turn = live && widget_option_is(n->w, "style", "record");
	if (listen != n->listening) {
		n->listening = listen;
		S.listeners += listen ? 1 : -1;
		if (S.listeners && !S.spectrum)
			S.spectrum = spectrum_new();
		else if (!S.listeners)
			g_clear_pointer(&S.spectrum, spectrum_free);
	}
	widget_animate(n->w, listen || turn ? (widget_option_is(n->w, "fps", "60") ? 60 : 30) : 0);
	gboolean tick = live && !listen && !turn && widget_option_on(n->w, "progress");
	if (tick && !n->clock)
		n->clock = g_timeout_add_seconds(1, on_clock, n);
	else if (!tick)
		g_clear_handle_id(&n->clock, g_source_remove);
	n->turned_at = 0;
}

static void on_media(const MediaState *m, gpointer _) {
	if (g_strcmp0(m->art, S.art_path)) {
		g_clear_pointer(&S.art, cairo_surface_destroy);
		g_free(S.art_path);
		S.art_path = g_strdup(m->art);
		if (m->art) {
			S.art = cairo_image_surface_create_from_png(m->art);
			if (cairo_surface_status(S.art) != CAIRO_STATUS_SUCCESS)
				g_clear_pointer(&S.art, cairo_surface_destroy);
		}
	}
	for (guint i = 0; i < S.all->len; i++) {
		Now *n = g_ptr_array_index(S.all, i);
		follow(n);
		redraw_all(n);
	}
}

static void read_bars(void) {
	gint64 now = g_get_monotonic_time();
	if (now - S.read_at < 5000)
		return; // another widget did, for this frame
	S.read_at = now;
	if (S.spectrum) {
		spectrum_read(S.spectrum, S.bars, BARS);
	} else {
		memset(S.bars, 0, sizeof S.bars);
	}
}

// ---- drawing --------------------------------------------------------------------------------------

static Rgb bars_color(Now *n, gboolean on_cover) {
	const LnomeWidgetTheme *t = widget_theme(n->w);
	const MediaState *m = song();
	if (widget_option_is(n->w, "colour", "text"))
		return on_cover ? (Rgb){1, 1, 1} : (Rgb){t->fg[0], t->fg[1], t->fg[2]};
	if (widget_option_is(n->w, "colour", "cover") && m->has_color) {
		double k = t->dark || on_cover ? 1 : 0.65;
		return (Rgb){m->color[0] / 255.0 * k, m->color[1] / 255.0 * k, m->color[2] / 255.0 * k};
	}
	return (Rgb){t->accent[0], t->accent[1], t->accent[2]};
}

static double bar(int i, int n) {
	int a = i * BARS / n, b = MAX((i + 1) * BARS / n, a + 1);
	float v = 0;
	for (int k = a; k < b && k < BARS; k++)
		v = fmaxf(v, S.bars[k]);
	return v;
}

static void add_moving(Now *n, Moving m) {
	if (n->n_moving < (int)G_N_ELEMENTS(n->moving))
		n->moving[n->n_moving++] = m;
}

static void draw_bars(Now *n, cairo_t *cr, double x, double y, double w, double h, Rgb c, double alpha) {
	add_moving(n, (Moving){M_BARS, x, y, w, h, c, alpha});
}

static void move_bars(Now *n, cairo_t *cr, double x, double y, double w, double h, Rgb c, double alpha) {
	const char *look = widget_option(n->w, "visualiser");
	if (!strcmp(look, "off") || !strcmp(look, "ring"))
		look = "bars";
	read_bars();
	int count = CLAMP((int)(w / 8), 6, BARS);
	double step = w / count, bw = fmax(step * 0.62, 1);
	cairo_set_source_rgba(cr, c.r, c.g, c.b, alpha);
	if (!strcmp(look, "dots")) {
		int rows = MAX(2, (int)(h / step));
		double cell = h / rows, d = fmin(bw, cell * 0.7);
		for (int pass = 0; pass < 2; pass++) {
			for (int i = 0; i < count; i++) {
				int on = MAX(1, (int)lround(bar(i, count) * rows));
				for (int k = pass ? 0 : on; k < (pass ? on : rows); k++) {
					cairo_new_sub_path(cr);
					cairo_arc(cr, x + step * (i + 0.5), y + h - cell * (k + 0.5), d / 2, 0, 2 * G_PI);
				}
			}
			cairo_set_source_rgba(cr, c.r, c.g, c.b, pass ? alpha : alpha * 0.16);
			cairo_fill(cr);
		}
	} else if (!strcmp(look, "wave")) {
		double px = x, py = y + h - 2 - (h - 4) * bar(0, count);
		cairo_move_to(cr, px, py);
		for (int i = 1; i < count; i++) {
			double nx = x + w * i / (count - 1), ny = y + h - 2 - (h - 4) * bar(i, count), mx = (px + nx) / 2;
			cairo_curve_to(cr, mx, py, mx, ny, nx, ny);
			px = nx, py = ny;
		}
		cairo_path_t *top = cairo_copy_path(cr);
		cairo_line_to(cr, x + w, y + h);
		cairo_line_to(cr, x, y + h);
		cairo_close_path(cr);
		cairo_set_source_rgba(cr, c.r, c.g, c.b, alpha * 0.3);
		cairo_fill(cr);
		cairo_append_path(cr, top);
		cairo_path_destroy(top);
		cairo_set_source_rgba(cr, c.r, c.g, c.b, alpha);
		cairo_set_line_width(cr, 2);
		cairo_stroke(cr);
	} else {
		gboolean mirror = !strcmp(look, "mirror");
		for (int i = 0; i < count; i++) {
			double v = fmax(h * bar(i, count), fmin(bw, h));
			widget_round_rect(cr, x + step * i + (step - bw) / 2, mirror ? y + (h - v) / 2 : y + h - v, bw, v, bw / 2);
		}
		cairo_fill(cr);
	}
}

// Around a round cover.
static void draw_ring(cairo_t *cr, double cx, double cy, double r, double len, Rgb c) {
	read_bars();
	int half = 30;
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_width(cr, fmax(1.5, r * G_PI / half * 0.5));
	cairo_set_source_rgba(cr, c.r, c.g, c.b, 0.95);
	for (int i = 0; i < 2 * half; i++) { // low notes at the bottom, the same on both sides
		double v = bar(i < half ? i : 2 * half - 1 - i, half), a = G_PI_2 + (i + 0.5) * G_PI / half;
		cairo_move_to(cr, cx + cos(a) * r, cy + sin(a) * r);
		cairo_line_to(cr, cx + cos(a) * (r + 0.5 + len * v), cy + sin(a) * (r + 0.5 + len * v));
	}
	cairo_stroke(cr);
}

static void note_icon(cairo_t *cr, double x, double y, double s) {
	cairo_save(cr);
	cairo_translate(cr, x, y);
	cairo_scale(cr, s / 16, s / 16);
	cairo_rectangle(cr, 5, 2.5, 1.6, 9.5);
	cairo_rectangle(cr, 12, 1.5, 1.6, 9);
	cairo_move_to(cr, 5, 2.5), cairo_line_to(cr, 13.6, 1), cairo_line_to(cr, 13.6, 4), cairo_line_to(cr, 5, 5.5), cairo_close_path(cr);
	cairo_new_sub_path(cr);
	cairo_arc(cr, 4.4, 12.2, 2.2, 0, 2 * G_PI);
	cairo_new_sub_path(cr);
	cairo_arc(cr, 11.4, 10.8, 2.2, 0, 2 * G_PI);
	cairo_fill(cr);
	cairo_restore(cr);
}

// The cover over all of a path's box, cut to the path (which is there already).
static void fill_art(Now *n, cairo_t *cr, double x, double y, double w, double h) {
	if (!S.art) {
		Rgb c = bars_color(n, FALSE);
		cairo_set_source_rgba(cr, c.r, c.g, c.b, 0.22);
		cairo_fill(cr);
		double s = fmin(w, h) * 0.4;
		cairo_set_source_rgba(cr, c.r, c.g, c.b, 0.9);
		note_icon(cr, x + (w - s) / 2, y + (h - s) / 2, s);
		return;
	}
	double aw = cairo_image_surface_get_width(S.art), ah = cairo_image_surface_get_height(S.art);
	double k = fmax(w / aw, h / ah);
	cairo_save(cr);
	cairo_clip(cr);
	cairo_translate(cr, x + (w - aw * k) / 2, y + (h - ah * k) / 2);
	cairo_scale(cr, k, k);
	cairo_set_source_surface(cr, S.art, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
	cairo_paint(cr);
	cairo_restore(cr);
}

static void add_hit(Now *n, Button b, double x, double y, double w, double h) {
	if (n->n_hits < (int)G_N_ELEMENTS(n->hits))
		n->hits[n->n_hits++] = (Hit){x, y, w, h, b};
}

static gboolean buttons_shown(Now *n) {
	return widget_option_is(n->w, "buttons", "always") || (widget_option_is(n->w, "buttons", "hover") && n->inside);
}

// Previous, play, next; `s`: the round one's radius.
static void draw_buttons(Now *n, cairo_t *cr, double cx, double cy, double s, Rgb ink, Rgb fill) {
	const MediaState *m = song();
	double gap = s * 2.35;
	for (int i = -1; i <= 1; i++) {
		Button b = i < 0 ? B_PREV : i ? B_NEXT : B_TOGGLE;
		gboolean can = i < 0 ? m->can_prev : i ? m->can_next : m->can_toggle;
		double x = cx + i * gap, k = s * (i ? 0.62 : 0.78);
		gboolean hover = n->hover == b && can;
		if (!i) {
			cairo_arc(cr, x, cy, hover ? s * 1.06 : s, 0, 2 * G_PI);
			cairo_set_source_rgb(cr, fill.r, fill.g, fill.b);
			cairo_fill(cr);
			double lum = 0.3 * fill.r + 0.59 * fill.g + 0.11 * fill.b;
			double v = lum > 0.55 ? 0.09 : 1;
			cairo_set_source_rgba(cr, v, v, v, can ? 1 : 0.4);
		} else {
			if (hover) {
				cairo_arc(cr, x, cy, s * 0.95, 0, 2 * G_PI);
				cairo_set_source_rgba(cr, ink.r, ink.g, ink.b, 0.16);
				cairo_fill(cr);
			}
			cairo_set_source_rgba(cr, ink.r, ink.g, ink.b, can ? 0.95 : 0.3);
		}
		if (!i && m->playing) {
			widget_round_rect(cr, x - k * 0.46, cy - k * 0.52, k * 0.32, k * 1.04, k * 0.08);
			widget_round_rect(cr, x + k * 0.14, cy - k * 0.52, k * 0.32, k * 1.04, k * 0.08);
		} else {
			double d = i < 0 ? -1 : 1, o = i ? 0 : k * 0.1;
			cairo_move_to(cr, x - d * k * 0.48 + o, cy - k * 0.55);
			cairo_line_to(cr, x + d * k * 0.42 + o, cy);
			cairo_line_to(cr, x - d * k * 0.48 + o, cy + k * 0.55);
			cairo_close_path(cr);
			if (i)
				cairo_rectangle(cr, d > 0 ? x + k * 0.42 : x - k * 0.6, cy - k * 0.55, k * 0.18, k * 1.1);
		}
		cairo_fill(cr);
		if (can)
			add_hit(n, b, x - s, cy - s, 2 * s, 2 * s);
	}
}

static void draw_progress(Now *n, cairo_t *cr, double x, double y, double w, Rgb ink, Rgb fill) {
	const MediaState *m = song();
	if (!m->length)
		return;
	double h = n->hover == B_SEEK ? 5 : 3, k = (double)media_position(m) / m->length;
	widget_round_rect(cr, x, y - h / 2, w, h, h / 2);
	cairo_set_source_rgba(cr, ink.r, ink.g, ink.b, 0.2);
	cairo_fill(cr);
	widget_round_rect(cr, x, y - h / 2, fmax(w * k, h), h, h / 2);
	cairo_set_source_rgb(cr, fill.r, fill.g, fill.b);
	cairo_fill(cr);
	if (m->can_seek)
		add_hit(n, B_SEEK, x, y - 7, w, 14);
}

// Title and artist; returns their height.
static double draw_names(cairo_t *cr, double x, double y, double w, double size, double align, Rgb ink, gboolean shadow) {
	const MediaState *m = song();
	const char *by = *m->artist ? m->artist : m->app;
	double second = fmax(size * 0.82, 10.5), dy = widget_text_height(size);
	double at = x + w * align;
	if (shadow) {
		cairo_set_source_rgba(cr, 0, 0, 0, 0.5);
		widget_text(cr, m->title, at + 1, y + 1.5, size, TRUE, w, align);
		widget_text(cr, by, at + 1, y + dy + 1.5, second, FALSE, w, align);
	}
	cairo_set_source_rgba(cr, ink.r, ink.g, ink.b, 1);
	widget_text(cr, m->title, at, y, size, TRUE, w, align);
	cairo_set_source_rgba(cr, ink.r, ink.g, ink.b, 0.72);
	widget_text(cr, by, at, y + dy, second, FALSE, w, align);
	return dy + widget_text_height(second);
}

// Names, visualiser, progress and buttons under each other, in the middle of a box.
static void draw_rest(Now *n, cairo_t *cr, double x, double y, double w, double h, double align, Rgb ink, gboolean bars, gboolean shadow) {
	Rgb fill = bars_color(n, shadow);
	gboolean buttons = !widget_option_is(n->w, "buttons", "never") && h > 88; // their place is kept
	gboolean progress = widget_option_on(n->w, "progress") && song()->length && h > 60;
	double size = CLAMP(h * 0.125, 13, 17), names = widget_text_height(size) + widget_text_height(fmax(size * 0.82, 10.5));
	double bh = buttons ? 34 : 0, ph = progress ? 14 : 0, left = h - names - bh - ph;
	double vh = bars && left > 16 ? fmin(left - 8, 64) : 0;
	y += (h - names - bh - ph - (vh ? vh + 8 : 0)) / 2;
	y += draw_names(cr, x, y, w, size, align, ink, shadow);
	if (vh) {
		draw_bars(n, cr, x, y + 4, w, vh, fill, 0.95);
		y += vh + 8;
	}
	if (progress) {
		draw_progress(n, cr, x, y + 7, w, ink, fill);
		y += ph;
	}
	if (buttons && buttons_shown(n))
		draw_buttons(n, cr, align ? x + w / 2 : x + 52, y + 19, 15, ink, fill);
}

// The record's middle, turning.
static void move_label(Now *n, cairo_t *cr, double cx, double cy, double l) {
	gint64 now = g_get_monotonic_time();
	if (n->turned_at && song()->playing)
		n->angle = fmod(n->angle + (now - n->turned_at) / 1e6 * 2 * G_PI * 33.3 / 60 / 2, 2 * G_PI); // half speed: calmer
	n->turned_at = now;
	cairo_save(cr);
	cairo_translate(cr, cx, cy);
	cairo_rotate(cr, n->angle);
	cairo_arc(cr, 0, 0, l, 0, 2 * G_PI);
	fill_art(n, cr, -l, -l, 2 * l, 2 * l);
	cairo_restore(cr);
	cairo_arc(cr, cx, cy, fmax(2.5, l * 0.09), 0, 2 * G_PI);
	cairo_set_source_rgb(cr, 0.07, 0.07, 0.08);
	cairo_fill(cr);
}

static void draw_record(Now *n, cairo_t *cr, double cx, double cy, double r) {
	cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
	cairo_set_source_rgb(cr, 0.07, 0.07, 0.08);
	cairo_fill(cr);
	cairo_set_line_width(cr, 0.7);
	for (double g = r * 0.56; g < r - 1; g += fmax(2.2, r * 0.045)) {
		cairo_arc(cr, cx, cy, g, 0, 2 * G_PI);
		cairo_set_source_rgba(cr, 1, 1, 1, 0.08);
		cairo_stroke(cr);
	}
	// The light stays where it is.
	for (int i = 0; i < 2; i++) {
		double a = -0.9 + i * G_PI;
		cairo_move_to(cr, cx, cy);
		cairo_arc(cr, cx, cy, r, a - 0.28, a + 0.28);
		cairo_close_path(cr);
		cairo_set_source_rgba(cr, 1, 1, 1, 0.06);
		cairo_fill(cr);
	}
	add_moving(n, (Moving){.what = M_LABEL, .x = cx, .y = cy, .w = r * 0.5});
}

static void draw_still(Now *n, cairo_t *cr, double w, double h) {
	const LnomeWidgetTheme *t = widget_theme(n->w);
	const MediaState *m = song();
	const char *style = widget_option(n->w, "style");
	gboolean bars = !widget_option_is(n->w, "visualiser", "off"), ring = widget_option_is(n->w, "visualiser", "ring");
	gboolean plain = !strcmp(style, "plain"), bar_shape = h < 100, tall = h > 0.9 * w;
	Rgb ink = {t->fg[0], t->fg[1], t->fg[2]}, white = {1, 1, 1};
	n->n_hits = n->n_moving = 0;

	if (!m->present) {
		if (!plain)
			widget_card(n->w, cr, w, h);
		Rgb c = plain ? white : ink;
		cairo_set_source_rgba(cr, c.r, c.g, c.b, 0.45);
		double s = fmin(34, h * 0.4), th = widget_text_height(13);
		if (bar_shape) {
			note_icon(cr, 24, (h - s) / 2, s);
			widget_text(cr, "Nothing is playing", 24 + s + 16, (h - th) / 2, 13, FALSE, w - s - 56, 0);
		} else {
			note_icon(cr, (w - s) / 2, h / 2 - s * 0.9, s);
			widget_text(cr, "Nothing is playing", w / 2, h / 2 + s * 0.35, 13, FALSE, w - 16, 0.5);
		}
		return;
	}

	if (!strcmp(style, "bars")) {
		widget_card(n->w, cr, w, h);
		double top = bar_shape ? 0 : widget_text_height(12) + 4;
		if (top) {
			g_autofree char *line = *m->artist ? g_strdup_printf("%s · %s", m->title, m->artist) : g_strdup(m->title);
			widget_ink(n->w, cr, 0.75);
			widget_text(cr, line, w / 2, 12, 12, FALSE, w - 32, 0.5);
		}
		draw_bars(n, cr, 16, 14 + top, w - 32, h - 28 - top, bars_color(n, FALSE), 0.95);
		if (n->inside && buttons_shown(n))
			draw_buttons(n, cr, w / 2, (h + top) / 2, fmin(22, h * 0.26), ink, bars_color(n, FALSE));
		return;
	}

	if (!strcmp(style, "cover")) {
		widget_round_rect(cr, 0, 0, w, h, 20);
		fill_art(n, cr, 0, 0, w, h);
		widget_round_rect(cr, 0, 0, w, h, 20);
		cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, h);
		cairo_pattern_add_color_stop_rgba(g, 0, 0, 0, 0, bar_shape ? 0.45 : 0.05);
		cairo_pattern_add_color_stop_rgba(g, 0.45, 0, 0, 0, bar_shape ? 0.5 : 0.18);
		cairo_pattern_add_color_stop_rgba(g, 1, 0, 0, 0, 0.78);
		cairo_set_source(cr, g);
		cairo_fill(cr);
		cairo_pattern_destroy(g);
		double size = CLAMP(h * 0.1, 13, 19), names = widget_text_height(size) + widget_text_height(fmax(size * 0.82, 10.5));
		double y = bar_shape ? (h - names) / 2 : h - names - 16;
		if (bars) {
			double vh = fmin(h * 0.4, 110);
			draw_bars(n, cr, 18, h - vh - 14, w - 36, vh, bars_color(n, TRUE), 0.4);
		}
		gboolean show = buttons_shown(n);
		double bx = bar_shape && show ? 120 : 0;
		draw_names(cr, 18, y, w - 36 - bx, size, 0, white, TRUE);
		if (show)
			draw_buttons(n, cr, bar_shape ? w - 66 : w / 2, bar_shape ? h / 2 : (h - names - 16) / 2, bar_shape ? 16 : fmin(24, h * 0.13), white, white);
		if (widget_option_on(n->w, "progress"))
			draw_progress(n, cr, 18, h - 9, w - 36, white, white);
		return;
	}

	if (plain) {
		draw_rest(n, cr, 6, 4, w - 12, h - 8, 0, white, bars, TRUE);
		return;
	}

	// A card: the cover (or the record), and the rest beside or under it.
	widget_card(n->w, cr, w, h);
	gboolean record = !strcmp(style, "record") || ring;
	double pad = bar_shape ? 10 : 16;
	double side, ax, ay;
	gboolean small = tall && h < 200;
	if (tall) {
		side = small ? h - 2 * 12 - 44 : h * 0.5;
		ax = (w - side) / 2, ay = small ? 12 : pad + 4;
	} else {
		side = h - 2 * pad;
		ax = ay = pad;
	}
	double cx = ax + side / 2, cy = ay + side / 2;
	if (record) {
		double r = ring ? side / 2 * 0.8 : side / 2;
		if (!strcmp(style, "record")) {
			draw_record(n, cr, cx, cy, r);
		} else {
			cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
			fill_art(n, cr, cx - r, cy - r, 2 * r, 2 * r);
		}
		if (ring)
			add_moving(n, (Moving){M_RING, cx, cy, r + 2.5, side / 2 * 0.2, bars_color(n, FALSE), 1});
	} else {
		widget_round_rect(cr, ax, ay, side, side, bar_shape ? 10 : 14);
		fill_art(n, cr, ax, ay, side, side);
	}
	if (small) { // no room for more than the names; the buttons come over the cover
		draw_names(cr, 12, ay + side + 5, w - 24, 13, 0.5, ink, FALSE);
		if (n->inside && !widget_option_is(n->w, "buttons", "never")) {
			if (record && !ring) { // under the buttons it stands still
				n->n_moving = 0;
				move_label(n, cr, cx, cy, side / 4);
			}
			widget_round_rect(cr, ax, ay, side, side, record ? side / 2 : 14);
			cairo_set_source_rgba(cr, 0, 0, 0, 0.5);
			cairo_fill(cr);
			draw_buttons(n, cr, cx, cy, 16, white, white);
		}
		return;
	}
	if (tall) {
		double y = ay + side + 10;
		draw_rest(n, cr, pad + 4, y, w - 2 * pad - 8, h - y - 12, 0.5, ink, bars && !ring, FALSE);
	} else if (bar_shape) {
		gboolean show = buttons_shown(n);
		double x = ax + side + 12, room = w - x - 14, bw = show ? 116 : bars && !ring ? 84 : 0;
		double names = widget_text_height(13) + widget_text_height(10.7);
		draw_names(cr, x, (h - names) / 2 - 2, room - bw, 13, 0, ink, FALSE);
		if (show)
			draw_buttons(n, cr, w - 66, h / 2, 16, ink, bars_color(n, FALSE));
		else if (bw)
			draw_bars(n, cr, w - bw - 4, 20, 72, h - 40, bars_color(n, FALSE), 0.95);
		if (widget_option_on(n->w, "progress"))
			draw_progress(n, cr, x, h - 11, room - bw, ink, bars_color(n, FALSE));
	} else {
		double x = ax + side + 16;
		draw_rest(n, cr, x, pad - 2, w - x - pad, h - 2 * pad + 4, 0, ink, bars && !ring, FALSE);
	}
}

// Everything, or only what moves over the picture of the rest (which shows how far the song is, so it's
// good for a second).
static void draw(gpointer self, cairo_t *cr, double w, double h) {
	Now *n = self;
	gint64 now = g_get_monotonic_time();
	if (!n->still || n->stale || n->still_w != w || n->still_h != h || now - n->still_at >= G_USEC_PER_SEC) {
		if (n->still && (n->still_w != w || n->still_h != h))
			g_clear_pointer(&n->still, cairo_surface_destroy);
		if (!n->still)
			n->still = cairo_surface_create_similar(cairo_get_target(cr), CAIRO_CONTENT_COLOR_ALPHA, (int)w, (int)h);
		n->still_w = w, n->still_h = h, n->still_at = now, n->stale = FALSE;
		cairo_t *s = cairo_create(n->still);
		cairo_set_operator(s, CAIRO_OPERATOR_CLEAR);
		cairo_paint(s);
		cairo_set_operator(s, CAIRO_OPERATOR_OVER);
		draw_still(n, s, w, h);
		cairo_destroy(s);
	}
	cairo_set_source_surface(cr, n->still, 0, 0);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE); // a plain copy
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	for (int i = 0; i < n->n_moving; i++) {
		const Moving *m = &n->moving[i];
		if (m->what == M_BARS)
			move_bars(n, cr, m->x, m->y, m->w, m->h, m->color, m->alpha);
		else if (m->what == M_RING)
			draw_ring(cr, m->x, m->y, m->w, m->h, m->color);
		else
			move_label(n, cr, m->x, m->y, m->w);
	}
}

// ---- the rest of a widget ---------------------------------------------------------------------------

static const Hit *hit(Now *n, double x, double y) {
	for (int i = 0; i < n->n_hits; i++) {
		const Hit *h = &n->hits[i];
		if (x >= h->x && y >= h->y && x < h->x + h->w && y < h->y + h->h)
			return h;
	}
	return NULL;
}

static void motion(gpointer self, double x, double y) {
	Now *n = self;
	gboolean inside = x >= 0;
	const Hit *h = inside ? hit(n, x, y) : NULL;
	Button b = h ? h->b : B_NONE;
	if (b != n->hover || inside != n->inside) {
		n->hover = b, n->inside = inside;
		redraw_all(n);
	}
}

static void click(gpointer self, double x, double y) {
	Now *n = self;
	const Hit *h = hit(n, x, y);
	if (!h)
		return;
	if (h->b == B_SEEK) {
		g_autofree char *c = g_strdup_printf("seek %lld", (long long)(song()->length * CLAMP((x - h->x) / h->w, 0, 1)));
		media_command(S.media, c);
	} else {
		media_command(S.media, h->b == B_PREV ? "prev" : h->b == B_NEXT ? "next" : "toggle");
	}
}

static void changed(gpointer self) {
	Now *n = self;
	follow(n);
	redraw_all(n);
}

static void seen(gpointer self, gboolean seen) {
	Now *n = self;
	n->seen = seen;
	follow(n);
}

static gpointer create(LnomeWidget *w) {
	Now *n = g_new0(Now, 1);
	n->w = w;
	n->seen = TRUE;
	if (!S.all) {
		S.all = g_ptr_array_new();
		S.media = media_new(on_media, NULL);
	}
	g_ptr_array_add(S.all, n);
	follow(n);
	return n;
}

static void destroy(gpointer self) {
	Now *n = self;
	n->seen = FALSE;
	follow(n);
	g_ptr_array_remove(S.all, n);
	g_clear_pointer(&n->still, cairo_surface_destroy);
	g_free(n);
	if (S.all->len)
		return;
	g_clear_pointer(&S.all, g_ptr_array_unref);
	g_clear_pointer(&S.media, media_free);
	g_clear_pointer(&S.art, cairo_surface_destroy);
	g_clear_pointer(&S.art_path, g_free);
}

G_MODULE_EXPORT const LnomeWidgetClass lnome_widget_class = {
	.abi = LNOME_WIDGET_ABI,
	.create = create,
	.destroy = destroy,
	.draw = draw,
	.click = click,
	.motion = motion,
	.changed = changed,
	.seen = seen,
};
