// lnome-settings: the Displays page. Talks to niri over D-Bus (org.gnome.Mutter.DisplayConfig, see
// src/dbus/mutter_display_config.rs). Nothing happens until Apply; then the new layout is tried
// out, and goes back after 15 seconds unless kept. Kept layouts are saved by niri
// (~/.config/lnome/monitors.xml, per set of connected monitors).
#include "ui.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define BUS "org.gnome.Mutter.DisplayConfig"
#define PATH "/org/gnome/Mutter/DisplayConfig"
#define KEEP_SECONDS 15
#define SNAP 120 // px: how near monitors' edges or centres line up by themselves

typedef struct {
	char *id;
	int w, h;
	double rate;
	gboolean preferred;
	double *scales;
	guint n_scales;
} Mode;

typedef struct {
	gboolean on, primary, vrr;
	int x, y; // in logical pixels
	double scale;
	guint transform; // as in Wayland: quarter turns, + 4 for mirrored
	int mode;        // index into modes
	int mirror;      // shows what this other monitor shows; -1: its own part of the desktop
} State;

typedef struct {
	char *connector, *name;
	gboolean builtin, has_vrr;
	GArray *modes; // Mode
	State now;     // as edited
	State was;     // as it really is
} Mon;

static struct {
	GDBusConnection *bus;
	guint32 serial;
	GPtrArray *mons; // Mon*
	int sel;
	gboolean filling; // widgets are being set from the state
	gboolean busy;    // a layout is being tried out

	GtkWidget *note;
	GtkWidget *content;
	GtkWidget *arrange_heading, *arrange_list, *area;
	GtkWidget *list;
	GtkWidget *pick_row, *pick;
	GtkWidget *on_row, *on;
	GtkWidget *shows_row, *shows;
	GtkWidget *primary_row, *primary;
	GtkWidget *res_row, *res;
	GtkWidget *rate_row, *rate;
	GtkWidget *scale_row, *scale;
	GtkWidget *turn_row, *turn;
	GtkWidget *vrr_row, *vrr;
	GtkWidget *light_row, *light;
	GtkWidget *bar, *bar_label, *apply;

	// Dragging in the arrangement.
	int drag;
	double drag_x, drag_y; // the monitor's position when it started
	double view_scale, view_x, view_y;

	// What the drop-downs' entries stand for.
	GArray *res_modes;  // int: any mode of that size
	GArray *rate_modes; // int
	GArray *scales;     // double
	GArray *shown;      // int: the monitor to mirror, -1: none

	// Trying a layout out.
	GtkWidget *keep_window, *keep_label;
	guint keep_timer, keep_left;
	guint light_timer;
} d;

static void refresh(void);
static void fill(void);

static Mon *mon(guint i) {
	return g_ptr_array_index(d.mons, i);
}

static Mode *mode_of(Mon *m) {
	return m->now.mode >= 0 && m->now.mode < (int)m->modes->len ? &g_array_index(m->modes, Mode, m->now.mode) : NULL;
}

// It's a part of the desktop (and not off, or another one's mirror).
static gboolean is_desk(Mon *m) {
	return m->now.on && m->now.mirror < 0;
}

// Its size on the desktop, rounded as niri does.
static void size_of(Mon *m, int *w, int *h) {
	Mode *mode = mode_of(m);
	double mw = mode ? mode->w : 1920, mh = mode ? mode->h : 1080;
	if (m->now.transform & 1) {
		double t = mw;
		mw = mh, mh = t;
	}
	*w = (int)round(mw / m->now.scale);
	*h = (int)round(mh / m->now.scale);
}

// ---- arranging ------------------------------------------------------------------------------
// Monitors must not overlap, and each must touch another, or the pointer can't get there.

static GdkRectangle rect_of(Mon *m) {
	GdkRectangle r = {m->now.x, m->now.y, 0, 0};
	size_of(m, &r.width, &r.height);
	return r;
}

static gboolean overlaps_any(GdkRectangle r, int self, guint32 placed) {
	for (guint i = 0; i < d.mons->len; i++) {
		if ((int)i == self || !(placed & (1u << i)))
			continue;
		GdkRectangle o = rect_of(mon(i));
		if (gdk_rectangle_intersect(&r, &o, NULL))
			return TRUE;
	}
	return FALSE;
}

static gboolean touches_any(GdkRectangle r, guint32 placed) {
	for (guint i = 0; i < d.mons->len; i++) {
		if (!(placed & (1u << i)))
			continue;
		GdkRectangle o = rect_of(mon(i));
		gboolean rows = r.y < o.y + o.height && o.y < r.y + r.height;
		gboolean cols = r.x < o.x + o.width && o.x < r.x + r.width;
		if ((rows && (r.x + r.width == o.x || o.x + o.width == r.x)) || (cols && (r.y + r.height == o.y || o.y + o.height == r.y)))
			return TRUE;
	}
	return FALSE;
}

// Where along another monitor's side (from `o`, `on` long) something `n` long at `p` goes.
static int along(int p, int n, int o, int on) {
	if (abs(p - o) < SNAP)
		return o;
	if (abs(p + n - o - on) < SNAP)
		return o + on - n;
	if (abs(p + n / 2 - o - on / 2) < SNAP)
		return o + on / 2 - n / 2;
	return CLAMP(p, o - n + SNAP, o + on - SNAP);
}

// Moves monitor `i` to the nearest spot touching one of the `placed` ones.
static void place(int i, guint32 placed) {
	Mon *m = mon(i);
	GdkRectangle r = rect_of(m);
	double best = INFINITY;
	int bx = r.x, by = r.y;
	for (guint j = 0; j < d.mons->len; j++) {
		if ((int)j == i || !(placed & (1u << j)))
			continue;
		GdkRectangle o = rect_of(mon(j));
		int ax = along(r.x, r.width, o.x, o.width), ay = along(r.y, r.height, o.y, o.height);
		int spots[4][2] = {{o.x - r.width, ay}, {o.x + o.width, ay}, {ax, o.y - r.height}, {ax, o.y + o.height}};
		for (int k = 0; k < 4; k++) {
			GdkRectangle at = {spots[k][0], spots[k][1], r.width, r.height};
			double dist = hypot(at.x - r.x, at.y - r.y);
			if (dist < best && !overlaps_any(at, i, placed)) {
				best = dist;
				bx = at.x, by = at.y;
			}
		}
	}
	m->now.x = bx, m->now.y = by;
}

// Puts everything in order around monitor `anchor`; `last` (or -1) is fitted to the others.
static void tidy(int anchor, int last) {
	guint n = MIN(d.mons->len, 32);
	guint32 placed = 0;
	if (anchor == last || anchor < 0 || !is_desk(mon(anchor))) {
		anchor = -1;
		for (guint i = 0; i < n && anchor < 0; i++)
			if (is_desk(mon(i)) && (int)i != last)
				anchor = (int)i;
	}
	if (anchor >= 0)
		placed |= 1u << anchor;
	for (;;) {
		int next = -1;
		gboolean fits = FALSE;
		double best = INFINITY;
		for (guint i = 0; i < n && !fits; i++) {
			if (!is_desk(mon(i)) || (placed & (1u << i)) || (int)i == last)
				continue;
			GdkRectangle r = rect_of(mon(i));
			fits = touches_any(r, placed) && !overlaps_any(r, (int)i, placed);
			GdkRectangle a = rect_of(mon(anchor));
			double dist = hypot(r.x + r.width / 2. - a.x - a.width / 2., r.y + r.height / 2. - a.y - a.height / 2.);
			if (fits || dist < best)
				next = (int)i, best = dist;
		}
		if (next < 0)
			break;
		if (!fits)
			place(next, placed);
		placed |= 1u << next;
	}
	if (last >= 0 && is_desk(mon(last)) && anchor >= 0)
		place(last, placed);

	int x0 = G_MAXINT, y0 = G_MAXINT;
	for (guint i = 0; i < n; i++)
		if (is_desk(mon(i)))
			x0 = MIN(x0, mon(i)->now.x), y0 = MIN(y0, mon(i)->now.y);
	for (guint i = 0; i < n; i++)
		if (is_desk(mon(i)))
			mon(i)->now.x -= x0, mon(i)->now.y -= y0;
}

// Monitor `i` was `old` and has another size now: what was beside and below it moves along.
static void resized(int i, GdkRectangle old) {
	GdkRectangle r = rect_of(mon(i));
	for (guint j = 0; j < d.mons->len; j++) {
		Mon *o = mon(j);
		if ((int)j == i || !is_desk(o))
			continue;
		if (o->now.x >= old.x + old.width)
			o->now.x += r.width - old.width;
		if (o->now.y >= old.y + old.height)
			o->now.y += r.height - old.height;
	}
	tidy(i, -1);
}

// ---- the arrangement ------------------------------------------------------------------------

static void fit_view(int width, int height) {
	int x0 = G_MAXINT, y0 = G_MAXINT, x1 = G_MININT, y1 = G_MININT;
	for (guint i = 0; i < d.mons->len; i++) {
		if (!is_desk(mon(i)))
			continue;
		GdkRectangle r = rect_of(mon(i));
		x0 = MIN(x0, r.x), y0 = MIN(y0, r.y);
		x1 = MAX(x1, r.x + r.width), y1 = MAX(y1, r.y + r.height);
	}
	if (x1 <= x0 || y1 <= y0) {
		d.view_scale = 0;
		return;
	}
	// Room to drag one to the other side.
	d.view_scale = MIN((width - 24.) / (x1 - x0), (height - 24.) / (y1 - y0)) * 0.85;
	d.view_x = width / 2. - (x0 + x1) / 2. * d.view_scale;
	d.view_y = height / 2. - (y0 + y1) / 2. * d.view_scale;
}

static void round_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -G_PI_2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI_2);
	cairo_arc(cr, x + r, y + h - r, r, G_PI_2, G_PI);
	cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI_2);
	cairo_close_path(cr);
}

static void draw_text(cairo_t *cr, GtkWidget *w, const char *text, double cx, double y, double width, double size) {
	PangoLayout *l = gtk_widget_create_pango_layout(w, text);
	PangoFontDescription *f = pango_font_description_copy(
		pango_context_get_font_description(gtk_widget_get_pango_context(w)));
	pango_font_description_set_size(f, (int)(pango_font_description_get_size(f) * size));
	pango_layout_set_font_description(l, f);
	pango_layout_set_width(l, (int)(width * PANGO_SCALE));
	pango_layout_set_alignment(l, PANGO_ALIGN_CENTER);
	pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
	cairo_move_to(cr, cx - width / 2, y);
	pango_cairo_show_layout(cr, l);
	pango_font_description_free(f);
	g_object_unref(l);
}

static void draw(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer _) {
	if (!d.mons)
		return;
	if (d.drag < 0)
		fit_view(width, height);
	if (d.view_scale <= 0)
		return;
	GtkStyleContext *style = gtk_widget_get_style_context(GTK_WIDGET(area));
	GdkRGBA fg, accent;
	gtk_style_context_get_color(style, &fg);
	if (!gtk_style_context_lookup_color(style, "accent_bg_color", &accent))
		gdk_rgba_parse(&accent, "#3584e4");
	for (guint n = 0; n < d.mons->len; n++) {
		// The picked one last, over the others.
		guint i = n == d.mons->len - 1 ? (guint)d.sel : n < (guint)d.sel ? n : n + 1;
		Mon *m = mon(i);
		if (!is_desk(m))
			continue;
		GdkRectangle r = rect_of(m);
		double x = d.view_x + r.x * d.view_scale + 2, y = d.view_y + r.y * d.view_scale + 2;
		double w = r.width * d.view_scale - 4, h = r.height * d.view_scale - 4;
		gboolean sel = (int)i == d.sel;
		round_rect(cr, x, y, w, h, 8);
		cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.10);
		cairo_fill_preserve(cr);
		if (sel) {
			cairo_set_source_rgba(cr, accent.red, accent.green, accent.blue, 0.25);
			cairo_fill_preserve(cr);
		}
		gdk_cairo_set_source_rgba(cr, sel ? &accent : &fg);
		cairo_set_line_width(cr, sel ? 2.5 : 1);
		if (sel)
			cairo_stroke(cr);
		else {
			cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.35);
			cairo_stroke(cr);
		}
		if (m->now.primary) { // a little top bar
			cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.6);
			round_rect(cr, x + w * 0.35, y + 6, w * 0.3, 4, 2);
			cairo_fill(cr);
		}
		gdk_cairo_set_source_rgba(cr, &fg);
		draw_text(cr, GTK_WIDGET(area), m->name, x + w / 2, y + h / 2 - 18, w - 8, 0.8);
		Mode *mode = mode_of(m);
		if (mode) {
			g_autofree char *t = g_strdup_printf("%d × %d", mode->w, mode->h);
			cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.65);
			draw_text(cr, GTK_WIDGET(area), t, x + w / 2, y + h / 2 + 3, w - 8, 0.7);
		}
	}
}

static void on_drag_begin(GtkGestureDrag *g, double x, double y, gpointer _) {
	d.drag = -1;
	if (!d.mons || d.view_scale <= 0)
		return;
	for (guint i = 0; i < d.mons->len; i++) {
		Mon *m = mon(i);
		GdkRectangle r = rect_of(m);
		double lx = (x - d.view_x) / d.view_scale, ly = (y - d.view_y) / d.view_scale;
		if (is_desk(m) && lx >= r.x && lx < r.x + r.width && ly >= r.y && ly < r.y + r.height) {
			d.drag = d.sel = (int)i;
			d.drag_x = m->now.x, d.drag_y = m->now.y;
			fill();
			return;
		}
	}
}

static void on_drag_update(GtkGestureDrag *g, double dx, double dy, gpointer _) {
	if (d.drag < 0 || hypot(dx, dy) < 4) // a click
		return;
	Mon *m = mon(d.drag);
	m->now.x = (int)(d.drag_x + dx / d.view_scale);
	m->now.y = (int)(d.drag_y + dy / d.view_scale);
	gtk_widget_queue_draw(d.area);
}

static void on_drag_end(GtkGestureDrag *g, double dx, double dy, gpointer _) {
	if (d.drag < 0)
		return;
	int i = d.drag;
	d.drag = -1;
	if (hypot(dx, dy) >= 4)
		tidy(-1, i);
	fill();
}

// ---- rows -----------------------------------------------------------------------------------

static gboolean same_state(const State *a, const State *b) {
	if (a->on != b->on)
		return FALSE;
	if (a->on && (a->mirror >= 0 || b->mirror >= 0))
		return a->mirror == b->mirror && a->mode == b->mode;
	return !a->on || (a->primary == b->primary && a->vrr == b->vrr && a->x == b->x && a->y == b->y
		&& fabs(a->scale - b->scale) < 1e-6 && a->transform == b->transform && a->mode == b->mode);
}

static void set_choices(GtkWidget *dd, GPtrArray *labels, int selected) {
	g_ptr_array_add(labels, NULL);
	GtkStringList *model = gtk_string_list_new((const char *const *)labels->pdata);
	gtk_drop_down_set_model(GTK_DROP_DOWN(dd), G_LIST_MODEL(model));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(dd), selected < 0 ? GTK_INVALID_LIST_POSITION : (guint)selected);
	g_object_unref(model);
	g_ptr_array_unref(labels);
}

static int by_rate(gconstpointer a, gconstpointer b, gpointer modes) {
	Mode *x = &g_array_index((GArray *)modes, Mode, *(const int *)a), *y = &g_array_index((GArray *)modes, Mode, *(const int *)b);
	return (x->rate < y->rate) - (x->rate > y->rate);
}

static int by_size(gconstpointer a, gconstpointer b, gpointer modes) {
	Mode *x = &g_array_index((GArray *)modes, Mode, *(const int *)a), *y = &g_array_index((GArray *)modes, Mode, *(const int *)b);
	return y->w != x->w ? y->w - x->w : y->h - x->h;
}

static const char *aspect(int w, int h) {
	double a = (double)w / h;
	static const struct {
		double a;
		const char *name;
	} known[] = {{16 / 9., "16:9"}, {16 / 10., "16:10"}, {4 / 3., "4:3"}, {5 / 4., "5:4"}, {3 / 2., "3:2"},
		{64 / 27., "21:9"}, {43 / 18., "21:9"}, {32 / 9., "32:9"}};
	for (size_t i = 0; i < G_N_ELEMENTS(known); i++)
		if (fabs(a - known[i].a) < 0.015)
			return known[i].name;
	return NULL;
}

static guint count_desks(void) {
	guint n = 0;
	for (guint i = 0; i < d.mons->len; i++)
		n += is_desk(mon(i));
	return n;
}

static char *backlight(const char *file) {
	g_autoptr(GDir) dir = g_dir_open("/sys/class/backlight", 0, NULL);
	const char *name = dir ? g_dir_read_name(dir) : NULL;
	char *text = NULL;
	if (name) {
		g_autofree char *path = g_build_filename("/sys/class/backlight", name, file, NULL);
		g_file_get_contents(path, &text, NULL, NULL);
	}
	return text;
}

// The widgets, from the picked monitor's state.
static void fill(void) {
	if (!d.mons || !d.mons->len)
		return;
	d.filling = TRUE;
	d.sel = CLAMP(d.sel, 0, (int)d.mons->len - 1);
	Mon *m = mon(d.sel);
	gboolean several = d.mons->len > 1;

	gtk_widget_set_visible(d.arrange_heading, several);
	gtk_widget_set_visible(d.arrange_list, several);
	gtk_widget_set_visible(d.pick_row, several);
	GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
	for (guint i = 0; i < d.mons->len; i++)
		g_ptr_array_add(names, g_strdup_printf("%s (%s)", mon(i)->name, mon(i)->connector));
	set_choices(d.pick, names, d.sel);

	gtk_widget_set_visible(d.on_row, several);
	gtk_switch_set_active(GTK_SWITCH(d.on), m->now.on);
	gtk_widget_set_sensitive(d.on, !is_desk(m) || count_desks() > 1);
	GPtrArray *shows = g_ptr_array_new_with_free_func(g_free);
	int own = -1, shown = 0;
	g_array_set_size(d.shown, 0);
	g_array_append_val(d.shown, own);
	g_ptr_array_add(shows, g_strdup("Its own desktop"));
	for (int i = 0; i < (int)d.mons->len; i++) {
		if (i == d.sel || !is_desk(mon(i)))
			continue;
		if (i == m->now.mirror)
			shown = (int)d.shown->len;
		g_array_append_val(d.shown, i);
		g_ptr_array_add(shows, g_strdup_printf("Same as %s", mon(i)->name));
	}
	gtk_widget_set_visible(d.shows_row, m->now.on && d.shown->len > 1);
	set_choices(d.shows, shows, shown);
	gtk_widget_set_visible(d.primary_row, several && is_desk(m));
	gtk_switch_set_active(GTK_SWITCH(d.primary), m->now.primary);
	gtk_widget_set_sensitive(d.primary, !m->now.primary);

	Mode *cur = mode_of(m);
	gboolean usable = m->now.on && cur;
	gtk_widget_set_visible(d.res_row, usable);
	gtk_widget_set_visible(d.rate_row, usable);
	gtk_widget_set_visible(d.scale_row, usable && is_desk(m));
	gtk_widget_set_visible(d.turn_row, usable && is_desk(m));
	gtk_widget_set_visible(d.vrr_row, usable && m->has_vrr);
	g_autofree char *light = backlight("brightness"), *max = backlight("max_brightness");
	gtk_widget_set_visible(d.light_row, m->now.on && m->builtin && light && max);

	if (usable) {
		g_array_set_size(d.res_modes, 0);
		g_array_set_size(d.rate_modes, 0);
		for (int i = 0; i < (int)m->modes->len; i++) {
			Mode *x = &g_array_index(m->modes, Mode, i);
			gboolean seen = FALSE;
			for (guint k = 0; k < d.res_modes->len && !seen; k++) {
				Mode *y = &g_array_index(m->modes, Mode, g_array_index(d.res_modes, int, k));
				seen = x->w == y->w && x->h == y->h;
			}
			if (!seen)
				g_array_append_val(d.res_modes, i);
			if (x->w == cur->w && x->h == cur->h)
				g_array_append_val(d.rate_modes, i);
		}
		g_array_sort_with_data(d.res_modes, by_size, m->modes);
		g_array_sort_with_data(d.rate_modes, by_rate, m->modes);

		GPtrArray *labels = g_ptr_array_new_with_free_func(g_free);
		int sel = -1;
		for (guint k = 0; k < d.res_modes->len; k++) {
			Mode *x = &g_array_index(m->modes, Mode, g_array_index(d.res_modes, int, k));
			const char *a = aspect(x->w, x->h);
			g_ptr_array_add(labels, a ? g_strdup_printf("%d × %d (%s)", x->w, x->h, a) : g_strdup_printf("%d × %d", x->w, x->h));
			if (x->w == cur->w && x->h == cur->h)
				sel = (int)k;
		}
		set_choices(d.res, labels, sel);

		labels = g_ptr_array_new_with_free_func(g_free);
		sel = -1;
		for (guint k = 0; k < d.rate_modes->len; k++) {
			int i = g_array_index(d.rate_modes, int, k);
			g_ptr_array_add(labels, g_strdup_printf("%.2f Hz", g_array_index(m->modes, Mode, i).rate));
			if (i == m->now.mode)
				sel = (int)k;
		}
		set_choices(d.rate, labels, sel);

		g_array_set_size(d.scales, 0);
		labels = g_ptr_array_new_with_free_func(g_free);
		sel = -1;
		for (guint k = 0; k < cur->n_scales; k++) {
			double s = cur->scales[k];
			if (sel < 0 && s > m->now.scale + 1e-3) { // an odd one set by hand
				sel = (int)d.scales->len;
				g_array_append_val(d.scales, m->now.scale);
			}
			if (fabs(s - m->now.scale) < 1e-3)
				sel = (int)d.scales->len;
			g_array_append_val(d.scales, s);
		}
		if (sel < 0) {
			sel = (int)d.scales->len;
			g_array_append_val(d.scales, m->now.scale);
		}
		for (guint k = 0; k < d.scales->len; k++)
			g_ptr_array_add(labels, g_strdup_printf("%d %%", (int)round(g_array_index(d.scales, double, k) * 100)));
		set_choices(d.scale, labels, sel);

		gtk_drop_down_set_selected(GTK_DROP_DOWN(d.turn), m->now.transform & 3);
		gtk_switch_set_active(GTK_SWITCH(d.vrr), m->now.vrr);
	}
	if (light && max && atof(max) > 0)
		gtk_range_set_value(GTK_RANGE(d.light), 100 * atof(light) / atof(max));

	gboolean edited = FALSE;
	for (guint i = 0; i < d.mons->len; i++)
		edited |= !same_state(&mon(i)->now, &mon(i)->was);
	gtk_revealer_set_reveal_child(GTK_REVEALER(d.bar), edited && !d.busy);
	if (!edited)
		gtk_label_set_text(GTK_LABEL(d.bar_label), "Not applied yet");
	gtk_widget_queue_draw(d.area);
	d.filling = FALSE;
}

static gboolean fill_idle(gpointer _) {
	fill();
	return G_SOURCE_REMOVE;
}

// Changing a drop-down's model from inside its own signal upsets it.
static void fill_later(void) {
	g_idle_add(fill_idle, NULL);
}

static gboolean editable(void) {
	return !d.filling && d.mons && d.sel < (int)d.mons->len;
}

static void on_pick(GObject *dd, GParamSpec *ps, gpointer _) {
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (!editable() || i >= d.mons->len)
		return;
	d.sel = (int)i;
	fill_later();
}

// The picked monitor joins the desktop, to the right of the rest.
static void to_desktop(int i) {
	int right = 0;
	for (guint k = 0; k < d.mons->len; k++) {
		GdkRectangle r = rect_of(mon(k));
		if ((int)k != i && is_desk(mon(k)))
			right = MAX(right, r.x + r.width);
	}
	Mon *m = mon(i);
	m->now.mirror = -1;
	m->now.x = right, m->now.y = 0;
	tidy(-1, i);
}

// Monitor `i` isn't a part of the desktop any more: `to` (or -1) shows what its mirrors did.
static void left_desktop(int i, int to) {
	for (guint k = 0; k < d.mons->len; k++) {
		if (!mon(k)->now.on || mon(k)->now.mirror != i || (int)k == i)
			continue;
		if (to >= 0)
			mon(k)->now.mirror = to;
		else
			to_desktop((int)k);
	}
	if (mon(i)->now.primary) {
		mon(i)->now.primary = FALSE;
		for (guint k = 0; k < d.mons->len; k++)
			if (to >= 0 ? (int)k == to : is_desk(mon(k))) {
				mon(k)->now.primary = TRUE;
				break;
			}
	}
	tidy(-1, -1);
}

static void on_use(GObject *sw, GParamSpec *ps, gpointer _) {
	if (!editable())
		return;
	Mon *m = mon(d.sel);
	gboolean on = gtk_switch_get_active(GTK_SWITCH(sw)), was_desk = is_desk(m);
	if (on == m->now.on || (was_desk && count_desks() < 2))
		return;
	m->now.on = on;
	if (on)
		to_desktop(d.sel);
	else if (was_desk)
		left_desktop(d.sel, -1);
	fill_later();
}

static void on_shows(GObject *dd, GParamSpec *ps, gpointer _) {
	guint k = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (!editable() || k >= d.shown->len)
		return;
	Mon *m = mon(d.sel);
	int to = g_array_index(d.shown, int, k);
	if (to == m->now.mirror)
		return;
	gboolean was_desk = is_desk(m);
	m->now.mirror = to;
	if (to < 0)
		to_desktop(d.sel);
	else if (was_desk)
		left_desktop(d.sel, to);
	fill_later();
}

static void on_primary(GObject *sw, GParamSpec *ps, gpointer _) {
	if (!editable() || !gtk_switch_get_active(GTK_SWITCH(sw)))
		return;
	for (guint i = 0; i < d.mons->len; i++)
		mon(i)->now.primary = (int)i == d.sel;
	fill_later();
}

static void set_mode(Mon *m, int i) {
	GdkRectangle old = rect_of(m);
	m->now.mode = i;
	// The nearest scale the new mode can do.
	Mode *mode = mode_of(m);
	double best = m->now.scale, dist = INFINITY;
	for (guint k = 0; k < mode->n_scales; k++)
		if (fabs(mode->scales[k] - m->now.scale) < dist) {
			dist = fabs(mode->scales[k] - m->now.scale);
			best = mode->scales[k];
		}
	m->now.scale = best;
	resized(d.sel, old);
	fill_later();
}

static void on_res(GObject *dd, GParamSpec *ps, gpointer _) {
	guint k = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (!editable() || k >= d.res_modes->len)
		return;
	Mon *m = mon(d.sel);
	Mode *want = &g_array_index(m->modes, Mode, g_array_index(d.res_modes, int, k)), *cur = mode_of(m);
	if (!cur || (want->w == cur->w && want->h == cur->h))
		return;
	int best = -1;
	for (int i = 0; i < (int)m->modes->len; i++) {
		Mode *x = &g_array_index(m->modes, Mode, i);
		if (x->w == want->w && x->h == want->h
			&& (best < 0 || fabs(x->rate - cur->rate) < fabs(g_array_index(m->modes, Mode, best).rate - cur->rate)))
			best = i;
	}
	set_mode(m, best);
}

static void on_rate(GObject *dd, GParamSpec *ps, gpointer _) {
	guint k = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (!editable() || k >= d.rate_modes->len)
		return;
	int i = g_array_index(d.rate_modes, int, k);
	if (i != mon(d.sel)->now.mode)
		set_mode(mon(d.sel), i);
}

static void on_scale(GObject *dd, GParamSpec *ps, gpointer _) {
	guint k = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (!editable() || k >= d.scales->len)
		return;
	Mon *m = mon(d.sel);
	GdkRectangle old = rect_of(m);
	m->now.scale = g_array_index(d.scales, double, k);
	resized(d.sel, old);
	fill_later();
}

static void on_turn(GObject *dd, GParamSpec *ps, gpointer _) {
	guint k = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (!editable() || k > 3)
		return;
	Mon *m = mon(d.sel);
	GdkRectangle old = rect_of(m);
	m->now.transform = (m->now.transform & 4) | k;
	resized(d.sel, old);
	fill_later();
}

static void on_vrr(GObject *sw, GParamSpec *ps, gpointer _) {
	if (!editable())
		return;
	mon(d.sel)->now.vrr = gtk_switch_get_active(GTK_SWITCH(sw));
	fill_later();
}

static gboolean set_light(gpointer _) {
	d.light_timer = 0;
	g_autofree char *arg = g_strdup_printf("%d%%", (int)round(gtk_range_get_value(GTK_RANGE(d.light))));
	const char *argv[] = {"brightnessctl", "-q", "set", arg, NULL};
	spawn_detached(argv);
	return G_SOURCE_REMOVE;
}

static void on_light(GtkRange *range, gpointer _) {
	if (!d.filling && !d.light_timer)
		d.light_timer = g_timeout_add(60, set_light, NULL);
}

// ---- niri -----------------------------------------------------------------------------------

static void mode_clear(gpointer p) {
	Mode *m = p;
	g_free(m->id);
	g_free(m->scales);
}

static void mon_free(gpointer p) {
	Mon *m = p;
	g_free(m->connector);
	g_free(m->name);
	g_array_unref(m->modes);
	g_free(m);
}

static void read_state(GVariant *reply) {
	g_autofree char *picked = d.mons && d.sel < (int)d.mons->len ? g_strdup(mon(d.sel)->connector) : NULL;
	g_clear_pointer(&d.mons, g_ptr_array_unref);
	d.mons = g_ptr_array_new_with_free_func(mon_free);
	g_autoptr(GVariant) monitors = NULL, logical = NULL;
	g_variant_get(reply, "(u@a((ssss)a(siiddada{sv})a{sv})@a(iiduba(ssss)a{sv})a{sv})", &d.serial, &monitors, &logical, NULL);

	for (gsize i = 0; i < g_variant_n_children(monitors) && i < 32; i++) {
		g_autoptr(GVariant) names = NULL, modes = NULL, props = NULL, v = g_variant_get_child_value(monitors, i);
		g_variant_get(v, "(@(ssss)@a(siiddada{sv})@a{sv})", &names, &modes, &props);
		Mon *m = g_new0(Mon, 1);
		const char *make, *model;
		g_variant_get(names, "(s&s&s&s)", &m->connector, &make, &model, NULL);
		if (!g_variant_lookup(props, "display-name", "s", &m->name) || !*m->name) {
			g_free(m->name);
			m->name = g_strdup_printf("%s %s", make, model);
		}
		g_variant_lookup(props, "is-builtin", "b", &m->builtin);
		m->has_vrr = g_variant_lookup(props, "lnome-vrr", "b", &m->now.vrr);
		m->now.mode = -1;
		m->now.mirror = -1;
		m->now.scale = 1;
		m->modes = g_array_new(FALSE, TRUE, sizeof(Mode));
		g_array_set_clear_func(m->modes, mode_clear);
		int preferred = 0;
		for (gsize k = 0; k < g_variant_n_children(modes); k++) {
			g_autoptr(GVariant) scales = NULL, mprops = NULL, mv = g_variant_get_child_value(modes, k);
			Mode mode = {0};
			g_variant_get(mv, "(siidd@ad@a{sv})", &mode.id, &mode.w, &mode.h, &mode.rate, NULL, &scales, &mprops);
			gsize n;
			const double *s = g_variant_get_fixed_array(scales, &n, sizeof(double));
			mode.scales = g_memdup2(s, n * sizeof(double));
			mode.n_scales = (guint)n;
			gboolean current = FALSE;
			g_variant_lookup(mprops, "is-current", "b", &current);
			g_variant_lookup(mprops, "is-preferred", "b", &mode.preferred);
			if (current)
				m->now.mode = (int)k;
			if (mode.preferred)
				preferred = (int)k;
			g_array_append_val(m->modes, mode);
		}
		if (m->now.mode < 0 && m->modes->len)
			m->now.mode = preferred;
		g_ptr_array_add(d.mons, m);
	}
	for (gsize i = 0; i < g_variant_n_children(logical); i++) {
		g_autoptr(GVariant) v = g_variant_get_child_value(logical, i), list = NULL;
		State s = {.on = TRUE, .mirror = -1};
		int source = -1;
		g_variant_get(v, "(iidub@a(ssss)a{sv})", &s.x, &s.y, &s.scale, &s.transform, &s.primary, &list, NULL);
		for (gsize k = 0; k < g_variant_n_children(list); k++) {
			g_autoptr(GVariant) names = g_variant_get_child_value(list, k);
			const char *connector;
			g_variant_get(names, "(&s&s&s&s)", &connector, NULL, NULL, NULL);
			for (guint j = 0; j < d.mons->len; j++) {
				Mon *m = mon(j);
				if (strcmp(m->connector, connector))
					continue;
				s.mode = m->now.mode;
				s.vrr = m->now.vrr;
				// The first one is the desktop, the others are its mirrors.
				s.mirror = source;
				s.primary &= source < 0;
				m->now = s;
				if (source < 0)
					source = (int)j;
				break;
			}
		}
	}
	d.sel = 0;
	for (guint i = 0; i < d.mons->len; i++) {
		mon(i)->was = mon(i)->now;
		if (picked ? !strcmp(mon(i)->connector, picked) : mon(i)->now.primary)
			d.sel = (int)i;
	}
}

static void on_state(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	if (d.busy)
		return;
	if (v) {
		read_state(v);
	} else {
		g_autofree char *t = g_strdup_printf("Can't reach the display settings: %s", err->message);
		gtk_label_set_text(GTK_LABEL(d.note), t);
	}
	gboolean ok = v && d.mons->len > 0;
	if (v && !ok)
		gtk_label_set_text(GTK_LABEL(d.note), "No displays found.");
	gtk_widget_set_visible(d.note, !ok);
	gtk_widget_set_visible(d.content, ok);
	fill();
}

static void refresh(void) {
	if (!d.bus || d.busy)
		return;
	g_dbus_connection_call(d.bus, BUS, PATH, BUS, "GetCurrentState", NULL,
		G_VARIANT_TYPE("(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})"), G_DBUS_CALL_FLAGS_NONE, -1, NULL,
		on_state, NULL);
}

static gboolean refresh_once(gpointer _) {
	refresh();
	return G_SOURCE_REMOVE;
}

static void on_monitors_changed(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *signal, GVariant *params, gpointer _) {
	refresh();
}

static void add_monitor(GVariantBuilder *b, Mon *m, State *s) {
	g_variant_builder_open(b, G_VARIANT_TYPE("(ssa{sv})"));
	g_variant_builder_add(b, "s", m->connector);
	g_variant_builder_add(b, "s", g_array_index(m->modes, Mode, s->mode).id);
	g_variant_builder_open(b, G_VARIANT_TYPE("a{sv}"));
	if (m->has_vrr)
		g_variant_builder_add(b, "{sv}", "lnome-vrr", g_variant_new_boolean(s->vrr));
	g_variant_builder_close(b);
	g_variant_builder_close(b);
}

// `was`: as it was before, rather than as edited.
static void apply(guint32 method, gboolean was, GAsyncReadyCallback done) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiduba(ssa{sv}))"));
	for (guint i = 0; i < d.mons->len; i++) {
		Mon *m = mon(i);
		State *s = was ? &m->was : &m->now;
		if (!s->on || s->mode < 0 || s->mirror >= 0)
			continue;
		g_variant_builder_open(&b, G_VARIANT_TYPE("(iiduba(ssa{sv}))"));
		g_variant_builder_add(&b, "i", s->x);
		g_variant_builder_add(&b, "i", s->y);
		g_variant_builder_add(&b, "d", s->scale);
		g_variant_builder_add(&b, "u", s->transform);
		g_variant_builder_add(&b, "b", s->primary);
		g_variant_builder_open(&b, G_VARIANT_TYPE("a(ssa{sv})"));
		add_monitor(&b, m, s);
		for (guint k = 0; k < d.mons->len; k++) {
			State *o = was ? &mon(k)->was : &mon(k)->now;
			if (o->on && o->mode >= 0 && o->mirror == (int)i)
				add_monitor(&b, mon(k), o);
		}
		g_variant_builder_close(&b);
		g_variant_builder_close(&b);
	}
	GVariant *args = g_variant_new("(uu@a(iiduba(ssa{sv}))@a{sv})", d.serial, method, g_variant_builder_end(&b),
		g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0));
	g_dbus_connection_call(d.bus, BUS, PATH, BUS, "ApplyMonitorsConfig", args, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, done,
		NULL);
}

static void on_settled(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	if (!v)
		g_warning("displays: %s", err->message);
	d.busy = FALSE;
	g_timeout_add(500, refresh_once, NULL); // once niri has done it
}

static void keep_or_not(gboolean keep) {
	if (!d.keep_window)
		return;
	g_clear_handle_id(&d.keep_timer, g_source_remove);
	GtkWidget *w = d.keep_window;
	d.keep_window = NULL;
	gtk_window_destroy(GTK_WINDOW(w));
	apply(keep ? 2 : 1, !keep, on_settled);
}

static void on_keep(GtkButton *b, gpointer keep) {
	keep_or_not(GPOINTER_TO_INT(keep));
}

static gboolean on_keep_close(GtkWindow *w, gpointer _) {
	keep_or_not(FALSE);
	return TRUE;
}

static void keep_text(void) {
	g_autofree char *t = g_strdup_printf("Otherwise the displays go back to how they were in %u second%s.", d.keep_left,
		d.keep_left == 1 ? "" : "s");
	gtk_label_set_text(GTK_LABEL(d.keep_label), t);
}

static gboolean keep_tick(gpointer _) {
	if (--d.keep_left == 0) {
		d.keep_timer = 0;
		keep_or_not(FALSE);
		return G_SOURCE_REMOVE;
	}
	keep_text();
	return G_SOURCE_CONTINUE;
}

static void ask_to_keep(void) {
	GtkWidget *w = d.keep_window = gtk_window_new();
	gtk_window_set_title(GTK_WINDOW(w), "Keep These Display Settings?");
	gtk_window_set_transient_for(GTK_WINDOW(w), ui_window());
	gtk_window_set_modal(GTK_WINDOW(w), TRUE);
	gtk_window_set_resizable(GTK_WINDOW(w), FALSE);
	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
	gtk_widget_set_margin_start(v, 24), gtk_widget_set_margin_end(v, 24);
	gtk_widget_set_margin_top(v, 24), gtk_widget_set_margin_bottom(v, 24);
	d.keep_label = gtk_label_new(NULL);
	d.keep_left = KEEP_SECONDS;
	keep_text();
	gtk_box_append(GTK_BOX(v), d.keep_label);
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_halign(h, GTK_ALIGN_END);
	GtkWidget *back = gtk_button_new_with_label("Go Back");
	g_signal_connect(back, "clicked", G_CALLBACK(on_keep), GINT_TO_POINTER(FALSE));
	GtkWidget *keep = gtk_button_new_with_label("Keep");
	gtk_widget_add_css_class(keep, "suggested-action");
	g_signal_connect(keep, "clicked", G_CALLBACK(on_keep), GINT_TO_POINTER(TRUE));
	gtk_box_append(GTK_BOX(h), back);
	gtk_box_append(GTK_BOX(h), keep);
	gtk_box_append(GTK_BOX(v), h);
	gtk_window_set_child(GTK_WINDOW(w), v);
	g_signal_connect(w, "close-request", G_CALLBACK(on_keep_close), NULL);
	gtk_window_set_focus(GTK_WINDOW(w), back); // Enter on a screen you can't see mustn't keep it
	gtk_window_present(GTK_WINDOW(w));
	d.keep_timer = g_timeout_add_seconds(1, keep_tick, NULL);
}

static void on_tried(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	if (!v) {
		d.busy = FALSE;
		g_dbus_error_strip_remote_error(err);
		gtk_label_set_text(GTK_LABEL(d.bar_label), err->message);
		fill();
		return;
	}
	ask_to_keep();
}

static void on_apply(GtkButton *b, gpointer _) {
	if (d.busy || !d.mons)
		return;
	d.busy = TRUE;
	gtk_revealer_set_reveal_child(GTK_REVEALER(d.bar), FALSE);
	apply(1, FALSE, on_tried);
}

static void on_reset(GtkButton *b, gpointer _) {
	for (guint i = 0; d.mons && i < d.mons->len; i++)
		mon(i)->now = mon(i)->was;
	fill();
}

// ---- the page -------------------------------------------------------------------------------

static gboolean no_edits(void) {
	for (guint i = 0; d.mons && i < d.mons->len; i++)
		if (!same_state(&mon(i)->now, &mon(i)->was))
			return FALSE;
	return TRUE;
}

static void on_page_map(GtkWidget *w, gpointer _) {
	if (no_edits())
		refresh();
}

static GtkWidget *drop_down(GCallback cb) {
	const char *const none[] = {NULL};
	GtkWidget *dd = gtk_drop_down_new_from_strings(none);
	g_signal_connect(dd, "notify::selected", cb, NULL);
	return dd;
}

static GtkWidget *toggle(GCallback cb) {
	GtkWidget *sw = gtk_switch_new();
	g_signal_connect(sw, "notify::active", cb, NULL);
	return sw;
}

static GtkWidget *row(const char *title, const char *subtitle, GtkWidget *control) {
	GtkWidget *r = make_row(title, subtitle, control);
	gtk_list_box_append(GTK_LIST_BOX(d.list), r);
	return r;
}

GtkWidget *displays_page(void) {
	d.drag = -1;
	d.res_modes = g_array_new(FALSE, FALSE, sizeof(int));
	d.rate_modes = g_array_new(FALSE, FALSE, sizeof(int));
	d.scales = g_array_new(FALSE, FALSE, sizeof(double));
	d.shown = g_array_new(FALSE, FALSE, sizeof(int));

	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);
	gtk_widget_set_vexpand(scroll, TRUE);
	d.note = gtk_label_new("Looking for displays…");
	gtk_label_set_wrap(GTK_LABEL(d.note), TRUE);
	gtk_widget_add_css_class(d.note, "dim-label");
	gtk_widget_set_margin_top(d.note, 24);
	gtk_box_append(GTK_BOX(column), d.note);
	d.content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_visible(d.content, FALSE);
	gtk_box_append(GTK_BOX(column), d.content);

	d.arrange_heading = add_heading(d.content, "Arrangement");
	d.arrange_list = new_list();
	gtk_box_append(GTK_BOX(d.content), d.arrange_list);
	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	d.area = gtk_drawing_area_new();
	gtk_widget_set_size_request(d.area, -1, 220);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(d.area), draw, NULL, NULL);
	GtkGesture *drag = gtk_gesture_drag_new();
	g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), NULL);
	g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), NULL);
	g_signal_connect(drag, "drag-end", G_CALLBACK(on_drag_end), NULL);
	gtk_widget_add_controller(d.area, GTK_EVENT_CONTROLLER(drag));
	gtk_box_append(GTK_BOX(v), d.area);
	GtkWidget *hint = gtk_label_new("Drag the displays to match how they stand on your desk");
	gtk_widget_add_css_class(hint, "subtitle");
	gtk_box_append(GTK_BOX(v), hint);
	GtkWidget *area_row = gtk_list_box_row_new();
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(area_row), FALSE);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(area_row), v);
	gtk_list_box_append(GTK_LIST_BOX(d.arrange_list), area_row);

	add_heading(d.content, "Display");
	d.list = new_list();
	gtk_box_append(GTK_BOX(d.content), d.list);
	d.pick_row = row("Display", "Which one the settings below are for", d.pick = drop_down(G_CALLBACK(on_pick)));
	d.on_row = row("Use this display", NULL, d.on = toggle(G_CALLBACK(on_use)));
	d.shows_row = row("Shows", "A desktop of its own, or the same picture as another display", d.shows = drop_down(G_CALLBACK(on_shows)));
	d.primary_row = row("Main display", "Has the top bar and the dock", d.primary = toggle(G_CALLBACK(on_primary)));
	d.res_row = row("Resolution", NULL, d.res = drop_down(G_CALLBACK(on_res)));
	d.rate_row = row("Refresh rate", NULL, d.rate = drop_down(G_CALLBACK(on_rate)));
	d.scale_row = row("Scale", "Makes everything on it bigger", d.scale = drop_down(G_CALLBACK(on_scale)));
	const char *const turns[] = {"Landscape", "Portrait", "Upside down", "Portrait (the other way)", NULL};
	d.turn = gtk_drop_down_new_from_strings(turns);
	g_signal_connect(d.turn, "notify::selected", G_CALLBACK(on_turn), NULL);
	d.turn_row = row("Orientation", NULL, d.turn);
	d.vrr_row = row("Variable refresh rate", "Draws when there's something new: smoother games", d.vrr = toggle(G_CALLBACK(on_vrr)));
	d.light = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 1, 100, 1);
	gtk_widget_set_size_request(d.light, 220, -1);
	g_signal_connect(d.light, "value-changed", G_CALLBACK(on_light), NULL);
	d.light_row = row("Brightness", NULL, d.light);

	d.bar = gtk_revealer_new();
	gtk_revealer_set_transition_type(GTK_REVEALER(d.bar), GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_add_css_class(h, "lnome-applybar");
	d.bar_label = gtk_label_new("Not applied yet");
	gtk_label_set_xalign(GTK_LABEL(d.bar_label), 0);
	gtk_label_set_wrap(GTK_LABEL(d.bar_label), TRUE);
	gtk_widget_set_hexpand(d.bar_label, TRUE);
	gtk_box_append(GTK_BOX(h), d.bar_label);
	GtkWidget *reset = gtk_button_new_with_label("Reset");
	g_signal_connect(reset, "clicked", G_CALLBACK(on_reset), NULL);
	gtk_box_append(GTK_BOX(h), reset);
	d.apply = gtk_button_new_with_label("Apply");
	gtk_widget_add_css_class(d.apply, "suggested-action");
	g_signal_connect(d.apply, "clicked", G_CALLBACK(on_apply), NULL);
	gtk_box_append(GTK_BOX(h), d.apply);
	gtk_revealer_set_child(GTK_REVEALER(d.bar), h);

	options_into(column, "nightlight");

	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(page), scroll);
	gtk_box_append(GTK_BOX(page), d.bar);

	d.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	if (d.bus) {
		g_dbus_connection_signal_subscribe(d.bus, BUS, BUS, "MonitorsChanged", PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
			on_monitors_changed, NULL, NULL);
		refresh();
	}
	g_signal_connect(page, "map", G_CALLBACK(on_page_map), NULL);
	return page;
}
