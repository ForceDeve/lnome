// The look shared by lnome's dialogs (lnome-askpass, lnome-dialogs): a dark rounded card like the
// quick settings panel, plain-language title, pill buttons with a blue default. Windows using it
// get the CSS class "lnome-dialog"; niri's window rule (config.kdl) floats, centres and rounds
// them and keeps them out of screenshots.
#pragma once
// Colours come from lnome's theme (theme.h): @lnome_bg, @lnome_fg, @lnome_accent ... are defined
// by lnome_dialog_style_apply() before this CSS.

#include <gtk/gtk.h>
#include "theme.h"

static const char LNOME_DIALOG_CSS[] =
	"window.lnome-dialog { background: @lnome_bg; color: @lnome_fg; border-radius: 18px; }"
	".lnome-dialog .card { padding: 26px 24px 20px 24px; }"
	".lnome-dialog .icon { color: @lnome_fg; margin-bottom: 4px; }"
	".lnome-dialog .title { font-size: 17px; font-weight: 700; }"
	".lnome-dialog .body { color: alpha(@lnome_fg, 0.85); }"
	".lnome-dialog .detail { color: alpha(@lnome_fg, 0.55); font-size: 12px; font-family: monospace; }"
	".lnome-dialog .error { color: mix(@lnome_red, @lnome_fg, 0.45); font-weight: 600; }"
	".lnome-dialog .info { color: alpha(@lnome_fg, 0.75); }"
	".lnome-dialog .name { font-weight: 600; }"
	".lnome-dialog .avatar { border-radius: 999px; background: alpha(@lnome_fg, 0.10); }"
	".lnome-dialog .apps { background: alpha(@lnome_fg, 0.06); border-radius: 12px; padding: 6px 4px; }"
	".lnome-dialog .app-row { padding: 6px 10px; }"
	".lnome-dialog .app-name { font-weight: 600; }"
	".lnome-dialog .app-reason { color: alpha(@lnome_fg, 0.65); font-size: 12px; }"
	".lnome-dialog entry, .lnome-dialog passwordentry { background: alpha(@lnome_fg, 0.08); color: @lnome_fg;"
	"  border: none; border-radius: 10px; min-height: 40px; padding: 0 12px; box-shadow: none; outline: none; }"
	".lnome-dialog entry:focus-within, .lnome-dialog passwordentry:focus-within {"
	"  box-shadow: inset 0 0 0 2px @lnome_accent; }"
	".lnome-dialog dropdown > button { min-height: 32px; border-radius: 10px; }"
	".lnome-dialog button { background: alpha(@lnome_fg, 0.10); color: @lnome_fg; border: none; border-radius: 999px;"
	"  min-height: 40px; font-weight: 600; box-shadow: none; outline: none; }"
	".lnome-dialog button:hover { background: alpha(@lnome_fg, 0.16); }"
	".lnome-dialog button:disabled { color: alpha(@lnome_fg, 0.4); }"
	".lnome-dialog button:focus-visible { box-shadow: inset 0 0 0 2px alpha(@lnome_accent, 0.8); }"
	".lnome-dialog button.suggested-action { background: @lnome_accent; color: @lnome_on_accent; }"
	".lnome-dialog button.suggested-action:hover { background: mix(@lnome_accent, white, 0.1); }"
	".lnome-dialog button.destructive-action { background: @lnome_red; color: white; }"
	".lnome-dialog button.destructive-action:hover { background: mix(@lnome_red, white, 0.1); }";


// lnome's own windows keep GTK's own theme, whatever GNOME's gtk-theme says: lnome switches that at
// every theme change, for GTK 3 apps (lnome-settings/apptheme.c), and each switch would restyle every
// window again. lnome's windows colour themselves (LNOME_CSS_PRIORITY).
static inline void lnome_theme_pin_gtk(void) {
	g_object_set(gtk_settings_get_default(), "gtk-theme-name", "Adwaita", NULL);
}

// The current theme's colours + the dialog CSS, for the whole display; dark or light to match.
static inline void lnome_dialog_style_apply(void) {
	lnome_theme_pin_gtk();
	LnomeTheme t;
	lnome_theme_load_current(&t);
	g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", t.dark, NULL);
	g_autofree char *defs = lnome_theme_defines(&t);
	g_autofree char *data = g_strconcat(defs, LNOME_DIALOG_CSS, NULL);
	GtkCssProvider *css = gtk_css_provider_new();
	gtk_css_provider_load_from_data(css, data, -1);
	gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
		LNOME_CSS_PRIORITY);
	g_object_unref(css);
	lnome_theme_clear(&t);
}
