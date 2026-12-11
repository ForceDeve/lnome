// What the dialogs' parts share for lnome Settings → Pop-ups: its settings, lnome-shell's small
// pop-up, and notifications.
#include "dialogs.h"

#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define NOTIFY_NAME "org.freedesktop.Notifications"
#define NOTIFY_PATH "/org/freedesktop/Notifications"

static char *lookup(const char *key) {
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_autofree char *path = g_build_filename(g_get_user_config_dir(), "lnome", "settings.ini", NULL);
	g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
	return g_key_file_get_string(kf, "popups", key, NULL);
}

gboolean popup_setting_bool(const char *key, gboolean def) {
	g_autofree char *v = lookup(key);
	return v && *v ? !strcmp(v, "true") : def;
}

int popup_setting_int(const char *key, int def, int min, int max) {
	g_autofree char *v = lookup(key);
	gint64 n;
	return v && g_ascii_string_to_signed(v, 10, min, max, &n, NULL) ? (int)n : def;
}

char *popup_setting(const char *key, const char *def) {
	char *v = lookup(key);
	if (v && *v)
		return v;
	g_free(v);
	return g_strdup(def);
}

// lnome-shell decides whether to show it. No shell, no pop-up: nothing to worry about.
void shell_popup(const char *kind, const char *icon, const char *text) {
	const char *display = g_getenv("WAYLAND_DISPLAY");
	g_autofree char *name = g_strdup_printf("lnome-shell-%s.sock", display && *display ? display : "wayland-0");
	g_autofree char *path = g_build_filename(g_get_user_runtime_dir(), name, NULL);
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	if (g_strlcpy(a.sun_path, path, sizeof a.sun_path) >= sizeof a.sun_path)
		return;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return;
	if (!connect(fd, (struct sockaddr *)&a, sizeof a)) {
		g_autofree char *clean = g_strdelimit(g_strdup(text), "\r\n", ' ');
		g_autofree char *line = g_strdup_printf("osd %s %s %s\n", kind, icon, clean);
		send(fd, line, strlen(line), MSG_NOSIGNAL);
	}
	close(fd);
}

// ---- notifications --------------------------------------------------------------------------

typedef struct {
	guint32 id;
	NoteAction action;
	GDestroyNotify destroy;
	gpointer data;
} Note;

static GHashTable *notes; // id → Note

static GDBusConnection *session_bus(void) {
	return g_application_get_dbus_connection(G_APPLICATION(dialogs_app));
}

static void note_free(gpointer p) {
	Note *n = p;
	if (n->destroy)
		n->destroy(n->data);
	g_free(n);
}

static void on_signal(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name,
	GVariant *params, gpointer _) {
	guint32 id;
	if (!strcmp(name, "ActionInvoked") && g_variant_is_of_type(params, G_VARIANT_TYPE("(us)"))) {
		const char *key;
		g_variant_get(params, "(u&s)", &id, &key);
		Note *n = g_hash_table_lookup(notes, GUINT_TO_POINTER(id));
		if (n && n->action)
			n->action(key, n->data);
	} else if (!strcmp(name, "NotificationClosed") && g_variant_is_of_type(params, G_VARIANT_TYPE("(uu)"))) {
		g_variant_get(params, "(uu)", &id, NULL);
		g_hash_table_remove(notes, GUINT_TO_POINTER(id));
	}
}

guint32 note_send(const char *app, const char *icon, const char *title, const char *body, const char *const *actions,
	NoteAction action, gpointer data, GDestroyNotify destroy) {
	GDBusConnection *bus = session_bus();
	if (!notes) {
		notes = g_hash_table_new_full(NULL, NULL, NULL, note_free);
		if (bus)
			g_dbus_connection_signal_subscribe(bus, NOTIFY_NAME, NOTIFY_NAME, NULL, NOTIFY_PATH, NULL,
				G_DBUS_SIGNAL_FLAGS_NONE, on_signal, NULL, NULL);
	}
	GVariantBuilder hints;
	g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
	static const char *const none[] = {NULL};
	g_autoptr(GVariant) v = !bus ? NULL : g_dbus_connection_call_sync(bus, NOTIFY_NAME, NOTIFY_PATH, NOTIFY_NAME, "Notify",
		g_variant_new("(susss^asa{sv}i)", app, 0u, icon, title, body, actions ? actions : none, &hints, -1),
		G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
	if (!v) {
		if (!bus)
			g_variant_builder_clear(&hints);
		if (destroy)
			destroy(data);
		return 0;
	}
	Note *n = g_new0(Note, 1);
	g_variant_get(v, "(u)", &n->id);
	n->action = action;
	n->destroy = destroy;
	n->data = data;
	g_hash_table_replace(notes, GUINT_TO_POINTER(n->id), n);
	return n->id;
}

void note_close(guint32 id) {
	if (id && session_bus())
		g_dbus_connection_call(session_bus(), NOTIFY_NAME, NOTIFY_PATH, NOTIFY_NAME, "CloseNotification",
			g_variant_new("(u)", id), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}
