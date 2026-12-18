// The clock widget. Also the smallest whole example of one: copy this folder to start another
// (lnome-widgets/widget.h says what there is, clock.widget has its name, sizes and options).
#include "widget.h"

#include <math.h>
#include <string.h>

typedef struct {
	LnomeWidget *w;
	guint timer;
} Clock;

static gboolean tick(gpointer data);

// Wakes up when the time shown changes, not more often.
static void wait(Clock *c) {
	g_clear_handle_id(&c->timer, g_source_remove);
	gint64 now = g_get_real_time(), step = widget_option_on(c->w, "seconds") ? G_USEC_PER_SEC : 60 * G_USEC_PER_SEC;
	c->timer = g_timeout_add((guint)((step - now % step) / 1000) + 5, tick, c);
}

static gboolean tick(gpointer data) {
	Clock *c = data;
	c->timer = 0;
	widget_redraw(c->w);
	wait(c);
	return G_SOURCE_REMOVE;
}

static gpointer create(LnomeWidget *w) {
	Clock *c = g_new0(Clock, 1);
	c->w = w;
	wait(c);
	return c;
}

static void destroy(gpointer self) {
	Clock *c = self;
	g_clear_handle_id(&c->timer, g_source_remove);
	g_free(c);
}

static void changed(gpointer self) {
	wait(self);
}

static void seen(gpointer self, gboolean seen) {
	Clock *c = self;
	if (seen) {
		widget_redraw(c->w);
		wait(c);
	} else {
		g_clear_handle_id(&c->timer, g_source_remove);
	}
}

// Text on the bare wallpaper needs a shadow to be read on any of them.
static double text(Clock *c, cairo_t *cr, const char *s, double x, double y, double size, gboolean bold, double max, double alpha) {
	gboolean bare = widget_option_is(c->w, "background", "none");
	if (bare) {
		cairo_set_source_rgba(cr, 0, 0, 0, 0.45 * alpha);
		widget_text(cr, s, x + 1, y + 1.5, size, bold, max, 0.5);
		cairo_set_source_rgba(cr, 1, 1, 1, alpha);
	} else {
		widget_ink(c->w, cr, alpha);
	}
	return widget_text(cr, s, x, y, size, bold, max, 0.5);
}

static void hand(cairo_t *cr, double cx, double cy, double angle, double from, double to, double width) {
	cairo_set_line_width(cr, width);
	cairo_move_to(cr, cx + sin(angle) * from, cy - cos(angle) * from);
	cairo_line_to(cr, cx + sin(angle) * to, cy - cos(angle) * to);
	cairo_stroke(cr);
}

static void draw(gpointer self, cairo_t *cr, double w, double h) {
	Clock *c = self;
	gboolean seconds = widget_option_on(c->w, "seconds"), date = widget_option_on(c->w, "date");
	if (widget_option_is(c->w, "background", "card"))
		widget_card(c->w, cr, w, h);
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree char *day = g_date_time_format(now, "%A %e %B");
	if (widget_option_is(c->w, "style", "hands")) {
		// The face, and the date beside it where there's room.
		gboolean beside = w > 1.6 * h && date;
		double r = fmin(w, h) / 2 - 14, cx = beside ? h / 2 + 4 : w / 2, cy = h / 2;
		const double *a = widget_theme(c->w)->accent;
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		for (int i = 0; i < 12; i++) {
			widget_ink(c->w, cr, i % 3 ? 0.3 : 0.8);
			hand(cr, cx, cy, i * G_PI / 6, r - (i % 3 ? 4 : 7), r, i % 3 ? 1.5 : 2.5);
		}
		double s = g_date_time_get_second(now), m = g_date_time_get_minute(now) + s / 60, o = g_date_time_get_hour(now) % 12 + m / 60;
		widget_ink(c->w, cr, 1);
		hand(cr, cx, cy, o * G_PI / 6, 0, r * 0.52, r * 0.085);
		hand(cr, cx, cy, m * G_PI / 30, 0, r * 0.8, r * 0.06);
		cairo_set_source_rgb(cr, a[0], a[1], a[2]);
		if (seconds)
			hand(cr, cx, cy, s * G_PI / 30, -r * 0.14, r * 0.88, 1.6);
		cairo_arc(cr, cx, cy, r * 0.06, 0, 2 * G_PI);
		cairo_fill(cr);
		if (beside) {
			double x = h + (w - h) / 2 - 4, big = fmin(44, h * 0.42);
			g_autofree char *weekday = g_date_time_format(now, "%A"), *month = g_date_time_format(now, "%B"),
							*number = g_date_time_format(now, "%-e");
			double full = big * 1.36 + (h > 100 ? 40 : 0), y = (h - full) / 2;
			if (h > 100)
				text(c, cr, weekday, x, y, 14, FALSE, w - h - 12, 0.7);
			text(c, cr, number, x, y + (h > 100 ? 18 : 0), big, TRUE, 0, 1);
			if (h > 100)
				text(c, cr, month, x, y + 18 + big * 1.36, 14, FALSE, w - h - 12, 0.7);
		}
		return;
	}
	gboolean h12 = widget_option_on(c->w, "h12");
	g_autofree char *time = g_date_time_format(now, h12 ? (seconds ? "%-l:%M:%S" : "%-l:%M") : (seconds ? "%H:%M:%S" : "%H:%M"));
	char *t = g_strstrip(time);
	double size = fmin((w - 24) / (strlen(t) * 0.58), h * (date ? 0.5 : 0.62));
	double th = widget_text_height(size), ds = CLAMP(size * 0.3, 11, 17), dh = date ? widget_text_height(ds) : 0;
	double y = (h - th - dh) / 2;
	text(c, cr, t, w / 2, y, size, TRUE, 0, 1);
	if (date)
		text(c, cr, day, w / 2, y + th - size * 0.06, ds, FALSE, w - 20, 0.75);
}

G_MODULE_EXPORT const LnomeWidgetClass lnome_widget_class = {
	.abi = LNOME_WIDGET_ABI,
	.create = create,
	.destroy = destroy,
	.draw = draw,
	.changed = changed,
	.seen = seen,
};
