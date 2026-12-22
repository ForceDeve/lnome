// lnome's theme for its C/GTK apps: FHI's theme files (resources/themes/README.md), the same
// ones lnome-shell reads (lnome-shell/src/theme.rs fills in missing keys by the same rules).
// The theme in use is `[appearance] theme=<id>` in ~/.config/lnome/settings.ini.
//
//   LnomeTheme t;
//   lnome_theme_load_current(&t);
//   char *css = lnome_theme_gtk_css(&t);   // whole-app CSS (lnome Settings)
//   char *def = lnome_theme_defines(&t);   // only @define-color lnome_* (dialog-style.h)
//   lnome_theme_clear(&t);
#pragma once

#include <glib.h>
#include <stdlib.h>
#include <string.h>

#define LNOME_THEME_DEFAULT "gnomelike"

// config.kdl's environment sends apps' file dialogs to the desktop portal. lnome's own programs don't
// ask it anything through GTK: one that did would wait for the portal at login, or be what it waits for.
__attribute__((constructor)) static void lnome_no_gtk_portal(void) {
	g_unsetenv("GTK_USE_PORTAL");
	g_unsetenv("GDK_DEBUG");
}

typedef struct {
	char *id;      // file name without ".ini"
	char *name;    // what the file calls itself, or the id
	char *path;    // NULL for the built-in default
	gboolean dark;
	guint8 bg[3], fg[3], panel[3], accent[3], red[3];
	int radius;    // px, -1 = not set
	int opacity;   // 20..100
} LnomeTheme;

static inline double lnome_theme_luminance(const guint8 c[3]) {
	return (0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]) / 255.0;
}

// `a` moved towards `b` by `t` (0..1).
static inline void lnome_theme_mix(const guint8 a[3], const guint8 b[3], double t, guint8 out[3]) {
	for (int i = 0; i < 3; i++) {
		double v = a[i] + (b[i] - a[i]) * t + 0.5;
		out[i] = (guint8)(v < 0 ? 0 : v > 255 ? 255 : v);
	}
}

static inline gboolean lnome_theme_parse_hex(const char *v, guint8 out[3]) {
	if (!v)
		return FALSE;
	while (*v == ' ' || *v == '\t')
		v++;
	if (*v != '#')
		return FALSE;
	v++;
	size_t n = 0;
	while (g_ascii_isxdigit(v[n]))
		n++;
	if (n == 6 || n == 8) {
		for (int i = 0; i < 3; i++)
			out[i] = (guint8)(g_ascii_xdigit_value(v[2 * i]) * 16 + g_ascii_xdigit_value(v[2 * i + 1]));
		return TRUE;
	}
	if (n == 3 || n == 4) {
		for (int i = 0; i < 3; i++)
			out[i] = (guint8)(g_ascii_xdigit_value(v[i]) * 17);
		return TRUE;
	}
	return FALSE;
}

// "#rrggbb" into `out` (8 bytes).
static inline void lnome_theme_hex(const guint8 c[3], char out[8]) {
	g_snprintf(out, 8, "#%02x%02x%02x", c[0], c[1], c[2]);
}

// A value of the [theme] group without a trailing "# comment" (FHI's examples have them; a
// colour's own '#' comes first, so only a '#' after a space or tab starts one). New string or NULL.
static inline char *lnome_theme_value(GKeyFile *kf, const char *key) {
	char *v = kf ? g_key_file_get_string(kf, "theme", key, NULL) : NULL;
	if (!v)
		return NULL;
	for (char *c = v + 1; *v && *c; c++)
		if (*c == '#' && (c[-1] == ' ' || c[-1] == '\t')) {
			*c = 0;
			break;
		}
	return g_strstrip(v);
}

static inline void lnome_theme_clear(LnomeTheme *t) {
	g_clear_pointer(&t->id, g_free);
	g_clear_pointer(&t->name, g_free);
	g_clear_pointer(&t->path, g_free);
}

// Where <id>.ini is looked for, first wins (NULL-terminated, g_strfreev).
static inline char **lnome_theme_dirs(void) {
	char **d = g_new0(char *, 5);
	d[0] = g_build_filename(g_get_user_config_dir(), "lnome", "themes", NULL);
	d[1] = g_build_filename(g_get_user_config_dir(), "fhi", "themes", NULL);
	d[2] = g_build_filename(g_get_home_dir(), ".local", "lnome", "share", "themes", NULL);
	d[3] = g_strdup("/usr/share/lnome/themes");
	return d;
}

// Fill `t` from the [theme] group of `kf` (NULL: nothing set = the default look). Missing keys:
// text contrasts with the background, the panel is a little darker, accent and red are GNOME's.
static inline void lnome_theme_from_keyfile(LnomeTheme *t, GKeyFile *kf) {
	static const guint8 BG[3] = {38, 38, 44}, BG_LIGHT[3] = {250, 250, 251}, FG[3] = {240, 240, 245},
	                    FG_DARK[3] = {46, 46, 51}, ACCENT[3] = {53, 132, 228}, RED[3] = {224, 27, 36},
	                    BLACK[3] = {0, 0, 0};
	g_autofree char *scheme = lnome_theme_value(kf, "scheme");
	gboolean light = !g_strcmp0(scheme, "light");
	gboolean has_fg = FALSE, has_panel = FALSE;
	memcpy(t->bg, light ? BG_LIGHT : BG, 3);
	memcpy(t->accent, ACCENT, 3);
	memcpy(t->red, RED, 3);
	t->radius = -1;
	t->opacity = 100;
	if (kf) {
		g_autofree char *bg = lnome_theme_value(kf, "window_bg");
		g_autofree char *fg = lnome_theme_value(kf, "window_fg");
		g_autofree char *panel = lnome_theme_value(kf, "panel_bg");
		g_autofree char *acc = lnome_theme_value(kf, "accent");
		g_autofree char *red = lnome_theme_value(kf, "remove");
		lnome_theme_parse_hex(bg, t->bg);
		has_fg = lnome_theme_parse_hex(fg, t->fg);
		has_panel = lnome_theme_parse_hex(panel, t->panel);
		lnome_theme_parse_hex(acc, t->accent);
		lnome_theme_parse_hex(red, t->red);
		g_autofree char *radius = lnome_theme_value(kf, "radius");
		g_autofree char *opacity = lnome_theme_value(kf, "opacity");
		char *end;
		long v;
		if (radius && (v = strtol(radius, &end, 10), end != radius))
			t->radius = CLAMP(v, 0, 40);
		if (opacity && (v = strtol(opacity, &end, 10), end != opacity))
			t->opacity = CLAMP(v, 20, 100);
	}
	if (!g_strcmp0(scheme, "dark"))
		t->dark = TRUE;
	else if (light)
		t->dark = FALSE;
	else
		t->dark = lnome_theme_luminance(t->bg) < 0.5;
	if (!has_fg)
		memcpy(t->fg, lnome_theme_luminance(t->bg) > 0.5 ? FG_DARK : FG, 3);
	if (!has_panel)
		lnome_theme_mix(t->bg, BLACK, t->dark ? 0.37 : 0.06, t->panel);
}

// Load theme `id`; the default look (and FALSE) if there is no such file.
static inline gboolean lnome_theme_load(LnomeTheme *t, const char *id) {
	memset(t, 0, sizeof *t);
	if (!id || !*id)
		id = LNOME_THEME_DEFAULT;
	t->id = g_strdup(id);
	if (!strchr(id, '/')) {
		g_auto(GStrv) dirs = lnome_theme_dirs();
		g_autofree char *file = g_strconcat(id, ".ini", NULL);
		for (char **d = dirs; *d; d++) {
			g_autofree char *path = g_build_filename(*d, file, NULL);
			g_autoptr(GKeyFile) kf = g_key_file_new();
			// Values may carry "# comments" (FHI writes none, the README examples do).
			if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL))
				continue;
			lnome_theme_from_keyfile(t, kf);
			g_autofree char *name = lnome_theme_value(kf, "name");
			t->name = name && *name ? g_strdup(name) : g_strdup(id);
			t->path = g_steal_pointer(&path);
			return TRUE;
		}
	}
	lnome_theme_from_keyfile(t, NULL);
	t->name = g_strdup("GNOME-like");
	return FALSE;
}

// The theme id in settings.ini (a new string).
static inline char *lnome_theme_current_id(void) {
	g_autofree char *ini = g_build_filename(g_get_user_config_dir(), "lnome", "settings.ini", NULL);
	g_autoptr(GKeyFile) kf = g_key_file_new();
	char *id = NULL;
	if (g_key_file_load_from_file(kf, ini, G_KEY_FILE_NONE, NULL))
		id = g_key_file_get_string(kf, "appearance", "theme", NULL);
	if (id)
		g_strstrip(id);
	if (!id || !*id) {
		g_free(id);
		id = g_strdup(LNOME_THEME_DEFAULT);
	}
	return id;
}

static inline gboolean lnome_theme_load_current(LnomeTheme *t) {
	g_autofree char *id = lnome_theme_current_id();
	return lnome_theme_load(t, id);
}

static inline void lnome_theme_free(gpointer p) {
	lnome_theme_clear(p);
	g_free(p);
}

static inline int lnome_theme_by_name(gconstpointer a, gconstpointer b) {
	const LnomeTheme *x = *(LnomeTheme *const *)a, *y = *(LnomeTheme *const *)b;
	return g_utf8_collate(x->name, y->name);
}

// Every theme found (LnomeTheme*, sorted by name; an earlier folder hides a later one's id).
static inline GPtrArray *lnome_theme_list(void) {
	GPtrArray *out = g_ptr_array_new_with_free_func(lnome_theme_free);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_auto(GStrv) dirs = lnome_theme_dirs();
	for (char **d = dirs; *d; d++) {
		g_autoptr(GDir) dir = g_dir_open(*d, 0, NULL);
		const char *f;
		while (dir && (f = g_dir_read_name(dir))) {
			if (!g_str_has_suffix(f, ".ini") || f[0] == '.')
				continue;
			g_autofree char *id = g_strndup(f, strlen(f) - 4);
			if (g_hash_table_contains(seen, id))
				continue;
			LnomeTheme *t = g_new0(LnomeTheme, 1);
			if (lnome_theme_load(t, id)) {
				g_hash_table_add(seen, g_strdup(id));
				g_ptr_array_add(out, t);
			} else {
				lnome_theme_free(t);
			}
		}
	}
	g_ptr_array_sort(out, lnome_theme_by_name);
	return out;
}

// The corners of buttons and lists.
static inline int lnome_theme_radius(const LnomeTheme *t) {
	return t->radius >= 0 ? t->radius : 8;
}

// How see-through the text colour is as a button's or a header bar's border.
#define LNOME_BORDER_ALPHA 0.12

// A button's colours: as it is (lists and entries, too), hovered, pressed (troughs, too).
static inline void lnome_theme_button(const LnomeTheme *t, guint8 normal[3], guint8 hover[3], guint8 pressed[3]) {
	lnome_theme_mix(t->bg, t->fg, 0.07, normal);
	lnome_theme_mix(t->bg, t->fg, 0.13, hover);
	lnome_theme_mix(t->bg, t->fg, 0.22, pressed);
}

// @define-color lnome_bg / lnome_fg / lnome_panel / lnome_accent / lnome_on_accent / lnome_red.
static inline char *lnome_theme_defines(const LnomeTheme *t) {
	char bg[8], fg[8], panel[8], acc[8], red[8];
	lnome_theme_hex(t->bg, bg);
	lnome_theme_hex(t->fg, fg);
	lnome_theme_hex(t->panel, panel);
	lnome_theme_hex(t->accent, acc);
	lnome_theme_hex(t->red, red);
	return g_strdup_printf("@define-color lnome_bg %s;\n@define-color lnome_fg %s;\n@define-color lnome_panel %s;\n"
	                       "@define-color lnome_accent %s;\n@define-color lnome_on_accent %s;\n@define-color lnome_red %s;\n",
	                       bg, fg, panel, acc, lnome_theme_luminance(t->accent) > 0.62 ? "#1e1e1e" : "#ffffff", red);
}

// lnome's own GTK windows style themselves at this priority: above ~/.config/gtk-4.0/gtk.css (GTK's
// USER priority, 800), where lnome puts the theme for other apps and which GTK reads only at start, so
// lnome's windows follow theme changes as they happen. (Call lnome_theme_pin_gtk() too.)
#define LNOME_CSS_PRIORITY 801

// GTK's and libadwaita's named colours for theme `t`, as @define-color lines.
static inline char *lnome_theme_named_colors(const LnomeTheme *t) {
	static const guint8 BLACK[3] = {0, 0, 0};
	char w[8], f[8], p[8], a[8], r[8], b1[8], sel[8];
	guint8 m[3];
	lnome_theme_hex(t->bg, w);
	lnome_theme_hex(t->fg, f);
	lnome_theme_hex(t->panel, p);
	lnome_theme_hex(t->accent, a);
	lnome_theme_hex(t->red, r);
	lnome_theme_mix(t->bg, t->fg, 0.07, m);
	lnome_theme_hex(m, b1);
	lnome_theme_mix(t->accent, BLACK, t->dark ? 0.35 : 0.0, m);
	lnome_theme_hex(m, sel);
	const char *af = lnome_theme_luminance(t->accent) > 0.62 ? "#1e1e1e" : "#ffffff";
	const char *names[][2] = {
		{"window_bg_color", w}, {"window_fg_color", f}, {"view_bg_color", p}, {"view_fg_color", f},
		{"headerbar_bg_color", w}, {"headerbar_fg_color", f}, {"headerbar_backdrop_color", w},
		{"popover_bg_color", w}, {"popover_fg_color", f}, {"dialog_bg_color", w}, {"dialog_fg_color", f},
		{"card_bg_color", b1}, {"card_fg_color", f}, {"accent_bg_color", a}, {"accent_color", a},
		{"accent_fg_color", af}, {"destructive_bg_color", r}, {"destructive_color", r}, {"theme_bg_color", w},
		{"theme_fg_color", f}, {"theme_base_color", b1}, {"theme_text_color", f}, {"theme_selected_bg_color", sel},
		{"theme_selected_fg_color", af},
	};
	GString *s = g_string_new(NULL);
	for (size_t i = 0; i < G_N_ELEMENTS(names); i++)
		g_string_append_printf(s, "@define-color %s %s;\n", names[i][0], names[i][1]);
	return g_string_free(s, FALSE);
}

// CSS for a whole GTK app: GTK's named colours redefined (themes that use them follow), plus rules
// with the real colours for themes that bake theirs in (GTK 4.8's Adwaita does). Set
// gtk-application-prefer-dark-theme to t->dark as well, so anything not covered matches.
static inline char *lnome_theme_gtk_css(const LnomeTheme *t) {
	static const guint8 BLACK[3] = {0, 0, 0};
	char w[8], f[8], p[8], a[8], r[8], b1[8], b2[8], b3[8], sel[8];
	guint8 m[3];
	lnome_theme_hex(t->bg, w);
	lnome_theme_hex(t->fg, f);
	lnome_theme_hex(t->panel, p);
	lnome_theme_hex(t->accent, a);
	lnome_theme_hex(t->red, r);
	guint8 btn[3][3];
	lnome_theme_button(t, btn[0], btn[1], btn[2]);
	lnome_theme_hex(btn[0], b1);
	lnome_theme_hex(btn[1], b2);
	lnome_theme_hex(btn[2], b3);
	lnome_theme_mix(t->accent, BLACK, t->dark ? 0.35 : 0.0, m);
	lnome_theme_hex(m, sel);
	const char *af = lnome_theme_luminance(t->accent) > 0.62 ? "#1e1e1e" : "#ffffff";
	int rad = lnome_theme_radius(t);
	GString *s = g_string_new(NULL);
	g_autofree char *defs = lnome_theme_defines(t);
	g_string_append(s, defs);
	g_autofree char *named = lnome_theme_named_colors(t);
	g_string_append(s, named);
	g_string_append_printf(s,
		"window, window.background { background-color: %s; color: %s; }\n"
		"headerbar { background: %s; color: %s; box-shadow: none; border-color: alpha(%s, 0.12); }\n"
		"popover > contents, popover > arrow { background-color: %s; color: %s; border-color: alpha(%s, 0.16); }\n"
		"tooltip.background { background-color: %s; color: %s; }\n"
		"label.dim-label, .dim-label { color: alpha(%s, 0.6); }\n"
		"separator { background-color: alpha(%s, 0.12); }\n"
		"scrollbar slider { background-color: alpha(%s, 0.35); }\n"
		"list, listview, .view, textview > text, scrolledwindow > viewport, stack { background-color: transparent; color: %s; }\n"
		"list.boxed-list, .boxed-list, frame > list, list.content { background-color: %s; border-radius: %dpx;"
		" border: 1px solid alpha(%s, 0.08); }\n"
		"list > row:hover, listview > row:hover { background-color: alpha(%s, 0.05); }\n"
		"list > row:selected, listview > row:selected, .navigation-sidebar > row:selected"
		" { background-color: alpha(%s, 0.28); color: %s; }\n"
		"button { background: %s; background-image: none; color: %s; border-color: alpha(%s, 0.12);"
		" box-shadow: none; text-shadow: none; border-radius: %dpx; }\n"
		"button:hover { background: %s; }\n"
		"button:active, button:checked { background: %s; }\n"
		"button:disabled { color: alpha(%s, 0.4); }\n"
		"button.flat { background: transparent; border-color: transparent; }\n"
		"button.flat:hover { background: alpha(%s, 0.08); }\n"
		"button.suggested-action { background: %s; color: %s; }\n"
		"button.destructive-action { background: %s; color: #ffffff; }\n"
		"entry, spinbutton, dropdown > button, combobox > box > button { background: %s; color: %s;"
		" border-color: alpha(%s, 0.12); box-shadow: none; border-radius: %dpx; }\n"
		"entry:focus-within, spinbutton:focus-within { box-shadow: inset 0 0 0 2px alpha(%s, 0.8); }\n"
		"spinbutton > button { background: transparent; border: none; }\n"
		"switch { background-color: %s; background-image: none; border-color: transparent; }\n"
		"switch:checked { background-color: %s; color: %s; }\n"
		"switch slider { background-color: #ffffff; background-image: none; border-color: alpha(#000000, 0.15); }\n"
		"scale trough { background-color: %s; background-image: none; }\n"
		"scale highlight, progressbar progress { background-color: %s; background-image: none; }\n"
		"check, radio { background-color: %s; background-image: none; border-color: alpha(%s, 0.3); }\n"
		"check:checked, radio:checked { background-color: %s; color: %s; border-color: %s; }\n"
		"selection, text selection, label selection { background-color: alpha(%s, 0.4); }\n"
		"link, label link { color: %s; }\n",
		w, f, w, f, f, w, f, f, w, f, f, f, f, f, b1, rad, f, f, a, f,
		b1, f, f, rad, b2, b3, f, f, a, af, r,
		b1, f, f, rad, a, b3, a, af, b3, a, b1, f, a, af, a, a, a);
	// Unfocused windows (GTK's :backdrop state): Adwaita has its own, more specific :backdrop rules,
	// which won over the rules above as soon as a window lost focus, so apps flipped back to
	// Adwaita's colours. The same theme colours here, text and buttons a little dimmer (as GNOME
	// does) so the focused window still stands out.
	g_string_append_printf(s,
		"window:backdrop, window.background:backdrop { background-color: %s; color: alpha(%s, 0.8); }\n"
		"headerbar:backdrop { background: %s; color: alpha(%s, 0.7); box-shadow: none; border-color: alpha(%s, 0.12); }\n"
		"label:backdrop { color: inherit; }\n"
		"label.dim-label:backdrop, .dim-label:backdrop { color: alpha(%s, 0.5); }\n"
		"list:backdrop, listview:backdrop, .view:backdrop, textview > text:backdrop, scrolledwindow > viewport:backdrop,"
		" stack:backdrop { background-color: transparent; color: alpha(%s, 0.8); }\n"
		"list.boxed-list:backdrop, .boxed-list:backdrop, frame > list:backdrop, list.content:backdrop"
		" { background-color: %s; border-color: alpha(%s, 0.06); }\n"
		"list > row:selected:backdrop, listview > row:selected:backdrop, .navigation-sidebar > row:selected:backdrop"
		" { background-color: alpha(%s, 0.18); color: alpha(%s, 0.8); }\n"
		"button:backdrop { background: %s; background-image: none; color: alpha(%s, 0.7); border-color: alpha(%s, 0.1);"
		" box-shadow: none; text-shadow: none; }\n"
		"button:active:backdrop, button:checked:backdrop { background: %s; }\n"
		"button:disabled:backdrop { color: alpha(%s, 0.3); }\n"
		"button.flat:backdrop { background: transparent; border-color: transparent; }\n"
		"button.suggested-action:backdrop { background: %s; color: %s; }\n"
		"button.destructive-action:backdrop { background: %s; color: #ffffff; }\n"
		"entry:backdrop, spinbutton:backdrop, dropdown > button:backdrop, combobox > box > button:backdrop"
		" { background: %s; color: alpha(%s, 0.8); border-color: alpha(%s, 0.1); box-shadow: none; }\n"
		"switch:backdrop { background-color: %s; background-image: none; border-color: transparent; }\n"
		"switch:checked:backdrop { background-color: %s; color: %s; }\n"
		"switch slider:backdrop { background-color: #ffffff; background-image: none; }\n"
		"scale trough:backdrop { background-color: %s; background-image: none; }\n"
		"scale highlight:backdrop, progressbar progress:backdrop { background-color: %s; background-image: none; }\n"
		"check:backdrop, radio:backdrop { background-color: %s; background-image: none; border-color: alpha(%s, 0.25); }\n"
		"check:checked:backdrop, radio:checked:backdrop { background-color: %s; color: %s; border-color: %s; }\n"
		"selection:backdrop, text selection:backdrop, label selection:backdrop { background-color: alpha(%s, 0.3); }\n"
		"stacksidebar:backdrop, stacksidebar list:backdrop, .navigation-sidebar:backdrop, .sidebar:backdrop"
		" { background-color: %s; color: alpha(%s, 0.8); }\n",
		w, f, w, f, f, f, f, b1, f, a, f,
		b1, f, f, b3, f, a, af, r,
		b1, f, f, b3, a, af, b3, a, b1, f, a, af, a, a,
		p, f);
	// Sidebars (lnome Settings' page list): the theme's panel colour, not GTK's fixed grey.
	g_string_append_printf(s,
		"stacksidebar, stacksidebar list, .navigation-sidebar, .sidebar { background-color: %s; color: %s; }\n",
		p, f);
	return g_string_free(s, FALSE);
}
