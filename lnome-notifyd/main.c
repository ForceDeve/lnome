// lnome-notifyd: lnome's notification server (org.freedesktop.Notifications).
//
// It keeps the notifications (the history) and hands them to lnome-shell, which draws the
// short pop-ups, the dot / pill in the top bar and the list that opens from it. The shell
// connects to a Unix socket ($XDG_RUNTIME_DIR/lnome-notify-$WAYLAND_DISPLAY.sock, or
// $LNOME_NOTIFY_SOCKET) and gets the whole state as one JSON line after every change:
//
//   {"t":"state","dnd":false,"rev":7,"items":[{"id":3,"rev":7,"app":"…","icon":"…","image":"…",
//     "summary":"…","body":"…","urgency":1,"time":1765300000,"unread":true,
//     "actions":[["default","Open"]],"quiet":false,"lock":true}, …]}     (newest first)
//
// and sends commands, one per line: "dismiss ID", "clear", "action ID KEY", "dnd 0|1", "read"
// (everything seen: the dot goes away).
//
// "rev" grows with every Notify, so the shell can tell which ones are new (pop-ups). Images sent
// as pixels (image-data) are written as PNG files under $XDG_RUNTIME_DIR/lnome-notify/; "image"
// is always a file path, "icon" an icon name.

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_KEPT 50

typedef struct {
	guint32 id;
	guint64 rev;
	char *app, *icon, *image, *summary, *body;
	char *tag;        // x-canonical-private-synchronous / x-dunst-stack-tag: replaces the same tag
	char **actions;   // key, label, key, label, …
	guint8 urgency;   // 0 low, 1 normal, 2 critical
	gint64 time;      // Unix seconds
	gboolean unread;
	gboolean resident;
	gboolean quiet;   // into the list only, no pop-up
	gboolean hide;    // not on the lock screen
	char *image_file; // a PNG we wrote (deleted with the notification)
} Note;

typedef struct {
	GSocketConnection *conn;
	GDataInputStream *in;
	GOutputStream *out;
	gboolean dead;
	gboolean reading; // a read is pending: freed only once it returns
} Client;

static struct {
	GDBusConnection *bus;
	GQueue notes; // Note*, newest first
	guint32 next_id;
	guint64 rev;
	gboolean dnd;
	GPtrArray *clients;
	char *img_dir;
	char *dnd_file;
	GMainLoop *loop;
} S;

static const char *XML =
	"<node>"
	" <interface name='org.freedesktop.Notifications'>"
	"  <method name='GetCapabilities'><arg type='as' direction='out'/></method>"
	"  <method name='Notify'>"
	"   <arg type='s' name='app_name' direction='in'/>"
	"   <arg type='u' name='replaces_id' direction='in'/>"
	"   <arg type='s' name='app_icon' direction='in'/>"
	"   <arg type='s' name='summary' direction='in'/>"
	"   <arg type='s' name='body' direction='in'/>"
	"   <arg type='as' name='actions' direction='in'/>"
	"   <arg type='a{sv}' name='hints' direction='in'/>"
	"   <arg type='i' name='expire_timeout' direction='in'/>"
	"   <arg type='u' name='id' direction='out'/>"
	"  </method>"
	"  <method name='CloseNotification'><arg type='u' name='id' direction='in'/></method>"
	"  <method name='GetServerInformation'>"
	"   <arg type='s' name='name' direction='out'/>"
	"   <arg type='s' name='vendor' direction='out'/>"
	"   <arg type='s' name='version' direction='out'/>"
	"   <arg type='s' name='spec_version' direction='out'/>"
	"  </method>"
	"  <signal name='NotificationClosed'><arg type='u' name='id'/><arg type='u' name='reason'/></signal>"
	"  <signal name='ActionInvoked'><arg type='u' name='id'/><arg type='s' name='action_key'/></signal>"
	" </interface>"
	"</node>";

#define PATH "/org/freedesktop/Notifications"
#define IFACE "org.freedesktop.Notifications"

enum { CLOSED_EXPIRED = 1, CLOSED_DISMISSED = 2, CLOSED_CALL = 3 };

// ---- notes ---------------------------------------------------------------------------------

static void note_free(Note *n) {
	if (n->image_file)
		g_unlink(n->image_file);
	g_free(n->app), g_free(n->icon), g_free(n->image), g_free(n->summary), g_free(n->body);
	g_free(n->tag), g_free(n->image_file);
	g_strfreev(n->actions);
	g_free(n);
}

static GList *find_link(guint32 id) {
	for (GList *l = S.notes.head; l; l = l->next)
		if (((Note *)l->data)->id == id)
			return l;
	return NULL;
}

static void emit_closed(guint32 id, guint32 reason) {
	if (S.bus)
		g_dbus_connection_emit_signal(S.bus, NULL, PATH, IFACE, "NotificationClosed", g_variant_new("(uu)", id, reason), NULL);
}

static void broadcast(void);

static gboolean remove_note(guint32 id, guint32 reason) {
	GList *l = find_link(id);
	if (!l)
		return FALSE;
	note_free(l->data);
	g_queue_delete_link(&S.notes, l);
	emit_closed(id, reason);
	return TRUE;
}

// ---- JSON out ------------------------------------------------------------------------------

static void json_str(GString *s, const char *v) {
	g_autofree char *valid = g_utf8_make_valid(v ? v : "", -1);
	g_string_append_c(s, '"');
	for (const unsigned char *p = (const unsigned char *)valid; *p; p++) {
		if (*p == '"' || *p == '\\')
			g_string_append_c(s, '\\'), g_string_append_c(s, *p);
		else if (*p == '\n')
			g_string_append(s, "\\n");
		else if (*p == '\t')
			g_string_append(s, "\\t");
		else if (*p < 0x20)
			g_string_append_printf(s, "\\u%04x", *p);
		else
			g_string_append_c(s, *p);
	}
	g_string_append_c(s, '"');
}

static char *state_json(void) {
	GString *s = g_string_new(NULL);
	g_string_append_printf(s, "{\"t\":\"state\",\"dnd\":%s,\"rev\":%" G_GUINT64_FORMAT ",\"items\":[", S.dnd ? "true" : "false", S.rev);
	for (GList *l = S.notes.head; l; l = l->next) {
		Note *n = l->data;
		if (l != S.notes.head)
			g_string_append_c(s, ',');
		g_string_append_printf(s, "{\"id\":%u,\"rev\":%" G_GUINT64_FORMAT ",\"app\":", n->id, n->rev);
		json_str(s, n->app);
		g_string_append(s, ",\"icon\":");
		json_str(s, n->icon);
		g_string_append(s, ",\"image\":");
		json_str(s, n->image);
		g_string_append(s, ",\"summary\":");
		json_str(s, n->summary);
		g_string_append(s, ",\"body\":");
		json_str(s, n->body);
		g_string_append_printf(s, ",\"urgency\":%u,\"time\":%" G_GINT64_FORMAT ",\"unread\":%s,\"actions\":[", n->urgency, n->time,
			n->unread ? "true" : "false");
		for (guint i = 0; n->actions && n->actions[i] && n->actions[i + 1]; i += 2) {
			if (i)
				g_string_append_c(s, ',');
			g_string_append_c(s, '[');
			json_str(s, n->actions[i]);
			g_string_append_c(s, ',');
			json_str(s, n->actions[i + 1]);
			g_string_append_c(s, ']');
		}
		g_string_append_printf(s, "],\"quiet\":%s,\"lock\":%s}", n->quiet ? "true" : "false", n->hide ? "false" : "true");
	}
	g_string_append(s, "]}\n");
	return g_string_free(s, FALSE);
}

// ---- shell clients -------------------------------------------------------------------------

static void client_free(Client *c) {
	g_io_stream_close(G_IO_STREAM(c->conn), NULL, NULL);
	g_object_unref(c->in);
	g_object_unref(c->conn);
	g_free(c);
}

static void client_send(Client *c, const char *text) {
	if (c->dead)
		return;
	// Never blocks: a shell that stopped reading (its socket buffer is full) is dropped; it
	// connects again and gets the whole state.
	GPollableOutputStream *out = G_POLLABLE_OUTPUT_STREAM(c->out);
	gsize len = strlen(text), done = 0;
	while (done < len) {
		g_autoptr(GError) err = NULL;
		gssize n = g_pollable_output_stream_write_nonblocking(out, text + done, len - done, NULL, &err);
		if (n < 0) {
			g_debug("client gone: %s", err->message);
			c->dead = TRUE;
			// Ends the pending read too (it returns EOF, and the client is freed then).
			g_socket_shutdown(g_socket_connection_get_socket(c->conn), TRUE, TRUE, NULL);
			return;
		}
		done += n;
	}
}

static void prune_clients(void) {
	for (guint i = S.clients->len; i-- > 0;) {
		Client *c = g_ptr_array_index(S.clients, i);
		if (c->dead && !c->reading)
			g_ptr_array_remove_index(S.clients, i); // frees
	}
}

static void broadcast(void) {
	g_autofree char *json = state_json();
	for (guint i = 0; i < S.clients->len; i++)
		client_send(g_ptr_array_index(S.clients, i), json);
}

static void save_dnd(void) {
	g_autofree char *dir = g_path_get_dirname(S.dnd_file);
	g_mkdir_with_parents(dir, 0700);
	g_file_set_contents(S.dnd_file, S.dnd ? "1\n" : "0\n", -1, NULL);
}

static void invoke_action(guint32 id, const char *key) {
	GList *l = find_link(id);
	if (!l)
		return;
	Note *n = l->data;
	if (S.bus)
		g_dbus_connection_emit_signal(S.bus, NULL, PATH, IFACE, "ActionInvoked", g_variant_new("(us)", id, key), NULL);
	if (!n->resident)
		remove_note(id, CLOSED_DISMISSED);
}

static void command(const char *line) {
	g_auto(GStrv) w = g_strsplit(line, " ", 3);
	if (!w[0])
		return;
	guint32 id = w[1] ? (guint32)g_ascii_strtoull(w[1], NULL, 10) : 0;
	if (!strcmp(w[0], "dismiss") && id) {
		remove_note(id, CLOSED_DISMISSED);
	} else if (!strcmp(w[0], "clear")) {
		while (S.notes.head) {
			Note *n = S.notes.head->data;
			remove_note(n->id, CLOSED_DISMISSED);
		}
	} else if (!strcmp(w[0], "action") && id && w[2]) {
		invoke_action(id, w[2]);
	} else if (!strcmp(w[0], "dnd") && w[1]) {
		S.dnd = !strcmp(w[1], "1");
		save_dnd();
	} else if (!strcmp(w[0], "read")) {
		for (GList *l = S.notes.head; l; l = l->next)
			((Note *)l->data)->unread = FALSE;
	} else {
		g_warning("unknown command: %s", line);
		return;
	}
	broadcast();
}

static void on_line(GObject *src, GAsyncResult *res, gpointer data) {
	Client *c = data;
	g_autoptr(GError) err = NULL;
	gsize len;
	g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(src), res, &len, &err);
	c->reading = FALSE;
	if (!line)
		c->dead = TRUE;
	else
		command(g_strstrip(line));
	if (!c->dead) {
		c->reading = TRUE;
		g_data_input_stream_read_line_async(c->in, G_PRIORITY_DEFAULT, NULL, on_line, c);
	}
	prune_clients();
}

static gboolean on_incoming(GSocketService *svc, GSocketConnection *conn, GObject *src, gpointer data) {
	Client *c = g_new0(Client, 1);
	c->conn = g_object_ref(conn);
	c->in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(conn)));
	c->out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
	g_ptr_array_add(S.clients, c);
	g_autofree char *json = state_json();
	client_send(c, json);
	c->reading = TRUE;
	g_data_input_stream_read_line_async(c->in, G_PRIORITY_DEFAULT, NULL, on_line, c);
	return TRUE;
}

static char *socket_path(void) {
	const char *env = g_getenv("LNOME_NOTIFY_SOCKET");
	if (env && *env)
		return g_strdup(env);
	const char *display = g_getenv("WAYLAND_DISPLAY");
	g_autofree char *name = g_strdup_printf("lnome-notify-%s.sock", display && *display ? display : "wayland-0");
	return g_build_filename(g_get_user_runtime_dir(), name, NULL);
}

// ---- D-Bus ---------------------------------------------------------------------------------

// An image sent as pixels: (iiibiiay) = width, height, rowstride, has alpha, bits, channels, data.
static char *save_pixels(GVariant *v, guint32 id, guint64 rev) {
	if (!g_variant_is_of_type(v, G_VARIANT_TYPE("(iiibiiay)")))
		return NULL;
	gint w, h, stride, bits, channels;
	gboolean alpha;
	g_autoptr(GVariant) data = NULL;
	g_variant_get(v, "(iiibii@ay)", &w, &h, &stride, &alpha, &bits, &channels, &data);
	gsize len;
	const guint8 *px = g_variant_get_fixed_array(data, &len, 1);
	if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || bits != 8 || channels != (alpha ? 4 : 3) || stride < w * channels ||
		len < (gsize)stride * (h - 1) + (gsize)w * channels)
		return NULL;
	g_autoptr(GBytes) bytes = g_bytes_new(px, len);
	g_autoptr(GdkPixbuf) pb = gdk_pixbuf_new_from_bytes(bytes, GDK_COLORSPACE_RGB, alpha, 8, w, h, stride);
	g_autofree char *name = g_strdup_printf("%u-%" G_GUINT64_FORMAT ".png", id, rev);
	char *path = g_build_filename(S.img_dir, name, NULL);
	if (!gdk_pixbuf_save(pb, path, "png", NULL, NULL)) {
		g_free(path);
		return NULL;
	}
	return path;
}

// file:// URI or absolute path → path of an existing file; anything else NULL.
static char *as_file(const char *s) {
	if (!s || !*s)
		return NULL;
	char *path = g_str_has_prefix(s, "file://") ? g_filename_from_uri(s, NULL, NULL) : (s[0] == '/' ? g_strdup(s) : NULL);
	if (path && !g_file_test(path, G_FILE_TEST_IS_REGULAR))
		g_clear_pointer(&path, g_free);
	return path;
}

static GVariant *hint(GVariant *hints, const char *a, const char *b) {
	GVariant *v = g_variant_lookup_value(hints, a, NULL);
	return v ? v : (b ? g_variant_lookup_value(hints, b, NULL) : NULL);
}

// ---- what each app may do (lnome Settings → Notifications) -----------------------------------

static GKeyFile *settings(void) {
	g_autofree char *path = g_build_filename(g_get_user_config_dir(), "lnome", "settings.ini", NULL);
	GKeyFile *kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
	return kf;
}

// As a group name: no brackets or control characters.
static char *app_key(const char *app) {
	char *s = g_utf8_make_valid(app && *app ? app : "Other", -1);
	for (char *c = s; *c; c++)
		if (*c == '[' || *c == ']' || (guchar)*c < 0x20)
			*c = '_';
	return g_strstrip(s);
}

static gboolean allows(GKeyFile *kf, const char *app, const char *what) {
	g_autofree char *group = g_strdup_printf("notify %s", app);
	return !g_key_file_has_key(kf, group, what, NULL) || g_key_file_get_boolean(kf, group, what, NULL);
}

// So Settings can list it: ~/.local/state/lnome/notification-apps.
static void remember_app(const char *app, const char *icon) {
	static GHashTable *seen;
	if (!seen)
		seen = g_hash_table_new(g_str_hash, g_str_equal);
	if (g_hash_table_contains(seen, app))
		return;
	g_hash_table_add(seen, g_strdup(app));
	g_autofree char *dir = g_build_filename(g_get_user_state_dir(), "lnome", NULL), *path = g_build_filename(dir, "notification-apps", NULL);
	g_mkdir_with_parents(dir, 0700);
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
	g_key_file_set_string(kf, app, "icon", icon ? icon : "");
	g_key_file_save_to_file(kf, path, NULL);
}

static void play(GKeyFile *kf) {
	static gint64 last;
	gint64 now = g_get_monotonic_time();
	if (now - last < G_USEC_PER_SEC) // a burst is one sound
		return;
	last = now;
	int volume = g_key_file_get_integer(kf, "notifications", "sound-volume", NULL);
	g_autofree char *v = g_strdup_printf("%.2f", CLAMP(volume ? volume : 60, 1, 100) / 100.0);
	for (char *c = v; *c; c++)
		if (*c == ',')
			*c = '.';
	const char *argv[] = {"pw-play", "--media-role=Notification", "--volume", v, "/usr/share/sounds/freedesktop/stereo/message.oga", NULL};
	g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, NULL);
}

static guint32 notify(GVariant *params) {
	const char *app, *icon, *summary, *body;
	guint32 replaces;
	g_autofree const char **actions = NULL;
	g_autoptr(GVariant) hints = NULL;
	gint32 expire;
	g_variant_get(params, "(&su&s&s&s^a&s@a{sv}i)", &app, &replaces, &icon, &summary, &body, &actions, &hints, &expire);

	g_autoptr(GKeyFile) kf = settings();
	g_autofree char *key = app_key(app);
	g_autoptr(GVariant) entry = g_variant_lookup_value(hints, "desktop-entry", G_VARIANT_TYPE_STRING);
	remember_app(key, icon && *icon && *icon != '/' && !strstr(icon, "://") ? icon : entry ? g_variant_get_string(entry, NULL) : NULL);
	if (!allows(kf, key, "enabled"))
		return ++S.next_id ? S.next_id : ++S.next_id;

	g_autoptr(GVariant) tagv = hint(hints, "x-canonical-private-synchronous", "x-dunst-stack-tag");
	const char *tag = tagv && g_variant_is_of_type(tagv, G_VARIANT_TYPE_STRING) ? g_variant_get_string(tagv, NULL) : NULL;

	// Replacing: the same id keeps its place in nobody's way; it moves to the top as new.
	GList *old = replaces ? find_link(replaces) : NULL;
	if (!old && tag && *tag)
		for (GList *l = S.notes.head; l; l = l->next) {
			Note *n = l->data;
			if (n->tag && !strcmp(n->tag, tag) && !g_strcmp0(n->app, app)) {
				old = l;
				break;
			}
		}
	guint32 id;
	if (old) {
		id = ((Note *)old->data)->id;
		note_free(old->data);
		g_queue_delete_link(&S.notes, old);
	} else {
		if (++S.next_id == 0)
			S.next_id = 1;
		id = S.next_id;
	}

	Note *n = g_new0(Note, 1);
	n->id = id;
	n->rev = ++S.rev;
	n->app = g_strdup(app);
	n->summary = g_strdup(summary);
	n->body = g_strdup(body);
	n->tag = g_strdup(tag);
	n->actions = g_strdupv((char **)actions);
	n->time = g_get_real_time() / G_USEC_PER_SEC;
	n->unread = TRUE;
	n->urgency = 1;
	g_autoptr(GVariant) urg = g_variant_lookup_value(hints, "urgency", NULL);
	if (urg && g_variant_is_of_type(urg, G_VARIANT_TYPE_BYTE))
		n->urgency = MIN(g_variant_get_byte(urg), 2);
	else if (urg && g_variant_is_of_type(urg, G_VARIANT_TYPE_INT32))
		n->urgency = CLAMP(g_variant_get_int32(urg), 0, 2);
	else if (urg && g_variant_is_of_type(urg, G_VARIANT_TYPE_UINT32))
		n->urgency = MIN(g_variant_get_uint32(urg), 2);
	g_autoptr(GVariant) res = g_variant_lookup_value(hints, "resident", G_VARIANT_TYPE_BOOLEAN);
	n->resident = res && g_variant_get_boolean(res);

	// Picture: pixels, then an image path, then an icon that is really a file (a screenshot).
	g_autoptr(GVariant) pixels = hint(hints, "image-data", "image_data");
	if (!pixels)
		pixels = g_variant_lookup_value(hints, "icon_data", NULL);
	if (pixels && (n->image_file = save_pixels(pixels, id, n->rev)))
		n->image = g_strdup(n->image_file);
	if (!n->image) {
		g_autoptr(GVariant) ip = hint(hints, "image-path", "image_path");
		if (ip && g_variant_is_of_type(ip, G_VARIANT_TYPE_STRING)) {
			const char *p = g_variant_get_string(ip, NULL);
			n->image = as_file(p);
			if (!n->image && *p && p[0] != '/' && !strstr(p, "://"))
				n->icon = g_strdup(p);
		}
	}
	char *icon_file = as_file(icon);
	if (icon_file && !n->image)
		n->image = icon_file;
	else
		g_free(icon_file);
	if (!n->icon && icon && *icon && icon[0] != '/' && !strstr(icon, "://"))
		n->icon = g_strdup(icon);
	if (!n->icon) {
		g_autoptr(GVariant) de = g_variant_lookup_value(hints, "desktop-entry", G_VARIANT_TYPE_STRING);
		if (de)
			n->icon = g_strdup(g_variant_get_string(de, NULL));
	}

	n->quiet = !allows(kf, key, "popups");
	n->hide = !allows(kf, key, "lock");
	if (g_key_file_get_boolean(kf, "notifications", "sound", NULL) && (!S.dnd || n->urgency == 2) && allows(kf, key, "sound") && !n->quiet &&
		!g_variant_lookup(hints, "suppress-sound", "b", NULL))
		play(kf);

	g_queue_push_head(&S.notes, n);
	while (S.notes.length > MAX_KEPT) {
		Note *last = g_queue_peek_tail(&S.notes);
		remove_note(last->id, CLOSED_EXPIRED);
	}
	g_debug("notification %u from %s: %s", id, app, summary);
	broadcast();
	return id;
}

static void on_method(GDBusConnection *bus, const char *sender, const char *path, const char *iface, const char *method,
	GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
	if (!strcmp(method, "Notify")) {
		g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", notify(params)));
	} else if (!strcmp(method, "CloseNotification")) {
		guint32 id;
		g_variant_get(params, "(u)", &id);
		if (remove_note(id, CLOSED_CALL))
			broadcast();
		g_dbus_method_invocation_return_value(inv, NULL);
	} else if (!strcmp(method, "GetCapabilities")) {
		const char *caps[] = {"actions", "body", "icon-static", "persistence", NULL};
		g_dbus_method_invocation_return_value(inv, g_variant_new("(^as)", caps));
	} else if (!strcmp(method, "GetServerInformation")) {
		g_dbus_method_invocation_return_value(inv, g_variant_new("(ssss)", "lnome", "lnome", "1.0", "1.2"));
	} else {
		g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
	}
}

static void on_bus(GDBusConnection *bus, const char *name, gpointer data) {
	S.bus = bus;
	static const GDBusInterfaceVTable vtable = {on_method, NULL, NULL, {0}};
	g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(XML, NULL);
	g_autoptr(GError) err = NULL;
	if (!g_dbus_connection_register_object(bus, PATH, info->interfaces[0], &vtable, NULL, NULL, &err))
		g_error("cannot register %s: %s", PATH, err->message);
}

static void on_name_lost(GDBusConnection *bus, const char *name, gpointer data) {
	// Another notification server (mako, …) holds the name and won't give it up, or we were
	// replaced: nothing to do here.
	g_printerr("lnome-notifyd: %s is taken by another notification server; quitting\n", name);
	g_main_loop_quit(S.loop);
}

static void on_name(GDBusConnection *bus, const char *name, gpointer data) {
	g_message("serving %s", name);
}

int main(int argc, char **argv) {
	g_set_prgname("lnome-notifyd");
	S.clients = g_ptr_array_new_with_free_func((GDestroyNotify)client_free);
	g_queue_init(&S.notes);
	S.img_dir = g_build_filename(g_get_user_runtime_dir(), "lnome-notify", NULL);
	g_mkdir_with_parents(S.img_dir, 0700);
	// Pictures left by an earlier run.
	g_autoptr(GDir) dir = g_dir_open(S.img_dir, 0, NULL);
	for (const char *f; dir && (f = g_dir_read_name(dir));) {
		g_autofree char *p = g_build_filename(S.img_dir, f, NULL);
		g_unlink(p);
	}
	S.dnd_file = g_build_filename(g_get_user_state_dir(), "lnome", "notifications-dnd", NULL);
	g_autofree char *dnd = NULL;
	S.dnd = g_file_get_contents(S.dnd_file, &dnd, NULL, NULL) && dnd[0] == '1';

	g_autofree char *sock = socket_path();
	g_unlink(sock);
	GSocketService *svc = g_socket_service_new();
	g_autoptr(GSocketAddress) addr = g_unix_socket_address_new(sock);
	g_autoptr(GError) err = NULL;
	if (!g_socket_listener_add_address(G_SOCKET_LISTENER(svc), addr, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
			&err)) {
		g_printerr("lnome-notifyd: cannot listen on %s: %s\n", sock, err->message);
		return 1;
	}
	g_chmod(sock, 0600);
	struct stat ours = {0};
	stat(sock, &ours);
	g_signal_connect(svc, "incoming", G_CALLBACK(on_incoming), NULL);
	g_socket_service_start(svc);

	S.loop = g_main_loop_new(NULL, FALSE);
	g_bus_own_name(G_BUS_TYPE_SESSION, "org.freedesktop.Notifications",
		G_BUS_NAME_OWNER_FLAGS_REPLACE | G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT, on_bus, on_name, on_name_lost, NULL, NULL);
	g_main_loop_run(S.loop);
	// After logging out and in again a new one may have put its own socket there meanwhile; without
	// it the top bar would get no notifications.
	struct stat now;
	if (stat(sock, &now) == 0 && now.st_dev == ours.st_dev && now.st_ino == ours.st_ino)
		g_unlink(sock);
	return 1;
}
