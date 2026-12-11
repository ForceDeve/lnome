// Other apps in lnome's theme.
//
// GTK 3 (Shotwell, and Chromium browsers set to "GTK" in their Settings → Appearance): lnome is a GTK
// theme of its own, Adwaita with the theme's colours on top, in ~/.local/share/themes, and GNOME's
// gtk-theme setting names it. GTK reads a user's gtk.css only once, when an app starts, but it loads
// the theme again whenever gtk-theme changes: so the theme is kept twice, "lnome" and "lnome-2", and
// each change is written to the one not in use and switched to. Open apps change with it.
//
// GTK 4 apps that use GTK themes get the same, in the theme's gtk-4.0 folder, live. libadwaita apps
// (GNOME Music) don't use GTK themes: they get the theme's named colours in
// ~/.config/gtk-4.0/lnome.css, imported on the first line of gtk.css there (anything else in gtk.css
// comes after, so a person's own tweaks still win), when they start. lnome's own windows pin GTK's
// theme and sit above that file (LNOME_CSS_PRIORITY), so they follow changes live.
#include "settings.h"
#include "../lnome-common/theme.h"
#include <gio/gio.h>
#include <glib/gstdio.h>

#define IMPORT_LINE "@import 'lnome.css'; /* lnome's theme: lnome Settings → Appearance → Use in other apps */\n"
#define GTK3_THEMES {"lnome", "lnome-2"}

static gboolean write_atomic(const char *path, const char *data, GError **err) {
	g_autofree char *dir = g_path_get_dirname(path);
	g_mkdir_with_parents(dir, 0755);
	return g_file_set_contents(path, data, -1, err);
}

static char *read_file(const char *path) {
	char *s = NULL;
	g_file_get_contents(path, &s, NULL, NULL);
	return s;
}

// gtk.css imports lnome.css first; the rest of it is left as it was.
static gboolean ensure_import(const char *dir, GError **err) {
	g_autofree char *path = g_build_filename(dir, "gtk.css", NULL);
	g_autofree char *old = read_file(path);
	if (old && strstr(old, "lnome.css"))
		return TRUE;
	g_autofree char *css = g_strconcat(IMPORT_LINE, old ? old : "", NULL);
	return write_atomic(path, css, err);
}

// GTK 3 used to get lnome.css this way too (2026-12-11): gone, or it would sit above the live theme.
static void drop_gtk3_import(void) {
	g_autofree char *dir = g_build_filename(g_get_user_config_dir(), "gtk-3.0", NULL);
	g_autofree char *path = g_build_filename(dir, "gtk.css", NULL);
	g_autofree char *old = read_file(path);
	g_autofree char *lnome_css = g_build_filename(dir, "lnome.css", NULL);
	g_unlink(lnome_css);
	if (!old || !g_str_has_prefix(old, IMPORT_LINE))
		return;
	const char *rest = old + strlen(IMPORT_LINE);
	if (*rest)
		write_atomic(path, rest, NULL);
	else
		g_unlink(path);
}

// [Settings] gtk-application-prefer-dark-theme in GTK 3's settings.ini, other keys kept.
static void set_dark(gboolean dark) {
	g_autofree char *path = g_build_filename(g_get_user_config_dir(), "gtk-3.0", "settings.ini", NULL);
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

static GSettings *interface_settings(void) {
	GSettingsSchemaSource *src = g_settings_schema_source_get_default();
	g_autoptr(GSettingsSchema) schema =
		src ? g_settings_schema_source_lookup(src, "org.gnome.desktop.interface", TRUE) : NULL;
	return schema ? g_settings_new("org.gnome.desktop.interface") : NULL;
}

// GTK 3: the theme written to whichever of the two isn't in use, then switched to.
static gboolean gtk3_theme(const LnomeTheme *t, const char *css, gboolean on, GError **err) {
	g_autoptr(GSettings) gs = interface_settings();
	if (!gs)
		return TRUE;
	g_autofree char *cur = g_settings_get_string(gs, "gtk-theme");
	const char *names[] = GTK3_THEMES;
	gboolean ours = !strcmp(cur, names[0]) || !strcmp(cur, names[1]);
	if (!on) {
		if (ours) {
			g_settings_set_string(gs, "gtk-theme", "Adwaita");
			g_settings_sync();
		}
		return TRUE;
	}
	g_autofree char *body = g_strdup_printf(
		"/* lnome's theme \"%s\" for GTK 3 apps: written by lnome Settings at every change (Appearance → Use in\n"
		"   other apps). Your own CSS goes in ~/.config/gtk-3.0/gtk.css. */\n"
		"@import url(\"resource:///org/gtk/libgtk/theme/Adwaita/gtk-contained%s.css\");\n%s",
		t->id ? t->id : LNOME_THEME_DEFAULT, t->dark ? "-dark" : "", css);
	// GTK 4 apps that use GTK themes (not libadwaita, not lnome's own: those pin theirs) too.
	g_autofree char *body4 = g_strdup_printf(
		"/* lnome's theme \"%s\" for GTK 4 apps: written by lnome Settings at every change. */\n"
		"@import url(\"resource:///org/gtk/libgtk/theme/Default/Default-%s.css\");\n%s",
		t->id ? t->id : LNOME_THEME_DEFAULT, t->dark ? "dark" : "light", css);
	g_autofree char *themes = g_build_filename(g_get_user_data_dir(), "themes", NULL);
	if (ours) { // already showing it?
		g_autofree char *live = g_build_filename(themes, cur, "gtk-3.0", "gtk.css", NULL);
		g_autofree char *now = read_file(live);
		if (now && !strcmp(now, body))
			return TRUE;
	}
	const char *next = ours && !strcmp(cur, names[0]) ? names[1] : names[0];
	// Both files: GTK loads gtk-dark.css for apps that ask for the dark style.
	static const char *const files[] = {"gtk.css", "gtk-dark.css"};
	for (size_t i = 0; i < G_N_ELEMENTS(files); i++) {
		g_autofree char *path = g_build_filename(themes, next, "gtk-3.0", files[i], NULL);
		g_autofree char *path4 = g_build_filename(themes, next, "gtk-4.0", files[i], NULL);
		if (!write_atomic(path, body, err) || !write_atomic(path4, body4, err))
			return FALSE;
	}
	g_autofree char *index = g_build_filename(themes, next, "index.theme", NULL);
	write_atomic(index,
		"[Desktop Entry]\nType=X-GNOME-Metatheme\nName=lnome\nComment=lnome's theme, written by lnome Settings\n"
		"\n[X-GNOME-Metatheme]\nGtkTheme=lnome\n", NULL);
	g_settings_set_string(gs, "gtk-theme", next);
	g_settings_sync();
	return TRUE;
}

// libadwaita: lnome.css, imported by gtk.css. Only the named colours libadwaita draws with: every GTK 4
// app reads this file (at start, above its own CSS), so rules here would cover apps' own styling.
static gboolean gtk4_css(const LnomeTheme *t, gboolean on, GError **err) {
	g_autofree char *css = lnome_theme_named_colors(t);
	g_autofree char *body = g_strconcat("/* Written by lnome Settings (Appearance → Use in other apps), theme \"",
		t->id ? t->id : LNOME_THEME_DEFAULT, "\". It's written again at every change: put your own CSS in gtk.css. */\n",
		on ? css : "", NULL);
	g_autofree char *dir = g_build_filename(g_get_user_config_dir(), "gtk-4.0", NULL);
	g_autofree char *path = g_build_filename(dir, "lnome.css", NULL);
	g_autofree char *now = read_file(path);
	if (!(now && !strcmp(now, body)) && !write_atomic(path, body, err))
		return FALSE;
	return !on || ensure_import(dir, err);
}

gboolean apps_theme_sync(const char *theme_id, gboolean on, GError **err) {
	LnomeTheme t;
	lnome_theme_load(&t, theme_id);
	g_autofree char *css = lnome_theme_gtk_css(&t);
	drop_gtk3_import();
	if (on)
		set_dark(t.dark);
	gboolean ok = gtk3_theme(&t, css, on, err) && gtk4_css(&t, on, err);
	lnome_theme_clear(&t);
	return ok;
}
