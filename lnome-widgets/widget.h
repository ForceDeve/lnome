// What a desktop widget is made of. A widget is a shared library and a .widget file that describes it
// (lnome-common/widgets.h), in /usr/lib/lnome/widgets or ~/.local/share/lnome/widgets: a package of its
// own, built without the rest of lnome. lnome-packages/widget-clock is a small one to start from.
//
// The library exports one LnomeWidgetClass named lnome_widget_class:
//
//   G_MODULE_EXPORT const LnomeWidgetClass lnome_widget_class = {
//       .abi = LNOME_WIDGET_ABI, .create = create, .destroy = destroy, .draw = draw,
//   };
//
// All of it runs on the one main thread, in a GLib main loop: timers, GDBus and GIO work as usual.
// Draw only when something changed (widget_redraw), and stop everything while the widget can't be seen
// (.seen): that's what keeps the desktop free when nobody looks at it.
#pragma once

#include <cairo.h>
#include <gmodule.h>

// Goes up whenever something here changes: libraries built for another number are left out.
#define LNOME_WIDGET_ABI 1
#define LNOME_WIDGET_SYMBOL "lnome_widget_class"

typedef struct LnomeWidget LnomeWidget; // one widget on the desktop

typedef struct {
	guint abi; // LNOME_WIDGET_ABI

	gpointer (*create)(LnomeWidget *w); // returns `self` for the others
	void (*destroy)(gpointer self);
	// Draws all of it, on nothing, in a width × height box (logical pixels; sharp on any screen).
	void (*draw)(gpointer self, cairo_t *cr, double width, double height);

	// The rest may be left out.
	// A click (pressed and let go without moving). Dragging moves the widget; the right button opens
	// Settings.
	void (*click)(gpointer self, double x, double y);
	void (*motion)(gpointer self, double x, double y); // -1, -1: the pointer left
	void (*scroll)(gpointer self, int steps);          // down is positive
	void (*changed)(gpointer self);                    // its options, its size or the theme
	void (*seen)(gpointer self, gboolean seen);        // whether it can be seen; TRUE to begin with
} LnomeWidgetClass;

typedef struct {
	double bg[3], fg[3], panel[3], accent[3]; // for cairo_set_source_rgb
	double opacity;                           // of backgrounds
	gboolean dark;
} LnomeWidgetTheme;

// ---- for widgets to call ----

void widget_redraw(LnomeWidget *w); // draw() soon
// TRUE: draw() for every frame of the screen, at most `fps` a second; 0: no more. It stops by itself
// while the widget can't be seen.
void widget_animate(LnomeWidget *w, int fps);
const char *widget_option(LnomeWidget *w, const char *key); // as the .widget file has it
gboolean widget_option_is(LnomeWidget *w, const char *key, const char *value);
gboolean widget_option_on(LnomeWidget *w, const char *key); // a switch
const char *widget_size(LnomeWidget *w);                    // the size's id
const LnomeWidgetTheme *widget_theme(LnomeWidget *w);

void widget_round_rect(cairo_t *cr, double x, double y, double width, double height, double radius);
// The usual background: a rounded card in the theme's colours. Then draw on it with widget_ink.
void widget_card(LnomeWidget *w, cairo_t *cr, double width, double height);
void widget_ink(LnomeWidget *w, cairo_t *cr, double alpha); // the theme's text colour
// One line of text in the source colour, cut off with … at `max` (0: no limit). Its top is at `y`;
// align 0: from x on, 0.5: around x, 1: up to x. Returns its width.
double widget_text(cairo_t *cr, const char *text, double x, double y, double size, gboolean bold, double max, double align);
double widget_text_height(double size);
