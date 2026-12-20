// lnome-widgets: shows the widgets on the desktop. lnome-shell runs it only while there are any.
//
//   - Each widget is one small layer-shell surface, over the wallpaper and under the windows; there is
//     no screen-sized one, so what's between the widgets costs nothing and clicks go through.
//   - Widgets are shared libraries (widget.h). This program gives them a place, a cairo canvas, input,
//     their options and the theme.
//   - They sit on a grid. Dragging one shows the grid and where it will land.
//   - A widget that nobody can see (windows over it, the screen off or locked) isn't drawn, and is told.
//
//   lnome-widgets [--output NAME]
#define _GNU_SOURCE // memfd_create
#include "widget.h"
#include "../lnome-common/theme.h"
#include "../lnome-common/widgets.h"
#include "cursor-shape-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

#include <errno.h>
#include <glib-unix.h>
#include <linux/input-event-codes.h>
#include <locale.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

// The grid, in logical pixels.
#define CELL 76
#define GAP 12
#define LEFT 24
#define TOP 50 // under the top bar
#define EDGE 12

typedef struct {
	struct wl_buffer *wl;
	guint8 *data;
	size_t size;
	int w, h;
	gboolean busy;
} Buffer;

typedef struct {
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer;
	Buffer bufs[2];
	int w, h; // logical
	gboolean configured;
} Surface;

struct LnomeWidget {
	char *name; // its group
	LnomeWidgetKind *kind;
	const LnomeWidgetClass *class;
	gpointer self;
	GHashTable *values; // option → what's set
	char *size;
	int col, row, cols, rows;
	int file_col, file_row; // as written; it may be elsewhere for want of room
	Surface s;
	gboolean dirty;
	guint draw_id; // an idle that draws
	int fps;
	gint64 drawn_at;
	struct wl_callback *frame;
	gint64 frame_at;
	gboolean seen;
	double alpha; // less while it's dragged
};

typedef struct {
	struct wl_output *wl;
	guint name_id;
	char *name;
	int scale;  // for buffers: a whole number, at least the real one
	int lw, lh; // logical pixels
} Output;

static struct {
	GMainLoop *loop;
	struct wl_display *dpy;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct zwlr_layer_shell_v1 *shell;
	struct zxdg_output_manager_v1 *xdg_outputs;
	struct wl_seat *seat;
	struct wl_pointer *pointer;
	struct wp_cursor_shape_manager_v1 *shapes;
	struct wp_cursor_shape_device_v1 *shape;
	GPtrArray *outputs; // Output*
	const char *want_output;
	Output *out;
	GPtrArray *widgets; // LnomeWidget*
	LnomeWidgetTheme theme;
	guint reload_id;

	// The pointer, and what's dragged.
	LnomeWidget *over, *pressed;
	double x, y, px, py;
	gboolean dragging;
	Surface grid, ghost;
	int to_col, to_row;
	gboolean grid_dirty; // both of its buffers were in use
	double gx, gy; // the ghost's place
} A;

static void draw_widget(LnomeWidget *w);
static void draw_now(LnomeWidget *w);
static void schedule_reload(void);
static void draw_grid(void);

// ---- surfaces ---------------------------------------------------------------------------------

static void on_release(void *data, struct wl_buffer *b) {
	((Buffer *)data)->busy = FALSE;
	if (A.grid_dirty)
		draw_grid();
}
static const struct wl_buffer_listener buffer_listener = {on_release};

static void buffer_clear(Buffer *b) {
	if (b->wl)
		wl_buffer_destroy(b->wl);
	if (b->data)
		munmap(b->data, b->size);
	memset(b, 0, sizeof *b);
}

static Buffer *get_buffer(Surface *s, int w, int h) {
	for (int i = 0; i < 2; i++) {
		Buffer *b = &s->bufs[i];
		if (b->busy)
			continue;
		if (b->wl && (b->w != w || b->h != h))
			buffer_clear(b);
		if (!b->wl) {
			size_t size = (size_t)w * h * 4;
			int fd = memfd_create("lnome-widgets", MFD_CLOEXEC);
			if (fd < 0)
				return NULL;
			void *data = ftruncate(fd, (off_t)size) ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			if (data == MAP_FAILED) {
				close(fd);
				return NULL;
			}
			struct wl_shm_pool *pool = wl_shm_create_pool(A.shm, fd, (int32_t)size);
			b->wl = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
			wl_shm_pool_destroy(pool);
			close(fd);
			wl_buffer_add_listener(b->wl, &buffer_listener, b);
			b->data = data, b->size = size, b->w = w, b->h = h;
		}
		return b;
	}
	return NULL; // niri has both: on the next frame
}

static void surface_clear(Surface *s) {
	if (s->layer)
		zwlr_layer_surface_v1_destroy(s->layer);
	if (s->surface)
		wl_surface_destroy(s->surface);
	buffer_clear(&s->bufs[0]);
	buffer_clear(&s->bufs[1]);
	memset(s, 0, sizeof *s);
}

static void surface_make(Surface *s, const struct zwlr_layer_surface_v1_listener *listener, void *data, int x, int y, int w, int h) {
	s->surface = wl_compositor_create_surface(A.compositor);
	s->layer = zwlr_layer_shell_v1_get_layer_surface(A.shell, s->surface, A.out->wl, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, "lnome-widget");
	zwlr_layer_surface_v1_add_listener(s->layer, listener, data);
	zwlr_layer_surface_v1_set_anchor(s->layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
	zwlr_layer_surface_v1_set_exclusive_zone(s->layer, -1); // places are the screen's, bar or no bar
	zwlr_layer_surface_v1_set_margin(s->layer, y, 0, 0, x);
	zwlr_layer_surface_v1_set_size(s->layer, (uint32_t)w, (uint32_t)h);
	s->w = w, s->h = h;
	wl_surface_commit(s->surface);
}

static void no_input(Surface *s) {
	struct wl_region *r = wl_compositor_create_region(A.compositor);
	wl_surface_set_input_region(s->surface, r);
	wl_region_destroy(r);
}

// ---- the grid ---------------------------------------------------------------------------------

static int span(int cells) {
	return cells * CELL + (cells - 1) * GAP;
}

static int col_x(int c) {
	return LEFT + c * (CELL + GAP);
}

static int row_y(int r) {
	return TOP + r * (CELL + GAP);
}

static int grid_cols(void) {
	return MAX(1, (A.out->lw - LEFT - EDGE + GAP) / (CELL + GAP));
}

static int grid_rows(void) {
	return MAX(1, (A.out->lh - TOP - EDGE + GAP) / (CELL + GAP));
}

static gboolean is_free(const LnomeWidget *me, int c, int r) {
	if (c < 0 || r < 0 || c + me->cols > grid_cols() || r + me->rows > grid_rows())
		return FALSE;
	for (guint i = 0; i < A.widgets->len; i++) {
		const LnomeWidget *w = g_ptr_array_index(A.widgets, i);
		if (w != me && w->col >= 0 && c < w->col + w->cols && w->col < c + me->cols && r < w->row + w->rows && w->row < r + me->rows)
			return FALSE;
	}
	return TRUE;
}

// The free place nearest to (c, r). FALSE: there is none.
static gboolean find_place(const LnomeWidget *me, double c, double r, int *col, int *row) {
	double best = INFINITY;
	for (int y = 0; y < grid_rows(); y++)
		for (int x = 0; x < grid_cols(); x++) {
			double d = hypot(x - c, y - r);
			if (d < best && is_free(me, x, y))
				best = d, *col = x, *row = y;
		}
	return best < INFINITY;
}

static void save_place(LnomeWidget *w) {
	w->file_col = w->col, w->file_row = w->row;
	g_autoptr(GKeyFile) kf = lnome_widgets_load();
	if (!g_key_file_has_group(kf, w->name))
		return; // removed meanwhile
	g_key_file_set_integer(kf, w->name, "x", w->col);
	g_key_file_set_integer(kf, w->name, "y", w->row);
	lnome_widgets_save(kf);
}

// ---- drawing ----------------------------------------------------------------------------------

static void set_seen(LnomeWidget *w, gboolean seen) {
	if (w->seen == seen)
		return;
	w->seen = seen;
	if (w->class->seen)
		w->class->seen(w->self, seen);
	if (seen && (w->dirty || w->fps))
		draw_widget(w);
}

static gboolean draw_idle(gpointer data) {
	LnomeWidget *w = data;
	w->draw_id = 0;
	draw_widget(w);
	return G_SOURCE_REMOVE;
}

static void on_frame(void *data, struct wl_callback *cb, uint32_t time);
static const struct wl_callback_listener frame_listener = {on_frame};

static void ask_frame(LnomeWidget *w) {
	w->frame = wl_surface_frame(w->s.surface);
	wl_callback_add_listener(w->frame, &frame_listener, w);
	w->frame_at = g_get_monotonic_time();
}

// niri wants the next frame. It asks at once while the widget can be seen, about once a second when it
// can't (and for nothing while the screen is off).
static void on_frame(void *data, struct wl_callback *cb, uint32_t time) {
	LnomeWidget *w = data;
	wl_callback_destroy(cb);
	w->frame = NULL;
	gint64 now = g_get_monotonic_time();
	gboolean seen = now - w->frame_at < 400000;
	set_seen(w, seen);
	if (!seen) { // once more: how fast niri asks after this one tells whether it can be seen again
		draw_now(w);
		return;
	}
	if (w->frame || w->draw_id)
		return;
	if (w->fps) {
		gint64 wait = w->drawn_at + 1000000 / w->fps - now;
		if (wait > 2000)
			w->draw_id = g_timeout_add((guint)(wait / 1000), draw_idle, w);
		else
			draw_widget(w);
	} else if (w->dirty) {
		draw_widget(w);
	}
}

static void draw_widget(LnomeWidget *w) {
	w->dirty = TRUE;
	if (w->seen || !w->drawn_at)
		draw_now(w);
}

static void draw_now(LnomeWidget *w) {
	if (!w->s.configured || w->frame)
		return; // when niri asks
	int s = A.out->scale;
	Buffer *b = get_buffer(&w->s, w->s.w * s, w->s.h * s);
	if (!b)
		return;
	cairo_surface_t *img = cairo_image_surface_create_for_data(b->data, CAIRO_FORMAT_ARGB32, b->w, b->h, b->w * 4);
	cairo_surface_set_device_scale(img, s, s);
	cairo_t *cr = cairo_create(img);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	if (w->alpha < 1)
		cairo_push_group(cr);
	w->dirty = FALSE; // drawing may ask for another
	w->class->draw(w->self, cr, w->s.w, w->s.h);
	if (w->alpha < 1) {
		cairo_pop_group_to_source(cr);
		cairo_paint_with_alpha(cr, w->alpha);
	}
	cairo_destroy(cr);
	cairo_surface_destroy(img);
	w->drawn_at = g_get_monotonic_time();
	wl_surface_set_buffer_scale(w->s.surface, s);
	wl_surface_attach(w->s.surface, b->wl, 0, 0);
	wl_surface_damage_buffer(w->s.surface, 0, 0, b->w, b->h);
	b->busy = TRUE;
	ask_frame(w);
	wl_surface_commit(w->s.surface);
}

// ---- for widgets (widget.h) ---------------------------------------------------------------------

void widget_redraw(LnomeWidget *w) {
	w->dirty = TRUE;
	if (!w->draw_id && !w->frame)
		w->draw_id = g_idle_add(draw_idle, w);
}

void widget_animate(LnomeWidget *w, int fps) {
	w->fps = CLAMP(fps, 0, 240);
	if (w->fps)
		widget_redraw(w);
}

const char *widget_option(LnomeWidget *w, const char *key) {
	const char *v = g_hash_table_lookup(w->values, key);
	return v ? v : "";
}

gboolean widget_option_is(LnomeWidget *w, const char *key, const char *value) {
	return !strcmp(widget_option(w, key), value);
}

gboolean widget_option_on(LnomeWidget *w, const char *key) {
	return widget_option_is(w, key, "true");
}

const char *widget_size(LnomeWidget *w) {
	return w->size;
}

const LnomeWidgetTheme *widget_theme(LnomeWidget *w) {
	return &A.theme;
}

void widget_round_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
	r = fmin(r, fmin(w, h) / 2);
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -G_PI_2, 0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI_2);
	cairo_arc(cr, x + r, y + h - r, r, G_PI_2, G_PI);
	cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI_2);
	cairo_close_path(cr);
}

void widget_card(LnomeWidget *w, cairo_t *cr, double width, double height) {
	const double *c = A.theme.panel;
	widget_round_rect(cr, 0.5, 0.5, width - 1, height - 1, 20);
	cairo_set_source_rgba(cr, c[0], c[1], c[2], 0.86 * A.theme.opacity);
	cairo_fill_preserve(cr);
	widget_ink(w, cr, 0.09);
	cairo_set_line_width(cr, 1);
	cairo_stroke(cr);
}

void widget_ink(LnomeWidget *w, cairo_t *cr, double alpha) {
	cairo_set_source_rgba(cr, A.theme.fg[0], A.theme.fg[1], A.theme.fg[2], alpha);
}

static char *ui_font(void) { // "Noto Sans", without the size
	GSettingsSchemaSource *src = g_settings_schema_source_get_default();
	GSettingsSchema *schema = src ? g_settings_schema_source_lookup(src, "org.gnome.desktop.interface", TRUE) : NULL;
	if (!schema)
		return g_strdup("sans-serif");
	g_settings_schema_unref(schema);
	g_autoptr(GSettings) gs = g_settings_new("org.gnome.desktop.interface");
	g_autofree char *font = g_settings_get_string(gs, "font-name");
	PangoFontDescription *d = pango_font_description_from_string(font);
	const char *family = pango_font_description_get_family(d);
	char *out = g_strdup(family ? family : "sans-serif");
	pango_font_description_free(d);
	return out;
}

double widget_text(cairo_t *cr, const char *text, double x, double y, double size, gboolean bold, double max, double align) {
	static char *family;
	if (!family)
		family = ui_font();
	if (!text || !*text)
		return 0;
	PangoLayout *l = pango_cairo_create_layout(cr);
	PangoFontDescription *d = pango_font_description_new();
	pango_font_description_set_family(d, family);
	pango_font_description_set_absolute_size(d, size * PANGO_SCALE);
	pango_font_description_set_weight(d, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
	pango_layout_set_font_description(l, d);
	pango_font_description_free(d);
	pango_layout_set_single_paragraph_mode(l, TRUE);
	g_autofree char *valid = g_utf8_make_valid(text, 1000 < strlen(text) ? 1000 : -1);
	pango_layout_set_text(l, valid, -1);
	PangoRectangle r;
	pango_layout_get_extents(l, NULL, &r);
	if (max > 0 && r.width > max * PANGO_SCALE) {
		pango_layout_set_width(l, (int)(max * PANGO_SCALE));
		pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
		pango_layout_get_extents(l, NULL, &r);
	}
	double w = (double)r.width / PANGO_SCALE;
	cairo_move_to(cr, x - w * align - (double)r.x / PANGO_SCALE, y);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
	return w;
}

double widget_text_height(double size) {
	return ceil(size * 1.36);
}

// ---- widgets coming and going -------------------------------------------------------------------

static void on_configure(void *data, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
	LnomeWidget *me = data;
	zwlr_layer_surface_v1_ack_configure(l, serial);
	me->s.configured = TRUE;
	if (!me->drawn_at)
		draw_widget(me);
	else
		wl_surface_commit(me->s.surface);
}

static void on_closed(void *data, struct zwlr_layer_surface_v1 *l) {
	g_main_loop_quit(A.loop); // its screen went away; the shell starts this again where it should be
}
static const struct zwlr_layer_surface_v1_listener widget_listener = {on_configure, on_closed};

static const LnomeWidgetClass *load_class(const LnomeWidgetKind *k) {
	GModule *m = g_module_open(k->library, G_MODULE_BIND_LOCAL);
	gpointer symbol = NULL;
	if (!m) {
		g_warning("widget %s: %s", k->library, g_module_error());
		return NULL;
	}
	const LnomeWidgetClass *c = g_module_symbol(m, LNOME_WIDGET_SYMBOL, &symbol) ? symbol : NULL;
	const char *wrong = !c ? "isn't a widget"
		: c->abi != LNOME_WIDGET_ABI				? "was built for another version of lnome"
		: !c->create || !c->destroy || !c->draw ? "is incomplete"
												   : NULL;
	if (wrong) {
		g_warning("widget %s %s", k->library, wrong);
		g_module_close(m);
		return NULL;
	}
	g_module_make_resident(m); // its types and timers may outlive the last of them
	return c;
}

static void surface_drop(LnomeWidget *w) {
	g_clear_handle_id(&w->draw_id, g_source_remove);
	g_clear_pointer(&w->frame, wl_callback_destroy);
	surface_clear(&w->s);
	w->drawn_at = 0;
}

static void widget_free(gpointer data) {
	LnomeWidget *w = data;
	if (A.dragging && A.pressed == w) { // taken away in the middle of a drag
		A.dragging = A.grid_dirty = FALSE;
		surface_clear(&A.grid);
		surface_clear(&A.ghost);
	}
	if (w->self)
		w->class->destroy(w->self);
	surface_drop(w);
	if (A.over == w)
		A.over = NULL;
	if (A.pressed == w)
		A.pressed = NULL;
	lnome_widget_kind_free(w->kind);
	g_hash_table_unref(w->values);
	g_free(w->name);
	g_free(w->size);
	g_free(w);
}

// The options as the file has them; TRUE if any changed.
static gboolean read_values(LnomeWidget *w, GKeyFile *kf) {
	gboolean changed = FALSE;
	for (guint i = 0; i < w->kind->options->len; i++) {
		const LnomeWidgetOption *o = g_ptr_array_index(w->kind->options, i);
		char *v = lnome_widget_value(kf, w->name, o);
		if (g_strcmp0(v, g_hash_table_lookup(w->values, o->key)))
			changed = TRUE;
		g_hash_table_replace(w->values, g_strdup(o->key), v);
	}
	return changed;
}

static void place(LnomeWidget *w) {
	if (w->s.layer)
		surface_drop(w);
	surface_make(&w->s, &widget_listener, w, col_x(w->col), row_y(w->row), span(w->cols), span(w->rows));
	w->seen = TRUE;
}

static int cell_of(GKeyFile *kf, const char *name, const char *key) {
	g_autoptr(GError) err = NULL;
	int v = g_key_file_get_integer(kf, name, key, &err);
	return err || v < 0 ? -1 : v;
}

static void reload(void) {
	g_autoptr(GKeyFile) kf = lnome_widgets_load();
	g_auto(GStrv) names = g_key_file_get_groups(kf, NULL);
	for (guint i = A.widgets->len; i-- > 0;) {
		LnomeWidget *w = g_ptr_array_index(A.widgets, i);
		g_autofree char *type = g_key_file_get_string(kf, w->name, "type", NULL);
		if (g_strcmp0(type, w->kind->type))
			g_ptr_array_remove_index(A.widgets, i);
	}
	g_autoptr(GPtrArray) fresh = g_ptr_array_new();
	for (char **n = names; *n; n++) {
		LnomeWidget *w = NULL;
		for (guint i = 0; i < A.widgets->len; i++)
			if (!strcmp(((LnomeWidget *)g_ptr_array_index(A.widgets, i))->name, *n))
				w = g_ptr_array_index(A.widgets, i);
		gboolean is_new = !w;
		if (is_new) {
			g_autofree char *type = g_key_file_get_string(kf, *n, "type", NULL);
			LnomeWidgetKind *kind = lnome_widget_kind(type);
			const LnomeWidgetClass *class = kind ? load_class(kind) : NULL;
			if (!class) {
				g_message("%s: no widget %s installed", *n, type ? type : "?");
				lnome_widget_kind_free(kind);
				continue;
			}
			w = g_new0(LnomeWidget, 1);
			w->name = g_strdup(*n);
			w->kind = kind;
			w->class = class;
			w->values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
			w->alpha = 1;
			w->seen = TRUE;
			w->col = w->row = -1;
			g_ptr_array_add(A.widgets, w);
		}
		g_autofree char *size = g_key_file_get_string(kf, *n, "size", NULL);
		const LnomeWidgetSize *z = lnome_widget_size_of(w->kind, size);
		gboolean resized = g_strcmp0(z->id, w->size);
		gboolean changed = read_values(w, kf) || resized;
		g_free(w->size);
		w->size = g_strdup(z->id);
		w->cols = MIN(z->cols, grid_cols()), w->rows = MIN(z->rows, grid_rows());
		int c = cell_of(kf, *n, "x"), r = cell_of(kf, *n, "y");
		gboolean moved = c != w->file_col || r != w->file_row;
		w->file_col = c, w->file_row = r;
		if (moved || resized || is_new) {
			w->col = c < 0 || r < 0 ? -1 : c;
			w->row = w->col < 0 ? -1 : r;
		}
		if (is_new)
			w->self = w->class->create(w);
		else if (changed && w->class->changed)
			w->class->changed(w->self);
		if (is_new || resized || moved)
			g_ptr_array_add(fresh, w);
		else if (changed)
			widget_redraw(w);
	}
	// Placed once all that have a place have it. A place outside this screen, or taken (it grew): the
	// nearest one, which isn't written down, so it's back on the bigger screen.
	for (guint i = 0; i < fresh->len; i++) {
		LnomeWidget *w = g_ptr_array_index(fresh, i);
		gboolean chosen = w->col >= 0;
		int c = w->col, r = w->row;
		if (!chosen || !is_free(w, c, r)) {
			w->col = -1;
			if (!find_place(w, MAX(c, 0), MAX(r, 0), &w->col, &w->row)) {
				g_message("%s: no room on this screen", w->name);
				surface_drop(w);
				continue;
			}
			if (!chosen)
				save_place(w);
		}
		place(w);
	}
}

static void theme_load(void) {
	LnomeTheme t;
	lnome_theme_load_current(&t);
	for (int i = 0; i < 3; i++) {
		A.theme.bg[i] = t.bg[i] / 255.0;
		A.theme.fg[i] = t.fg[i] / 255.0;
		A.theme.panel[i] = t.panel[i] / 255.0;
		A.theme.accent[i] = t.accent[i] / 255.0;
	}
	A.theme.opacity = t.opacity / 100.0;
	A.theme.dark = t.dark;
	lnome_theme_clear(&t);
}

static gboolean do_reload(gpointer _) {
	A.reload_id = 0;
	if (A.dragging) { // it's written when dropped, which brings us here again
		schedule_reload();
		return G_SOURCE_REMOVE;
	}
	LnomeWidgetTheme before = A.theme;
	theme_load();
	if (memcmp(&before, &A.theme, sizeof before))
		for (guint i = 0; i < A.widgets->len; i++) {
			LnomeWidget *w = g_ptr_array_index(A.widgets, i);
			if (w->class->changed)
				w->class->changed(w->self);
			widget_redraw(w);
		}
	reload();
	return G_SOURCE_REMOVE;
}

static void schedule_reload(void) {
	if (!A.reload_id)
		A.reload_id = g_timeout_add(120, do_reload, NULL);
}

static void on_config(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent e, gpointer _) {
	g_autofree char *a = g_file_get_basename(f);
	g_autofree char *b = other ? g_file_get_basename(other) : NULL;
	// settings.ini: the theme
	const char *names[] = {"widgets.ini", "settings.ini"};
	for (size_t i = 0; i < G_N_ELEMENTS(names); i++)
		if (!g_strcmp0(a, names[i]) || !g_strcmp0(b, names[i]))
			schedule_reload();
}

// ---- dragging -----------------------------------------------------------------------------------

// The free cells, and where the widget will land. Screen-sized, so only there while dragging.
static void draw_grid(void) {
	Surface *s = &A.grid;
	A.grid_dirty = FALSE;
	if (!s->configured)
		return;
	Buffer *b = get_buffer(s, s->w, s->h); // not at the screen's every pixel: it's only squares
	if (!b) {
		A.grid_dirty = TRUE;
		return;
	}
	cairo_surface_t *img = cairo_image_surface_create_for_data(b->data, CAIRO_FORMAT_ARGB32, b->w, b->h, b->w * 4);
	cairo_t *cr = cairo_create(img);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	cairo_set_line_width(cr, 1);
	for (int r = 0; r < grid_rows(); r++)
		for (int c = 0; c < grid_cols(); c++) {
			widget_round_rect(cr, col_x(c) + 0.5, row_y(r) + 0.5, CELL - 1, CELL - 1, 14);
			cairo_set_source_rgba(cr, 0, 0, 0, 0.16);
			cairo_fill_preserve(cr);
			cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
			cairo_stroke(cr);
		}
	const LnomeWidget *w = A.pressed;
	if (w) { // where it will land
		const double *a = A.theme.accent;
		widget_round_rect(cr, col_x(A.to_col) + 1, row_y(A.to_row) + 1, span(w->cols) - 2, span(w->rows) - 2, 20);
		cairo_set_source_rgba(cr, a[0], a[1], a[2], 0.28);
		cairo_fill_preserve(cr);
		cairo_set_source_rgba(cr, a[0], a[1], a[2], 0.9);
		cairo_set_line_width(cr, 2);
		cairo_stroke(cr);
	}
	cairo_destroy(cr);
	cairo_surface_destroy(img);
	wl_surface_attach(s->surface, b->wl, 0, 0);
	wl_surface_damage_buffer(s->surface, 0, 0, b->w, b->h);
	b->busy = TRUE;
	wl_surface_commit(s->surface);
}

static void on_grid_configure(void *data, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t cw, uint32_t ch) {
	zwlr_layer_surface_v1_ack_configure(l, serial);
	A.grid.configured = TRUE;
	draw_grid();
}

static void on_ghost_configure(void *data, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t cw, uint32_t ch) {
	zwlr_layer_surface_v1_ack_configure(l, serial);
	Surface *s = data;
	if (s->configured) {
		wl_surface_commit(s->surface);
		return;
	}
	s->configured = TRUE;
	int k = A.out->scale;
	Buffer *b = get_buffer(s, s->w * k, s->h * k);
	if (!b)
		return;
	cairo_surface_t *img = cairo_image_surface_create_for_data(b->data, CAIRO_FORMAT_ARGB32, b->w, b->h, b->w * 4);
	cairo_surface_set_device_scale(img, k, k);
	cairo_t *cr = cairo_create(img);
	A.pressed->class->draw(A.pressed->self, cr, s->w, s->h);
	cairo_destroy(cr);
	cairo_surface_destroy(img);
	wl_surface_set_buffer_scale(s->surface, k);
	wl_surface_attach(s->surface, b->wl, 0, 0);
	wl_surface_damage_buffer(s->surface, 0, 0, b->w, b->h);
	b->busy = TRUE;
	wl_surface_commit(s->surface);
}
static const struct zwlr_layer_surface_v1_listener grid_listener = {on_grid_configure, on_closed};
static const struct zwlr_layer_surface_v1_listener ghost_listener = {on_ghost_configure, on_closed};

// The widget itself stays where it is, faded (it has the pointer, whose places are counted from it); a
// picture of it follows the pointer.
static void drag_begin(void) {
	LnomeWidget *w = A.pressed;
	A.dragging = TRUE;
	A.to_col = w->col, A.to_row = w->row;
	A.gx = col_x(w->col), A.gy = row_y(w->row);
	surface_make(&A.grid, &grid_listener, &A.grid, 0, 0, A.out->lw, A.out->lh);
	no_input(&A.grid);
	surface_make(&A.ghost, &ghost_listener, &A.ghost, (int)A.gx, (int)A.gy, w->s.w, w->s.h);
	no_input(&A.ghost);
	w->alpha = 0.25;
	widget_redraw(w);
	if (w->class->motion)
		w->class->motion(w->self, -1, -1);
}

static void drag_to(void) {
	LnomeWidget *w = A.pressed;
	A.gx = col_x(w->col) + A.x - A.px, A.gy = row_y(w->row) + A.y - A.py;
	zwlr_layer_surface_v1_set_margin(A.ghost.layer, (int)A.gy, 0, 0, (int)A.gx);
	wl_surface_commit(A.ghost.surface);
	int c = w->col, r = w->row;
	find_place(w, (A.gx - LEFT) / (CELL + GAP), (A.gy - TOP) / (CELL + GAP), &c, &r);
	if (c == A.to_col && r == A.to_row)
		return;
	A.to_col = c, A.to_row = r;
	draw_grid();
}

static void drag_end(gboolean keep) {
	LnomeWidget *w = A.pressed;
	A.dragging = FALSE;
	A.grid_dirty = FALSE;
	surface_clear(&A.grid);
	surface_clear(&A.ghost);
	w->alpha = 1;
	if (keep && (A.to_col != w->col || A.to_row != w->row)) {
		w->col = A.to_col, w->row = A.to_row;
		A.over = NULL;
		place(w);
		save_place(w);
	} else {
		widget_redraw(w);
	}
}

// ---- the pointer --------------------------------------------------------------------------------

static LnomeWidget *widget_at(struct wl_surface *s) {
	for (guint i = 0; i < A.widgets->len; i++) {
		LnomeWidget *w = g_ptr_array_index(A.widgets, i);
		if (s && w->s.surface == s)
			return w;
	}
	return NULL;
}

static void tell_motion(LnomeWidget *w, double x, double y) {
	if (w && w->class->motion && !A.dragging)
		w->class->motion(w->self, x, y);
}

static uint32_t enter_serial;

static void on_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
	A.over = widget_at(s);
	A.x = wl_fixed_to_double(x), A.y = wl_fixed_to_double(y);
	enter_serial = serial;
	if (A.shapes && !A.shape)
		A.shape = wp_cursor_shape_manager_v1_get_pointer(A.shapes, p);
	if (A.shape)
		wp_cursor_shape_device_v1_set_shape(A.shape, serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
	tell_motion(A.over, A.x, A.y);
}

static void on_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
	if (A.dragging)
		drag_end(FALSE);
	A.pressed = NULL;
	tell_motion(A.over, -1, -1);
	A.over = NULL;
}

static void on_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
	A.x = wl_fixed_to_double(x), A.y = wl_fixed_to_double(y);
	if (A.pressed && !A.dragging && hypot(A.x - A.px, A.y - A.py) > 8) {
		drag_begin();
		if (A.shape)
			wp_cursor_shape_device_v1_set_shape(A.shape, enter_serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING);
	}
	if (A.dragging)
		drag_to();
	else if (!A.pressed)
		tell_motion(A.over, A.x, A.y);
}

static void open_settings(const char *name) {
	g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
	g_autofree char *dir = exe ? g_path_get_dirname(exe) : g_strdup("/usr/bin");
	g_autofree char *path = g_build_filename(dir, "lnome-settings", NULL);
	const char *argv[] = {g_file_test(path, G_FILE_TEST_IS_EXECUTABLE) ? path : "lnome-settings", "--page", "widgets", NULL};
	g_autoptr(GError) err = NULL;
	if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &err))
		g_warning("lnome-settings: %s", err->message);
}

static void on_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
	gboolean down = state == WL_POINTER_BUTTON_STATE_PRESSED;
	if (button == BTN_RIGHT && !down && A.over && !A.pressed)
		open_settings(A.over->name);
	if (button != BTN_LEFT)
		return;
	if (down) {
		A.pressed = A.over;
		A.px = A.x, A.py = A.y;
		return;
	}
	LnomeWidget *w = A.pressed;
	if (!w)
		return;
	if (A.dragging) {
		drag_end(TRUE);
		if (A.shape)
			wp_cursor_shape_device_v1_set_shape(A.shape, enter_serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
	} else if (w->class->click) {
		w->class->click(w->self, A.x, A.y);
	}
	A.pressed = NULL;
}

static void on_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t v) {
	static double sum;
	if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL || !A.over || !A.over->class->scroll || A.pressed)
		return;
	sum += wl_fixed_to_double(v);
	int steps = (int)(sum / 15);
	if (steps) {
		sum -= steps * 15;
		A.over->class->scroll(A.over->self, steps);
	}
}

static void on_pframe(void *data, struct wl_pointer *p) {}
static void on_axis_source(void *data, struct wl_pointer *p, uint32_t s) {}
static void on_axis_stop(void *data, struct wl_pointer *p, uint32_t t, uint32_t a) {}
static void on_axis_discrete(void *data, struct wl_pointer *p, uint32_t a, int32_t d) {}
static const struct wl_pointer_listener pointer_listener = {
	.enter = on_enter,
	.leave = on_leave,
	.motion = on_motion,
	.button = on_button,
	.axis = on_axis,
	.frame = on_pframe,
	.axis_source = on_axis_source,
	.axis_stop = on_axis_stop,
	.axis_discrete = on_axis_discrete,
};

static void on_caps(void *data, struct wl_seat *seat, uint32_t caps) {
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !A.pointer) {
		A.pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(A.pointer, &pointer_listener, NULL);
	} else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && A.pointer) {
		if (A.dragging)
			drag_end(FALSE);
		A.over = A.pressed = NULL;
		g_clear_pointer(&A.shape, wp_cursor_shape_device_v1_destroy);
		g_clear_pointer(&A.pointer, wl_pointer_release);
	}
}
static void on_seat_name(void *data, struct wl_seat *seat, const char *name) {}
static const struct wl_seat_listener seat_listener = {on_caps, on_seat_name};

// ---- Wayland ------------------------------------------------------------------------------------

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub,
	const char *make, const char *model, int32_t transform) {
}
static void out_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
}
static void out_done(void *d, struct wl_output *wl) {}
static void out_scale(void *d, struct wl_output *o, int32_t s) {
	((Output *)d)->scale = s;
}
static void out_name(void *d, struct wl_output *o, const char *name) {
	g_free(((Output *)d)->name);
	((Output *)d)->name = g_strdup(name);
}
static void out_description(void *d, struct wl_output *o, const char *name) {}
static const struct wl_output_listener output_listener = {out_geometry, out_mode, out_done, out_scale, out_name, out_description};

static void xo_position(void *d, struct zxdg_output_v1 *x, int32_t px, int32_t py) {}
static void xo_size(void *d, struct zxdg_output_v1 *x, int32_t w, int32_t h) {
	Output *o = d;
	if (o == A.out && (o->lw != w || o->lh != h))
		g_main_loop_quit(A.loop); // another resolution or scale: started again, for that one
	o->lw = w, o->lh = h;
}
static void xo_done(void *d, struct zxdg_output_v1 *x) {}
static void xo_text(void *d, struct zxdg_output_v1 *x, const char *t) {}
static const struct zxdg_output_v1_listener xdg_output_listener = {xo_position, xo_size, xo_done, xo_text, xo_text};

static void on_global(void *data, struct wl_registry *r, uint32_t id, const char *iface, uint32_t version) {
	if (!strcmp(iface, wl_compositor_interface.name)) {
		A.compositor = wl_registry_bind(r, id, &wl_compositor_interface, 4);
	} else if (!strcmp(iface, wl_shm_interface.name)) {
		A.shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
	} else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
		A.shell = wl_registry_bind(r, id, &zwlr_layer_shell_v1_interface, MIN(version, 4));
	} else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name)) {
		A.shapes = wl_registry_bind(r, id, &wp_cursor_shape_manager_v1_interface, 1);
	} else if (!strcmp(iface, zxdg_output_manager_v1_interface.name)) {
		A.xdg_outputs = wl_registry_bind(r, id, &zxdg_output_manager_v1_interface, MIN(version, 3));
	} else if (!strcmp(iface, wl_seat_interface.name) && !A.seat) {
		A.seat = wl_registry_bind(r, id, &wl_seat_interface, MIN(version, 5));
		wl_seat_add_listener(A.seat, &seat_listener, NULL); // at once: it says what it has only once
	} else if (!strcmp(iface, wl_output_interface.name)) {
		Output *o = g_new0(Output, 1);
		o->wl = wl_registry_bind(r, id, &wl_output_interface, MIN(version, 4));
		o->name_id = id;
		o->scale = 1;
		wl_output_add_listener(o->wl, &output_listener, o);
		g_ptr_array_add(A.outputs, o);
	}
}
static void on_global_remove(void *data, struct wl_registry *r, uint32_t id) {}
static const struct wl_registry_listener registry_listener = {on_global, on_global_remove};

typedef struct {
	GSource base;
	gpointer tag;
	gboolean reading;
} WlSource;

static gboolean wl_prepare(GSource *src, int *timeout) {
	WlSource *s = (WlSource *)src;
	*timeout = -1;
	if (s->reading)
		return FALSE;
	while (wl_display_prepare_read(A.dpy) != 0)
		wl_display_dispatch_pending(A.dpy);
	s->reading = TRUE;
	wl_display_flush(A.dpy);
	return FALSE;
}

static gboolean wl_check(GSource *src) {
	WlSource *s = (WlSource *)src;
	GIOCondition c = g_source_query_unix_fd(src, s->tag);
	if (s->reading) {
		if (c & G_IO_IN)
			wl_display_read_events(A.dpy);
		else
			wl_display_cancel_read(A.dpy);
		s->reading = FALSE;
	}
	return c != 0;
}

static gboolean wl_dispatch(GSource *src, GSourceFunc f, gpointer d) {
	if ((g_source_query_unix_fd(src, ((WlSource *)src)->tag) & (G_IO_ERR | G_IO_HUP)) || wl_display_dispatch_pending(A.dpy) < 0) {
		g_main_loop_quit(A.loop); // niri is gone
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}
static GSourceFuncs wl_funcs = {wl_prepare, wl_check, wl_dispatch, NULL, NULL, NULL};

static gboolean pick_output(void) {
	for (guint i = 0; A.xdg_outputs && i < A.outputs->len; i++) {
		Output *o = g_ptr_array_index(A.outputs, i);
		zxdg_output_v1_add_listener(zxdg_output_manager_v1_get_xdg_output(A.xdg_outputs, o->wl), &xdg_output_listener, o);
	}
	wl_display_roundtrip(A.dpy);
	for (guint i = 0; i < A.outputs->len; i++) {
		Output *o = g_ptr_array_index(A.outputs, i);
		if (o->lw && (!A.out || !g_strcmp0(o->name, A.want_output)))
			A.out = o;
	}
	return A.out != NULL;
}

static gboolean on_term(gpointer _) {
	g_main_loop_quit(A.loop);
	return G_SOURCE_REMOVE;
}

int main(int argc, char **argv) {
	for (int i = 1; i + 1 < argc; i++)
		if (!strcmp(argv[i], "--output"))
			A.want_output = argv[++i];
	setlocale(LC_ALL, ""); // the dates' language
	g_setenv("GIO_USE_VFS", "local", TRUE); // only plain files: no need for gvfs
	A.outputs = g_ptr_array_new();
	A.widgets = g_ptr_array_new_with_free_func(widget_free);
	A.loop = g_main_loop_new(NULL, FALSE);
	A.dpy = wl_display_connect(NULL);
	if (!A.dpy) {
		g_printerr("lnome-widgets: no Wayland display\n");
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(A.dpy);
	wl_registry_add_listener(reg, &registry_listener, NULL);
	wl_display_roundtrip(A.dpy);
	wl_display_roundtrip(A.dpy); // the outputs' sizes and names
	if (!A.compositor || !A.shm || !A.shell || !pick_output()) {
		g_printerr("lnome-widgets: no layer-shell or no screen\n");
		return 1;
	}

	GSource *src = g_source_new(&wl_funcs, sizeof(WlSource));
	((WlSource *)src)->tag = g_source_add_unix_fd(src, wl_display_get_fd(A.dpy), G_IO_IN | G_IO_ERR | G_IO_HUP);
	g_source_attach(src, NULL);
	g_unix_signal_add(SIGTERM, on_term, NULL);
	g_unix_signal_add(SIGINT, on_term, NULL);

	theme_load();
	g_autofree char *ini = lnome_widgets_ini();
	g_autofree char *dir = g_path_get_dirname(ini);
	g_autoptr(GFile) d = g_file_new_for_path(dir);
	g_autoptr(GFileMonitor) mon = g_file_monitor_directory(d, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
	if (mon)
		g_signal_connect(mon, "changed", G_CALLBACK(on_config), NULL);
	reload();
	g_main_loop_run(A.loop);
	g_ptr_array_unref(A.widgets); // they let go of what they use
	return 0;
}
