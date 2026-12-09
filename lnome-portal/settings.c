// The Settings portal: what apps can know about the desktop's look, with a signal when it changes.
//   org.freedesktop.appearance — color-scheme (GNOME's dark style switch, which lnome's themes set),
//                                accent-color (lnome's theme), contrast
//   org.gnome.desktop.* ...    — GNOME's settings as they are (GTK apps read fonts, icons, ... here)
// Plain GIO: it answers at login, before anything needs GTK.
#include "portal.h"
#include "../lnome-common/theme.h"

#include <string.h>

#define APPEARANCE "org.freedesktop.appearance"

static const char *const SCHEMAS[] = {
	"org.gnome.desktop.interface", "org.gnome.desktop.a11y", "org.gnome.desktop.a11y.interface",
	"org.gnome.desktop.input-sources", "org.gnome.desktop.privacy", "org.gnome.desktop.sound",
	"org.gnome.desktop.wm.preferences", "org.gnome.settings-daemon.plugins.xsettings",
};

static GSettings *settings[G_N_ELEMENTS(SCHEMAS)]; // NULL if not installed
static char **keys[G_N_ELEMENTS(SCHEMAS)];
static guint8 accent[3];

static GSettings *find(const char *schema) {
	for (gsize i = 0; i < G_N_ELEMENTS(SCHEMAS); i++)
		if (!strcmp(SCHEMAS[i], schema))
			return settings[i];
	return NULL;
}

// ---- appearance ---------------------------------------------------------------------------------

static const char *const APPEARANCE_KEYS[] = {"color-scheme", "accent-color", "contrast"};

static GVariant *appearance(const char *key) {
	if (!strcmp(key, "color-scheme")) {
		GSettings *s = find("org.gnome.desktop.interface");
		g_autofree char *v = s ? g_settings_get_string(s, "color-scheme") : NULL;
		return g_variant_new_uint32(!g_strcmp0(v, "prefer-dark") ? 1 : !g_strcmp0(v, "prefer-light") ? 2 : 0);
	}
	if (!strcmp(key, "accent-color"))
		return g_variant_new("(ddd)", accent[0] / 255.0, accent[1] / 255.0, accent[2] / 255.0);
	if (!strcmp(key, "contrast")) {
		GSettings *s = find("org.gnome.desktop.a11y.interface");
		return g_variant_new_uint32(s && g_settings_get_boolean(s, "high-contrast") ? 1 : 0);
	}
	return NULL;
}

static void changed(const char *ns, const char *key, GVariant *value) {
	g_dbus_connection_emit_signal(bus, NULL, "/org/freedesktop/portal/desktop", "org.freedesktop.impl.portal.Settings",
		"SettingChanged", g_variant_new("(ssv)", ns, key, value), NULL);
}

static void on_setting(GSettings *s, const char *key, gpointer schema) {
	g_autoptr(GVariant) v = g_settings_get_value(s, key);
	changed(schema, key, v);
	if (!strcmp(key, "color-scheme") || !strcmp(key, "high-contrast")) {
		const char *k = *key == 'c' ? "color-scheme" : "contrast";
		changed(APPEARANCE, k, appearance(k));
	}
}

static gboolean read_accent(void) {
	LnomeTheme t;
	lnome_theme_load_current(&t);
	gboolean differs = memcmp(accent, t.accent, 3) != 0;
	memcpy(accent, t.accent, 3);
	lnome_theme_clear(&t);
	return differs;
}

// lnome Settings writes settings.ini after every theme change (a theme's own file before it).
static void on_ini(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent ev, gpointer _) {
	if (read_accent())
		changed(APPEARANCE, "accent-color", appearance("accent-color"));
}

void settings_start(void) {
	GSettingsSchemaSource *src = g_settings_schema_source_get_default();
	for (gsize i = 0; src && i < G_N_ELEMENTS(SCHEMAS); i++) {
		g_autoptr(GSettingsSchema) schema = g_settings_schema_source_lookup(src, SCHEMAS[i], TRUE);
		if (!schema)
			continue;
		settings[i] = g_settings_new(SCHEMAS[i]);
		keys[i] = g_settings_schema_list_keys(schema);
		for (char **k = keys[i]; *k; k++)
			g_variant_unref(g_settings_get_value(settings[i], *k)); // "changed" only fires for keys read
		g_signal_connect(settings[i], "changed", G_CALLBACK(on_setting), (gpointer)SCHEMAS[i]);
	}
	read_accent();
	g_autofree char *ini = g_build_filename(g_get_user_config_dir(), "lnome", "settings.ini", NULL);
	g_autoptr(GFile) f = g_file_new_for_path(ini);
	GFileMonitor *m = g_file_monitor_file(f, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL); // for good
	if (m)
		g_signal_connect(m, "changed", G_CALLBACK(on_ini), NULL);
}

// ---- calls --------------------------------------------------------------------------------------

static gboolean has_key(char **list, const char *key) {
	return list && g_strv_contains((const char *const *)list, key);
}

static GVariant *read_one(const char *ns, const char *key) {
	if (!strcmp(ns, APPEARANCE))
		return appearance(key);
	if (!strcmp(ns, "org.gnome.fontconfig") && !strcmp(key, "serial"))
		return g_variant_new_int32(0);
	for (gsize i = 0; i < G_N_ELEMENTS(SCHEMAS); i++)
		if (!strcmp(SCHEMAS[i], ns) && has_key(keys[i], key))
			return g_settings_get_value(settings[i], key);
	return NULL;
}

// Asked for: nothing in particular, the name itself, or "start.of.name.*".
static gboolean wanted(char **patterns, const char *ns) {
	if (!*patterns)
		return TRUE;
	for (char **p = patterns; *p; p++) {
		size_t n = strlen(*p);
		if (n == 0 || !strcmp(*p, ns) || (g_str_has_suffix(*p, ".*") && !strncmp(*p, ns, n - 1)))
			return TRUE;
	}
	return FALSE;
}

static void add_namespace(GVariantBuilder *out, const char *ns, const char *const *list) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	for (; *list; list++) {
		GVariant *v = g_variant_take_ref(read_one(ns, *list));
		g_variant_builder_add(&b, "{sv}", *list, v);
		g_variant_unref(v);
	}
	g_variant_builder_add(out, "{s@a{sv}}", ns, g_variant_builder_end(&b));
}

void settings_call(const char *method, GVariant *params, GDBusMethodInvocation *inv) {
	if (!strcmp(method, "Read")) {
		const char *ns, *key;
		g_variant_get(params, "(&s&s)", &ns, &key);
		GVariant *v = read_one(ns, key);
		if (!v) {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.portal.Error.NotFound",
				"Requested setting not found");
			return;
		}
		g_variant_take_ref(v);
		g_dbus_method_invocation_return_value(inv, g_variant_new("(v)", v));
		g_variant_unref(v);
		return;
	}
	g_auto(GStrv) patterns = NULL;
	g_variant_get(params, "(^as)", &patterns);
	GVariantBuilder out;
	g_variant_builder_init(&out, G_VARIANT_TYPE("a{sa{sv}}"));
	if (wanted(patterns, APPEARANCE)) {
		const char *list[] = {APPEARANCE_KEYS[0], APPEARANCE_KEYS[1], APPEARANCE_KEYS[2], NULL};
		add_namespace(&out, APPEARANCE, list);
	}
	if (wanted(patterns, "org.gnome.fontconfig"))
		add_namespace(&out, "org.gnome.fontconfig", (const char *const[]){"serial", NULL});
	for (gsize i = 0; i < G_N_ELEMENTS(SCHEMAS); i++)
		if (keys[i] && wanted(patterns, SCHEMAS[i]))
			add_namespace(&out, SCHEMAS[i], (const char *const *)keys[i]);
	g_dbus_method_invocation_return_value(inv, g_variant_new("(a{sa{sv}})", &out));
}
