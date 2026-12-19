// The Notification portal: sandboxed apps' notifications, shown by lnome-notifyd like everybody's.
#include "portal.h"

#include <glib/gstdio.h>
#include <string.h>

#define NOTIFYD "org.freedesktop.Notifications"
#define NOTIFYD_PATH "/org/freedesktop/Notifications"

typedef struct {
	char *app_id, *id;
	guint32 number;           // lnome-notifyd's, 0 until it has answered
	GHashTable *actions;      // "default", "0", "1"...: Action
	char *icon_file;
} Note;

typedef struct {
	char *name;
	GVariant *target;
} Action;

static GPtrArray *notes; // the ones on screen or in the list

gboolean notify_busy(void) {
	return notes && notes->len;
}

static void action_free(gpointer p) {
	Action *a = p;
	g_free(a->name);
	g_clear_pointer(&a->target, g_variant_unref);
	g_free(a);
}

static void note_free(gpointer p) {
	Note *n = p;
	g_free(n->app_id);
	g_free(n->id);
	g_hash_table_unref(n->actions);
	if (n->icon_file)
		g_unlink(n->icon_file);
	g_free(n->icon_file);
	g_free(n);
}

static Note *find_note(const char *app_id, const char *id) {
	for (guint i = 0; i < notes->len; i++) {
		Note *n = notes->pdata[i];
		if (!strcmp(n->app_id, app_id) && !strcmp(n->id, id))
			return n;
	}
	return NULL;
}

static Note *by_number(guint32 number) {
	for (guint i = 0; i < notes->len; i++)
		if (((Note *)notes->pdata[i])->number == number)
			return notes->pdata[i];
	return NULL;
}

// ---- clicks -------------------------------------------------------------------------------------

// "app." actions and a plain click go to the app itself (it's started if needed), like GTK apps
// expect; the others to the portal, which tells the app.
static void run_action(Note *n, const char *key) {
	Action *a = g_hash_table_lookup(n->actions, key);
	GVariantBuilder args;
	g_variant_builder_init(&args, G_VARIANT_TYPE("av"));
	if (a && a->target)
		g_variant_builder_add(&args, "v", a->target);
	GVariant *params = g_variant_ref_sink(g_variant_builder_end(&args));

	if (!a || g_str_has_prefix(a->name, "app.")) {
		g_autofree char *path = g_strdup_printf("/%s", n->app_id);
		for (char *c = path; *c; c++)
			*c = *c == '.' ? '/' : *c == '-' ? '_' : *c;
		GVariant *none = g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0);
		g_autoptr(GDesktopAppInfo) info = ui_app_info(n->app_id);
		if (a)
			g_dbus_connection_call(bus, n->app_id, path, "org.freedesktop.Application", "ActivateAction",
				g_variant_new("(s@av@a{sv})", a->name + 4, params, none), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
		else if (info)
			g_app_info_launch(G_APP_INFO(info), NULL, NULL, NULL);
		if (!a)
			g_variant_unref(g_variant_ref_sink(none));
	} else {
		portal_emit("Notification", "ActionInvoked", g_variant_new("(sss@av)", n->app_id, n->id, a->name, params));
	}
	g_variant_unref(params);
}

static void on_signal(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *signal,
	GVariant *params, gpointer _) {
	guint32 number;
	if (!strcmp(signal, "ActionInvoked") && g_variant_is_of_type(params, G_VARIANT_TYPE("(us)"))) {
		const char *key;
		g_variant_get(params, "(u&s)", &number, &key);
		Note *n = by_number(number);
		if (n)
			run_action(n, key);
	} else if (!strcmp(signal, "NotificationClosed") && g_variant_is_of_type(params, G_VARIANT_TYPE("(uu)"))) {
		g_variant_get(params, "(uu)", &number, NULL);
		Note *n = number ? by_number(number) : NULL;
		if (n)
			g_ptr_array_remove(notes, n);
	}
}

// ---- showing ------------------------------------------------------------------------------------

typedef struct {
	char *app_id, *id;
} Key;

static void on_shown(GObject *src, GAsyncResult *res, gpointer data) {
	g_autofree Key *k = data;
	g_autofree char *app_id = k->app_id, *id = k->id;
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(bus, res, &err);
	if (!v) {
		g_warning("notifications: %s", err->message);
		return;
	}
	guint32 number;
	g_variant_get(v, "(u)", &number);
	Note *n = find_note(app_id, id);
	if (n)
		n->number = number;
	else // taken back in the meantime
		g_dbus_connection_call(bus, NOTIFYD, NOTIFYD_PATH, NOTIFYD, "CloseNotification", g_variant_new("(u)", number), NULL,
			G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

// The icon's name or file, for notifyd.
static char *icon_text(Note *n, GVariant *v) {
	g_autoptr(GIcon) icon = v ? g_icon_deserialize(v) : NULL;
	if (G_IS_THEMED_ICON(icon))
		return g_strdup(g_themed_icon_get_names(G_THEMED_ICON(icon))[0]);
	if (G_IS_BYTES_ICON(icon)) {
		gsize len;
		const void *data = g_bytes_get_data(g_bytes_icon_get_bytes(G_BYTES_ICON(icon)), &len);
		g_autofree char *dir = g_build_filename(g_get_user_runtime_dir(), "lnome-portal", NULL);
		g_mkdir_with_parents(dir, 0700);
		g_autofree char *hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256, data, len);
		n->icon_file = g_strdup_printf("%s/%.16s-%u", dir, hash, g_random_int());
		if (g_file_set_contents(n->icon_file, data, (gssize)len, NULL))
			return g_strdup(n->icon_file);
	}
	return NULL;
}

static void add_action(Note *n, GVariantBuilder *b, const char *key, const char *label, const char *name, GVariant *target) {
	Action *a = g_new0(Action, 1);
	a->name = g_strdup(name);
	a->target = target ? g_variant_ref(target) : NULL;
	g_hash_table_insert(n->actions, g_strdup(key), a);
	g_variant_builder_add(b, "s", key);
	g_variant_builder_add(b, "s", label);
}

static void add(const char *app_id, const char *id, GVariant *note) {
	guint32 replaces = 0;
	Note *old = find_note(app_id, id);
	if (old) {
		replaces = old->number;
		g_ptr_array_remove(notes, old);
	}
	Note *n = g_new0(Note, 1);
	n->app_id = g_strdup(app_id);
	n->id = g_strdup(id);
	n->actions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, action_free);
	g_ptr_array_add(notes, n);

	const char *title = "", *body = "", *priority = "normal", *name;
	g_variant_lookup(note, "title", "&s", &title);
	g_variant_lookup(note, "body", "&s", &body);
	g_variant_lookup(note, "priority", "&s", &priority);
	g_autoptr(GVariant) icon_v = g_variant_lookup_value(note, "icon", NULL);
	g_autofree char *icon = icon_text(n, icon_v), *app = ui_app_name(app_id);

	GVariantBuilder actions, hints;
	g_variant_builder_init(&actions, G_VARIANT_TYPE_STRING_ARRAY);
	if (g_variant_lookup(note, "default-action", "&s", &name)) {
		g_autoptr(GVariant) target = g_variant_lookup_value(note, "default-action-target", NULL);
		add_action(n, &actions, "default", "", name, target);
	} else {
		g_variant_builder_add(&actions, "s", "default"); // opens the app
		g_variant_builder_add(&actions, "s", "");
	}
	g_autoptr(GVariant) buttons = g_variant_lookup_value(note, "buttons", G_VARIANT_TYPE("aa{sv}"));
	for (gsize i = 0; buttons && i < g_variant_n_children(buttons); i++) {
		g_autoptr(GVariant) b = g_variant_get_child_value(buttons, i), target = g_variant_lookup_value(b, "target", NULL);
		const char *label;
		char key[16];
		g_snprintf(key, sizeof key, "%u", (guint)i);
		if (g_variant_lookup(b, "label", "&s", &label) && g_variant_lookup(b, "action", "&s", &name))
			add_action(n, &actions, key, label, name, target);
	}
	guint8 urgency = !strcmp(priority, "low") ? 0 : !strcmp(priority, "urgent") ? 2 : 1;
	g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string(app_id));
	g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(urgency));
	if (icon)
		g_variant_builder_add(&hints, "{sv}", "image-path", g_variant_new_string(icon));
	g_autoptr(GDesktopAppInfo) info = ui_app_info(app_id);
	GIcon *app_icon = info ? g_app_info_get_icon(G_APP_INFO(info)) : NULL;
	g_autofree char *app_icon_name = app_icon ? g_icon_to_string(app_icon) : NULL;

	Key *k = g_new0(Key, 1);
	k->app_id = g_strdup(app_id);
	k->id = g_strdup(id);
	g_dbus_connection_call(bus, NOTIFYD, NOTIFYD_PATH, NOTIFYD, "Notify",
		g_variant_new("(susssasa{sv}i)", app, replaces, app_icon_name ? app_icon_name : "", title, body, &actions, &hints, -1),
		G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_shown, k);
}

void notify_call(const char *method, GVariant *params, GDBusMethodInvocation *inv) {
	if (!notes) {
		notes = g_ptr_array_new_with_free_func(note_free);
		g_dbus_connection_signal_subscribe(bus, NOTIFYD, NOTIFYD, NULL, NOTIFYD_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
			on_signal, NULL, NULL);
	}
	const char *app_id, *id;
	g_autoptr(GVariant) note = NULL;
	if (!strcmp(method, "AddNotification")) {
		g_variant_get(params, "(&s&s@a{sv})", &app_id, &id, &note);
		add(app_id, id, note);
	} else {
		g_variant_get(params, "(&s&s)", &app_id, &id);
		Note *n = find_note(app_id, id);
		if (n) {
			if (n->number)
				g_dbus_connection_call(bus, NOTIFYD, NOTIFYD_PATH, NOTIFYD, "CloseNotification",
					g_variant_new("(u)", n->number), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
			g_ptr_array_remove(notes, n);
		}
	}
	g_dbus_method_invocation_return_value(inv, NULL);
}
