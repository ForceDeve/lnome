// What apps ask of the desktop itself: not to sleep or lock (Inhibit), running in the background and
// at login (Background), what the Privacy page turned off (Lockdown), and a new e-mail (Email).
#include "portal.h"

#include <glib/gstdio.h>
#include <string.h>

// ---- Inhibit ------------------------------------------------------------------------------------

// lnome-dialogs keeps these (and passes idle ones on to niri and swayidle).
#define SM "org.gnome.SessionManager"
#define SM_PATH "/org/gnome/SessionManager"

typedef struct {
	guint reg, cookie;
	gboolean over;
} Hold;

static void let_go(Hold *h) {
	if (h->cookie)
		g_dbus_connection_call(bus, SM, SM_PATH, SM, "Uninhibit", g_variant_new("(u)", h->cookie), NULL,
			G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
	g_free(h);
}

static void on_hold_method(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *method, GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
	Hold *h = data;
	g_dbus_method_invocation_return_value(inv, NULL);
	g_dbus_connection_unregister_object(bus, h->reg);
	h->over = TRUE;
	if (h->cookie != G_MAXUINT) // else on_inhibited() ends it
		let_go(h);
}

static void on_inhibited(GObject *src, GAsyncResult *res, gpointer data) {
	Hold *h = data;
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(bus, res, &err);
	h->cookie = 0;
	if (v)
		g_variant_get(v, "(u)", &h->cookie);
	else
		g_warning("inhibit: %s", err->message);
	if (h->over)
		let_go(h);
}

// Apps that watch the session: is the screen locked?
static gboolean locked;
static GPtrArray *monitors; // Session

static void tell_monitor(gpointer s, gpointer _) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", "screensaver-active", g_variant_new_boolean(locked));
	g_variant_builder_add(&b, "{sv}", "session-state", g_variant_new_uint32(1)); // running
	portal_emit("Inhibit", "StateChanged", g_variant_new("(oa{sv})", ((Session *)s)->path, &b));
}

static gboolean tell_new_monitor(gpointer path) {
	Session *s = session_find(path);
	if (s)
		tell_monitor(s, NULL);
	return G_SOURCE_REMOVE;
}

static void on_login_changed(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *signal, GVariant *params, gpointer _) {
	g_autoptr(GVariant) changed = g_variant_get_child_value(params, 1);
	gboolean now;
	if (!g_variant_lookup(changed, "LockedHint", "b", &now) || now == locked)
		return;
	locked = now;
	g_ptr_array_foreach(monitors, tell_monitor, NULL);
}

static void watch_lock(void) {
	if (monitors)
		return;
	monitors = g_ptr_array_new();
	GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
	g_autoptr(GVariant) v = sys ? g_dbus_connection_call_sync(sys, "org.freedesktop.login1",
		"/org/freedesktop/login1/user/self", "org.freedesktop.DBus.Properties", "Get",
		g_variant_new("(ss)", "org.freedesktop.login1.User", "Display"), G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE,
		2000, NULL, NULL) : NULL;
	if (!v)
		return;
	g_autoptr(GVariant) box = NULL;
	const char *path;
	g_variant_get(v, "(v)", &box);
	g_variant_get(box, "(&s&o)", NULL, &path);
	g_dbus_connection_signal_subscribe(sys, "org.freedesktop.login1", "org.freedesktop.DBus.Properties",
		"PropertiesChanged", path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_login_changed, NULL, NULL);
}

static void monitor_closed(Session *s) {
	g_ptr_array_remove_fast(monitors, s);
}

void inhibit_call(const char *method, GVariant *params, GDBusMethodInvocation *inv) {
	const char *handle, *path, *app_id;
	if (!strcmp(method, "CreateMonitor")) {
		g_variant_get(params, "(&o&o&s&s)", &handle, &path, &app_id, NULL);
		gboolean ok = !session_find(path);
		if (ok) {
			watch_lock();
			g_ptr_array_add(monitors, session_new(path, monitor_closed));
			g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, tell_new_monitor, g_strdup(path), g_free); // after the answer
		}
		g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", ok ? RESPONSE_OK : RESPONSE_FAILED));
		return;
	}
	if (!strcmp(method, "QueryEndResponse")) { // only after "session-state" 2, which lnome doesn't send
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}
	static const GDBusInterfaceVTable vtable = {on_hold_method, NULL, NULL, {0}};
	guint flags;
	g_autoptr(GVariant) opts = NULL;
	g_variant_get(params, "(&o&s&su@a{sv})", &handle, &app_id, NULL, &flags, &opts);
	const char *reason = "";
	g_variant_lookup(opts, "reason", "&s", &reason);
	Hold *h = g_new0(Hold, 1);
	h->cookie = G_MAXUINT; // asked for
	h->reg = g_dbus_connection_register_object(bus, handle, request_interface(), &vtable, h, NULL, NULL);
	// The portal's flags are the session manager's.
	g_dbus_connection_call(bus, SM, SM_PATH, SM, "Inhibit", g_variant_new("(susu)", app_id, 0, reason, flags),
		G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_inhibited, h);
	g_dbus_method_invocation_return_value(inv, NULL);
}

// ---- Background ---------------------------------------------------------------------------------

static void on_windows(GObject *src, GAsyncResult *res, gpointer inv) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(bus, res, &err);
	if (!v) {
		g_dbus_method_invocation_return_gerror(inv, err);
		return;
	}
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GVariantIter) it = NULL;
	GVariantBuilder b;
	GVariant *props;
	g_variant_get(v, "(a{ta{sv}})", &it);
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	while (g_variant_iter_loop(it, "{t@a{sv}}", NULL, &props)) {
		char *app = NULL;
		if (!g_variant_lookup(props, "app-id", "s", &app))
			continue;
		if (g_str_has_suffix(app, ".desktop"))
			app[strlen(app) - 8] = 0;
		if (!*app || !strcmp(app, "rs.bxt.niri")) // niri's stand-in for a shared window
			g_free(app);
		else if (g_hash_table_add(seen, app)) // takes it
			g_variant_builder_add(&b, "{sv}", app, g_variant_new_uint32(1)); // has a window
	}
	g_dbus_method_invocation_return_value(inv, g_variant_new("(a{sv})", &b));
}

static gboolean set_autostart(const char *app_id, gboolean on, char **argv, gboolean dbus, GError **err) {
	if (!*app_id || strchr(app_id, '/'))
		return FALSE;
	g_autofree char *file = g_strconcat(app_id, ".desktop", NULL);
	g_autofree char *dir = g_build_filename(g_get_user_config_dir(), "autostart", NULL);
	g_autofree char *path = g_build_filename(dir, file, NULL);
	if (!on)
		return g_unlink(path) == 0 || !g_file_test(path, G_FILE_TEST_EXISTS);
	g_autofree char *name = ui_app_name(app_id);
	g_autoptr(GString) exec = g_string_new(NULL);
	for (char **a = argv; *a; a++) {
		// Desktop files have their own quoting: these four in double quotes, and % doubled.
		g_string_append(exec, a == argv ? "\"" : " \"");
		for (const char *c = *a; *c; c++) {
			if (strchr("\"`$\\", *c))
				g_string_append_c(exec, '\\');
			else if (*c == '%')
				g_string_append_c(exec, '%');
			g_string_append_c(exec, *c);
		}
		g_string_append_c(exec, '"');
	}
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_set_string(kf, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_TYPE, "Application");
	g_key_file_set_string(kf, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_NAME, name);
	g_key_file_set_string(kf, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_EXEC, exec->str);
	g_key_file_set_string(kf, G_KEY_FILE_DESKTOP_GROUP, "X-Flatpak", app_id);
	if (dbus)
		g_key_file_set_boolean(kf, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_DBUS_ACTIVATABLE, TRUE);
	g_mkdir_with_parents(dir, 0755);
	return g_key_file_save_to_file(kf, path, err);
}

void background_call(const char *method, GVariant *params, GDBusMethodInvocation *inv) {
	if (!strcmp(method, "GetAppState")) {
		g_dbus_connection_call(bus, "org.gnome.Shell.Introspect", "/org/gnome/Shell/Introspect",
			"org.gnome.Shell.Introspect", "GetWindows", NULL, G_VARIANT_TYPE("(a{ta{sv}})"), G_DBUS_CALL_FLAGS_NONE, 5000,
			NULL, on_windows, inv);
		return;
	}
	if (!strcmp(method, "NotifyBackground")) {
		// Running without a window is fine (chat, music); Settings → Apps has a switch for each app.
		const char *handle;
		g_variant_get(params, "(&o&s&s)", &handle, NULL, NULL);
		GVariantBuilder b;
		g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&b, "{sv}", "result", g_variant_new_uint32(1));
		request_finish(request_new(inv, handle), RESPONSE_OK, g_variant_builder_end(&b));
		return;
	}
	const char *app_id;
	gboolean on;
	guint flags;
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) err = NULL;
	g_variant_get(params, "(&sb^asu)", &app_id, &on, &argv, &flags);
	gboolean ok = set_autostart(app_id, on, argv, flags & 1, &err);
	if (err)
		g_warning("autostart: %s", err->message);
	g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", on && ok));
}

// ---- Lockdown -----------------------------------------------------------------------------------

static const struct {
	const char *prop, *schema, *key;
	gboolean inverted;

} LOCKS[] = {
	{"disable-printing", "org.gnome.desktop.lockdown", "disable-printing", FALSE},
	{"disable-save-to-disk", "org.gnome.desktop.lockdown", "disable-save-to-disk", FALSE},
	{"disable-application-handlers", "org.gnome.desktop.lockdown", "disable-application-handlers", FALSE},
	{"disable-location", "org.gnome.system.location", "enabled", TRUE},
	{"disable-camera", "org.gnome.desktop.privacy", "disable-camera", FALSE},
	{"disable-microphone", "org.gnome.desktop.privacy", "disable-microphone", FALSE},
	{"disable-sound-output", "org.gnome.desktop.privacy", "disable-sound-output", FALSE},
};
static GSettings *lock_settings[G_N_ELEMENTS(LOCKS)];

static gboolean lock_value(gsize i) {
	return lock_settings[i] && g_settings_get_boolean(lock_settings[i], LOCKS[i].key) != LOCKS[i].inverted;
}

GVariant *lockdown_get(const char *prop) {
	for (gsize i = 0; i < G_N_ELEMENTS(LOCKS); i++)
		if (!strcmp(prop, LOCKS[i].prop))
			return g_variant_new_boolean(lock_value(i));
	return g_variant_new_boolean(FALSE);
}

void lockdown_set(const char *prop, gboolean on) {
	for (gsize i = 0; i < G_N_ELEMENTS(LOCKS); i++)
		if (!strcmp(prop, LOCKS[i].prop) && lock_settings[i])
			g_settings_set_boolean(lock_settings[i], LOCKS[i].key, on != LOCKS[i].inverted);
}

static void on_lock_changed(GSettings *s, const char *key, gpointer i) {
	const char *prop = LOCKS[GPOINTER_TO_SIZE(i)].prop;
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", prop, lockdown_get(prop));
	g_dbus_connection_emit_signal(bus, NULL, "/org/freedesktop/portal/desktop", "org.freedesktop.DBus.Properties",
		"PropertiesChanged", g_variant_new("(sa{sv}as)", "org.freedesktop.impl.portal.Lockdown", &b, NULL), NULL);
}

void lockdown_start(void) {
	GSettingsSchemaSource *source = g_settings_schema_source_get_default();
	for (gsize i = 0; i < G_N_ELEMENTS(LOCKS) && source; i++) {
		g_autoptr(GSettingsSchema) schema = g_settings_schema_source_lookup(source, LOCKS[i].schema, TRUE);
		if (!schema || !g_settings_schema_has_key(schema, LOCKS[i].key))
			continue;
		lock_settings[i] = g_settings_new(LOCKS[i].schema);
		g_autofree char *signal = g_strconcat("changed::", LOCKS[i].key, NULL);
		g_signal_connect(lock_settings[i], signal, G_CALLBACK(on_lock_changed), GSIZE_TO_POINTER(i));
		lock_value(i); // a key that was never read sends no changes
	}
}

// ---- Email --------------------------------------------------------------------------------------

static void mail_part(GString *s, const char *name, const char *value) {
	g_autofree char *esc = g_uri_escape_string(value, NULL, FALSE);
	g_string_append_printf(s, "%c%s=%s", strchr(s->str, '?') ? '&' : '?', name, esc);
}

void email_call(GVariant *params, GDBusMethodInvocation *inv) {
	const char *handle, *text;
	g_autoptr(GVariant) opts = NULL;
	g_variant_get(params, "(&o&s&s@a{sv})", &handle, NULL, NULL, &opts);
	Request *r = request_new(inv, handle);

	g_autoptr(GString) to = g_string_new(NULL);
	g_auto(GStrv) addresses = NULL;
	if (g_variant_lookup(opts, "address", "&s", &text))
		g_string_append_uri_escaped(to, text, "@", FALSE);
	g_variant_lookup(opts, "addresses", "^as", &addresses);
	for (char **a = addresses; a && *a; a++) {
		if (to->len)
			g_string_append_c(to, ',');
		g_string_append_uri_escaped(to, *a, "@", FALSE);
	}
	g_autoptr(GString) uri = g_string_new("mailto:");
	g_string_append(uri, to->str);
	static const struct { const char *option, *field; } LISTS[] = {
		{"cc", "cc"}, {"bcc", "bcc"}, {"attachments", "attach"}};
	for (gsize i = 0; i < G_N_ELEMENTS(LISTS); i++) {
		g_auto(GStrv) list = NULL;
		g_variant_lookup(opts, LISTS[i].option, "^as", &list);
		for (char **a = list; a && *a; a++)
			mail_part(uri, LISTS[i].field, *a);
	}
	if (g_variant_lookup(opts, "subject", "&s", &text))
		mail_part(uri, "subject", text);
	if (g_variant_lookup(opts, "body", "&s", &text))
		mail_part(uri, "body", text);
	g_autoptr(GError) err = NULL;
	gboolean ok = g_app_info_launch_default_for_uri(uri->str, NULL, &err);
	if (!ok)
		g_warning("e-mail: %s", err->message);
	request_finish(r, ok ? RESPONSE_OK : RESPONSE_FAILED, NULL);
}
