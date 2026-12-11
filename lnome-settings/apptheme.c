// Other apps in lnome's theme. GTK 3 and GTK 4 apps (libadwaita ones too) read
// ~/.config/gtk-3.0/gtk.css and ~/.config/gtk-4.0/gtk.css when they start: lnome keeps its colours in
// lnome.css beside each, imported on gtk.css's first line (anything else in gtk.css comes after it,
// so a person's own tweaks still win), and sets GTK 3's dark style in its settings.ini. Chromium
// browsers set to "GTK" (their Settings → Appearance) take their colours from GTK 3's.
//
// Apps already open keep their colours until they're started again.
#include "settings.h"
#include "../lnome-common/theme.h"

#define IMPORT_LINE "@import 'lnome.css'; /* lnome's theme: lnome Settings → Appearance → Use in other apps */\n"

static gboolean write_atomic(const char *path, const char *data, GError **err) {
	g_autofree char *dir = g_path_get_dirname(path);
	g_mkdir_with_parents(dir, 0755);
	return g_file_set_contents(path, data, -1, err);
}

// gtk.css imports lnome.css first; the rest of it is left as it was.
static gboolean ensure_import(const char *dir, GError **err) {
	g_autofree char *path = g_build_filename(dir, "gtk.css", NULL);
	g_autofree char *old = NULL;
	g_file_get_contents(path, &old, NULL, NULL);
	if (old && strstr(old, "lnome.css"))
		return TRUE;
	g_autofree char *css = g_strconcat(IMPORT_LINE, old ? old : "", NULL);
	return write_atomic(path, css, err);
}

// [Settings] gtk-application-prefer-dark-theme, other keys kept.
static void set_dark(const char *dir, gboolean dark) {
	g_autofree char *path = g_build_filename(dir, "settings.ini", NULL);
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	GError *e = NULL;
	gboolean was = g_key_file_get_boolean(kf, "Settings", "gtk-application-prefer-dark-theme", &e);
	if (!e && was == dark)
		return;
	g_clear_error(&e);
	g_key_file_set_boolean(kf, "Settings", "gtk-application-prefer-dark-theme", dark);
	g_autofree char *data = g_key_file_to_data(kf, NULL, NULL);
	write_atomic(path, data, NULL);
}

static gboolean write_theme(const LnomeTheme *t, gboolean on, GError **err) {
	g_autofree char *css = on ? lnome_theme_gtk_css(t) : NULL;
	g_autofree char *body = g_strconcat("/* Written by lnome Settings (Appearance → Use in other apps), theme \"",
		t->id ? t->id : LNOME_THEME_DEFAULT, "\". It's written again at every change: put your own CSS in gtk.css. */\n",
		css ? css : "", NULL);
	static const char *const versions[] = {"gtk-3.0", "gtk-4.0"};
	for (size_t i = 0; i < G_N_ELEMENTS(versions); i++) {
		g_autofree char *dir = g_build_filename(g_get_user_config_dir(), versions[i], NULL);
		g_autofree char *path = g_build_filename(dir, "lnome.css", NULL);
		g_autofree char *now = NULL;
		if (!(g_file_get_contents(path, &now, NULL, NULL) && !strcmp(now, body)) && !write_atomic(path, body, err))
			return FALSE;
		if (on && !ensure_import(dir, err))
			return FALSE;
		// GTK 3 only: GTK 4 apps go by GNOME's color-scheme (lnome sets it), and libadwaita warns about
		// this one.
		if (on && i == 0)
			set_dark(dir, t->dark);
	}
	return TRUE;
}

gboolean apps_theme_sync(const char *theme_id, gboolean on, GError **err) {
	LnomeTheme t;
	lnome_theme_load(&t, theme_id);
	gboolean ok = write_theme(&t, on, err);
	lnome_theme_clear(&t);
	return ok;
}
