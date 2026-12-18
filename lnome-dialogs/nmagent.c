// NetworkManager's secret agent: when NetworkManager needs a password it doesn't have (a new
// Wi-Fi network joined from an app or nmcli, a password that changed, a work or school network,
// mobile broadband, a VPN), it asks the agents of the person at the screen. This is lnome's, in
// the same card as the keyring's prompts (ask.c).
//
// Passwords NetworkManager keeps itself (the usual: readable by root only) never pass through
// here. Ones a connection marks "agent-owned" (what GNOME makes by default) live in the keyring,
// under GNOME's names, so connections made on GNOME keep working: looked up first, saved and
// deleted when NetworkManager says so. VPNs ask through their plugin's own dialog, as GNOME does.
#include "dialogs.h"

#include <gmodule.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#define NM_NAME "org.freedesktop.NetworkManager"
#define AGENT_MANAGER_PATH "/org/freedesktop/NetworkManager/AgentManager"
#define AGENT_MANAGER "org.freedesktop.NetworkManager.AgentManager"
#define AGENT_PATH "/org/freedesktop/NetworkManager/SecretAgent"
#define AGENT_IFACE "org.freedesktop.NetworkManager.SecretAgent"
#define ERR_NO_SECRETS AGENT_IFACE ".NoSecrets"
#define ERR_CANCELED AGENT_IFACE ".UserCanceled"

// GetSecrets flags.
enum { ALLOW_INTERACTION = 0x1, REQUEST_NEW = 0x2, USER_REQUESTED = 0x4 };
// A secret's -flags.
enum { AGENT_OWNED = 0x1, NOT_SAVED = 0x2, NOT_REQUIRED = 0x4 };

static const char XML[] =
	"<node><interface name='" AGENT_IFACE "'>"
	"<method name='GetSecrets'><arg type='a{sa{sv}}' direction='in'/><arg type='o' direction='in'/>"
	"<arg type='s' direction='in'/><arg type='as' direction='in'/><arg type='u' direction='in'/>"
	"<arg type='a{sa{sv}}' direction='out'/></method>"
	"<method name='CancelGetSecrets'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
	"<method name='SaveSecrets'><arg type='a{sa{sv}}' direction='in'/><arg type='o' direction='in'/></method>"
	"<method name='DeleteSecrets'><arg type='a{sa{sv}}' direction='in'/><arg type='o' direction='in'/></method>"
	"</interface></node>";

static GDBusConnection *sys;

// ---- the keyring (libsecret, loaded when it's there) --------------------------------------------

typedef struct {
	const char *name;
	int type;
} SchemaAttr;
typedef struct {
	const char *name;
	int flags;
	SchemaAttr attributes[32];
	int reserved;
	gpointer r1, r2, r3, r4, r5, r6, r7;
} Schema; // SecretSchema
// GNOME's (libnma / gnome-shell's) names, flag 2 = don't match the schema name.
static const Schema SCHEMA = {"org.freedesktop.NetworkManager.Connection", 2,
	{{"connection-uuid", 0}, {"setting-name", 0}, {"setting-key", 0}, {NULL, 0}}, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL};

static struct {
	gboolean tried;
	void (*lookup)(const Schema *, GCancellable *, GAsyncReadyCallback, gpointer, ...);
	char *(*lookup_finish)(GAsyncResult *, GError **);
	void (*store)(const Schema *, const char *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer, ...);
	void (*clear)(const Schema *, GCancellable *, GAsyncReadyCallback, gpointer, ...);
	void (*free)(char *);
} ks;

static gboolean keyring(void) {
	if (!ks.tried) {
		ks.tried = TRUE;
		GModule *m = g_module_open("libsecret-1.so.0", G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL);
		if (!m || !g_module_symbol(m, "secret_password_lookup", (gpointer *)&ks.lookup)
			|| !g_module_symbol(m, "secret_password_lookup_finish", (gpointer *)&ks.lookup_finish)
			|| !g_module_symbol(m, "secret_password_store", (gpointer *)&ks.store)
			|| !g_module_symbol(m, "secret_password_clear", (gpointer *)&ks.clear)
			|| !g_module_symbol(m, "secret_password_free", (gpointer *)&ks.free))
			ks.lookup = NULL;
	}
	return ks.lookup != NULL;
}

// ---- a connection's settings ---------------------------------------------------------------------

static GVariant *setting(GVariant *conn, const char *name) {
	return g_variant_lookup_value(conn, name, G_VARIANT_TYPE("a{sv}"));
}

static char *str(GVariant *conn, const char *group, const char *key) {
	g_autoptr(GVariant) s = setting(conn, group);
	const char *v = NULL;
	return s && g_variant_lookup(s, key, "&s", &v) ? g_strdup(v) : NULL;
}

static guint32 secret_flags(GVariant *conn, const char *group, const char *key) {
	g_autoptr(GVariant) s = setting(conn, group);
	g_autofree char *name = g_strdup_printf("%s-flags", key);
	guint32 f = 0;
	if (s)
		g_variant_lookup(s, name, "u", &f);
	return f;
}

// The network's name, for the card.
static char *display_name(GVariant *conn) {
	g_autoptr(GVariant) wifi = setting(conn, "802-11-wireless");
	g_autoptr(GVariant) ssid = wifi ? g_variant_lookup_value(wifi, "ssid", G_VARIANT_TYPE_BYTESTRING) : NULL;
	if (ssid) {
		gsize n;
		const char *b = g_variant_get_fixed_array(ssid, &n, 1);
		if (n && g_utf8_validate(b, n, NULL))
			return g_strndup(b, n);
	}
	char *id = str(conn, "connection", "id");
	return id ? id : g_strdup("this network");
}

// ---- one question from NetworkManager ------------------------------------------------------------

typedef struct {
	GDBusMethodInvocation *inv;
	GVariant *conn;
	char *path, *group, *key, *uuid;
	char *user_key; // 802.1X: identity alongside the password
	guint32 flags;
	Ask *ask;
	char *user;     // the answered user name (ask.c fills it)
	GPid vpn;       // VPN: its plugin's dialog
	GIOChannel *vpn_out;
	guint vpn_watch;
	GString *vpn_text;
	int vpn_in;
	gboolean done;
	gboolean looking_up; // the keyring is being asked: on_lookup frees it
} Req;

static GList *reqs;

static void req_free(Req *r) {
	reqs = g_list_remove(reqs, r);
	if (r->ask)
		ask_cancel(r->ask);
	if (r->vpn_watch)
		g_source_remove(r->vpn_watch);
	if (r->vpn_out)
		g_io_channel_unref(r->vpn_out);
	if (r->vpn_in > 0)
		close(r->vpn_in);
	if (r->vpn)
		g_spawn_close_pid(r->vpn);
	if (r->vpn_text)
		g_string_free(r->vpn_text, TRUE);
	g_variant_unref(r->conn);
	g_free(r->path), g_free(r->group), g_free(r->key), g_free(r->uuid), g_free(r->user_key);
	if (r->user)
		memset(r->user, 0, strlen(r->user));
	g_free(r->user);
	g_free(r);
}

static void reply_error(Req *r, const char *name, const char *msg) {
	if (!r->done) {
		r->done = TRUE;
		g_dbus_method_invocation_return_dbus_error(r->inv, name, msg);
	}
	if (!r->looking_up)
		req_free(r);
}

// {group: {key: value, [user_key: user]}}
static void reply_secret(Req *r, const char *value) {
	if (!r->done) {
		r->done = TRUE;
		GVariantBuilder inner, outer;
		g_variant_builder_init(&inner, G_VARIANT_TYPE("a{sv}"));
		g_variant_builder_add(&inner, "{sv}", r->key, g_variant_new_string(value));
		if (r->user_key && r->user)
			g_variant_builder_add(&inner, "{sv}", r->user_key, g_variant_new_string(r->user));
		g_variant_builder_init(&outer, G_VARIANT_TYPE("a{sa{sv}}"));
		g_variant_builder_add(&outer, "{s@a{sv}}", r->group, g_variant_builder_end(&inner));
		g_dbus_method_invocation_return_value(r->inv, g_variant_new("(@a{sa{sv}})", g_variant_builder_end(&outer)));
	}
	req_free(r);
}

static void on_answer(gboolean ok, const char *password, gboolean choice, gpointer data) {
	Req *r = data;
	r->ask = NULL; // it's going
	if (!ok)
		reply_error(r, ERR_CANCELED, "cancelled");
	else
		reply_secret(r, password ? password : "");
}

static void ask(Req *r) {
	g_autofree char *name = display_name(r->conn);
	g_autofree char *type = str(r->conn, "connection", "type");
	gboolean wifi = type && !strcmp(type, "802-11-wireless");
	g_autofree char *title = g_strdup(wifi ? "Wi-Fi network password" : "Network password");
	g_autofree char *message = NULL;
	if (!strcmp(r->key, "private-key-password"))
		message = g_strdup_printf("The certificate for “%s” needs its password.", name);
	else if (r->user_key)
		message = g_strdup_printf("“%s” needs your user name and password.", name);
	else if (!strcmp(r->key, "pin"))
		message = g_strdup_printf("“%s” needs the SIM card's PIN.", name);
	else
		message = g_strdup_printf("“%s” needs a password.", name);
	g_autofree char *user = r->user_key ? str(r->conn, r->group, r->user_key) : NULL;
	AskSpec spec = {
		.icon = wifi ? "network-wireless-symbolic" : "network-wired-symbolic",
		.title = title,
		.message = message,
		.warning = r->flags & REQUEST_NEW ? "That didn't work. Try again?" : NULL,
		.password = TRUE,
		.ok = "_Connect",
		.user_label = r->user_key ? "User name" : NULL,
		.user = user,
		.user_out = &r->user,
	};
	r->ask = ask_show(&spec, on_answer, r);
}

static void on_lookup(GObject *src, GAsyncResult *res, gpointer data) {
	Req *r = data;
	char *found = ks.lookup_finish(res, NULL);
	r->looking_up = FALSE;
	if (r->done) { // cancelled meanwhile
		if (found)
			ks.free(found);
		req_free(r);
		return;
	}
	if (found && *found) {
		reply_secret(r, found);
		ks.free(found);
		return;
	}
	if (found)
		ks.free(found);
	if (r->flags & ALLOW_INTERACTION)
		ask(r);
	else
		reply_error(r, ERR_NO_SECRETS, "no secrets");
}

// What to ask for: the secret's key, and a user name's key next to it.
static gboolean pick_key(Req *r) {
	const char *g = r->group;
	if (!strcmp(g, "802-11-wireless-security")) {
		g_autofree char *mgmt = str(r->conn, g, "key-mgmt");
		if (mgmt && !strcmp(mgmt, "none")) {
			guint32 idx = 0;
			g_autoptr(GVariant) s = setting(r->conn, g);
			if (s)
				g_variant_lookup(s, "wep-tx-keyidx", "u", &idx);
			r->key = g_strdup_printf("wep-key%u", MIN(idx, 3u));
		} else if (mgmt && !strcmp(mgmt, "ieee8021x")) {
			r->key = g_strdup("leap-password");
			r->user_key = g_strdup("leap-username");
		} else {
			r->key = g_strdup("psk");
		}
		return TRUE;
	}
	if (!strcmp(g, "802-1x")) {
		g_autoptr(GVariant) s = setting(r->conn, g);
		g_autofree const char **eap = NULL;
		if (s)
			g_variant_lookup(s, "eap", "^a&s", &eap);
		gboolean tls = eap && eap[0] && !strcmp(eap[0], "tls");
		r->key = g_strdup(tls ? "private-key-password" : "password");
		if (!tls)
			r->user_key = g_strdup("identity");
		return TRUE;
	}
	if (!strcmp(g, "gsm") || !strcmp(g, "cdma") || !strcmp(g, "pppoe")) {
		r->key = g_strdup("password");
		return TRUE;
	}
	return FALSE;
}

// ---- VPN: the plugin's own dialog ------------------------------------------------------------------

static char *vpn_auth_dialog(const char *service) {
	const char *dirs[] = {"/usr/lib/NetworkManager/VPN", "/etc/NetworkManager/VPN", "/usr/local/lib/NetworkManager/VPN"};
	for (guint i = 0; i < G_N_ELEMENTS(dirs); i++) {
		g_autoptr(GDir) d = g_dir_open(dirs[i], 0, NULL);
		const char *f;
		while (d && (f = g_dir_read_name(d))) {
			if (!g_str_has_suffix(f, ".name"))
				continue;
			g_autofree char *path = g_build_filename(dirs[i], f, NULL);
			g_autoptr(GKeyFile) k = g_key_file_new();
			if (!g_key_file_load_from_file(k, path, G_KEY_FILE_NONE, NULL))
				continue;
			g_autofree char *svc = g_key_file_get_string(k, "VPN Connection", "service", NULL);
			if (svc && !strcmp(svc, service))
				return g_key_file_get_string(k, "GNOME", "auth-dialog", NULL);
		}
	}
	return NULL;
}

// The dialog writes "key\nvalue\n" pairs, then an empty line, and waits for QUIT.
static gboolean on_vpn_out(GIOChannel *ch, GIOCondition cond, gpointer data) {
	Req *r = data;
	char buf[4096];
	gsize n = 0;
	GIOStatus st = g_io_channel_read_chars(ch, buf, sizeof buf, &n, NULL);
	if (n)
		g_string_append_len(r->vpn_text, buf, n);
	gboolean finished = strstr(r->vpn_text->str, "\n\n") != NULL || st == G_IO_STATUS_EOF || st == G_IO_STATUS_ERROR;
	if (!finished)
		return G_SOURCE_CONTINUE;
	r->vpn_watch = 0;
	g_auto(GStrv) lines = g_strsplit(r->vpn_text->str, "\n", -1);
	GVariantBuilder sec;
	g_variant_builder_init(&sec, G_VARIANT_TYPE("a{ss}"));
	guint got = 0;
	for (guint i = 0; lines[i] && *lines[i] && lines[i + 1]; i += 2, got++)
		g_variant_builder_add(&sec, "{ss}", lines[i], lines[i + 1]);
	if (r->vpn_in > 0) {
		(void)!write(r->vpn_in, "QUIT\n\n", 6);
		close(r->vpn_in);
		r->vpn_in = -1;
	}
	if (!got) {
		g_variant_builder_clear(&sec);
		reply_error(r, ERR_CANCELED, "cancelled");
		return G_SOURCE_REMOVE;
	}
	r->done = TRUE;
	GVariantBuilder inner, outer;
	g_variant_builder_init(&inner, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&inner, "{sv}", "secrets", g_variant_builder_end(&sec));
	g_variant_builder_init(&outer, G_VARIANT_TYPE("a{sa{sv}}"));
	g_variant_builder_add(&outer, "{s@a{sv}}", "vpn", g_variant_builder_end(&inner));
	g_dbus_method_invocation_return_value(r->inv, g_variant_new("(@a{sa{sv}})", g_variant_builder_end(&outer)));
	req_free(r);
	return G_SOURCE_REMOVE;
}

static void write_items(GString *s, GVariant *dict, const char *k, const char *v) {
	GVariantIter it;
	const char *key, *val;
	g_variant_iter_init(&it, dict);
	while (g_variant_iter_next(&it, "{&s&s}", &key, &val))
		g_string_append_printf(s, "%s=%s\n%s=%s\n\n", k, key, v, val);
}

static void ask_vpn(Req *r) {
	g_autofree char *service = str(r->conn, "vpn", "service-type");
	g_autofree char *dialog = service ? vpn_auth_dialog(service) : NULL;
	g_autofree char *name = str(r->conn, "connection", "id");
	if (!dialog || !r->uuid || !(r->flags & ALLOW_INTERACTION)) {
		reply_error(r, ERR_NO_SECRETS, dialog ? "no secrets" : "no password dialog for this VPN");
		return;
	}
	GPtrArray *argv = g_ptr_array_new();
	g_ptr_array_add(argv, dialog);
	g_ptr_array_add(argv, "-u"), g_ptr_array_add(argv, r->uuid);
	g_ptr_array_add(argv, "-n"), g_ptr_array_add(argv, name ? name : "VPN");
	g_ptr_array_add(argv, "-s"), g_ptr_array_add(argv, service);
	g_ptr_array_add(argv, "-i");
	if (r->flags & REQUEST_NEW)
		g_ptr_array_add(argv, "-r");
	g_ptr_array_add(argv, NULL);
	int in = -1, out = -1;
	g_autoptr(GError) err = NULL;
	gboolean ok = g_spawn_async_with_pipes(NULL, (char **)argv->pdata, NULL, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &r->vpn,
		&in, &out, NULL, &err);
	g_ptr_array_free(argv, TRUE);
	if (!ok) {
		reply_error(r, ERR_NO_SECRETS, err->message);
		return;
	}
	r->vpn_in = in;
	// What it already has: the connection's data and any secrets NetworkManager sent along.
	GString *s = g_string_new(NULL);
	g_autoptr(GVariant) vpn = setting(r->conn, "vpn");
	g_autoptr(GVariant) data = vpn ? g_variant_lookup_value(vpn, "data", G_VARIANT_TYPE("a{ss}")) : NULL;
	g_autoptr(GVariant) secrets = vpn ? g_variant_lookup_value(vpn, "secrets", G_VARIANT_TYPE("a{ss}")) : NULL;
	if (data)
		write_items(s, data, "DATA_KEY", "DATA_VAL");
	if (secrets)
		write_items(s, secrets, "SECRET_KEY", "SECRET_VAL");
	g_string_append(s, "DONE\n\n");
	(void)!write(in, s->str, s->len);
	g_string_free(s, TRUE);
	r->vpn_text = g_string_new(NULL);
	r->vpn_out = g_io_channel_unix_new(out);
	g_io_channel_set_close_on_unref(r->vpn_out, TRUE);
	g_io_channel_set_encoding(r->vpn_out, NULL, NULL);
	r->vpn_watch = g_io_add_watch(r->vpn_out, G_IO_IN | G_IO_HUP | G_IO_ERR, on_vpn_out, r);
}

// ---- the agent's methods ----------------------------------------------------------------------------

static void get_secrets(GDBusMethodInvocation *inv, GVariant *params) {
	Req *r = g_new0(Req, 1);
	r->inv = inv;
	const char *path, *group;
	g_autofree const char **hints = NULL;
	g_variant_get(params, "(@a{sa{sv}}&o&s^a&su)", &r->conn, &path, &group, &hints, &r->flags);
	r->path = g_strdup(path);
	r->group = g_strdup(group);
	r->uuid = str(r->conn, "connection", "uuid");
	reqs = g_list_prepend(reqs, r);

	if (!strcmp(group, "vpn")) {
		ask_vpn(r);
		return;
	}
	if (!pick_key(r)) {
		reply_error(r, ERR_NO_SECRETS, "nothing lnome can ask for here");
		return;
	}
	guint32 f = secret_flags(r->conn, group, g_str_has_prefix(r->key, "wep-key") ? "wep-key" : r->key);
	if (f & NOT_REQUIRED) {
		reply_secret(r, "");
		return;
	}
	// Kept in the keyring (connections GNOME made), unless it's wrong or never saved.
	if ((f & AGENT_OWNED) && !(f & NOT_SAVED) && !(r->flags & REQUEST_NEW) && r->uuid && keyring()) {
		r->looking_up = TRUE;
		ks.lookup(&SCHEMA, NULL, on_lookup, r, "connection-uuid", r->uuid, "setting-name", group, "setting-key", r->key, NULL);
		return;
	}
	if (!(r->flags & ALLOW_INTERACTION)) {
		reply_error(r, ERR_NO_SECRETS, "no secrets");
		return;
	}
	ask(r);
}

static void cancel_get_secrets(GVariant *params) {
	const char *path, *group;
	g_variant_get(params, "(&o&s)", &path, &group);
	for (GList *l = reqs; l;) {
		Req *r = l->data;
		l = l->next;
		if (!strcmp(r->path, path) && !strcmp(r->group, group)) {
			if (r->vpn)
				kill(r->vpn, SIGTERM);
			reply_error(r, ERR_CANCELED, "cancelled by NetworkManager");
		}
	}
}

// Agent-owned secrets go to the keyring, under GNOME's names.
static void save_secrets(GVariant *params) {
	g_autoptr(GVariant) conn = NULL;
	const char *path;
	g_variant_get(params, "(@a{sa{sv}}&o)", &conn, &path);
	g_autofree char *uuid = str(conn, "connection", "uuid");
	g_autofree char *id = str(conn, "connection", "id");
	if (!uuid || !keyring())
		return;
	GVariantIter groups;
	const char *group;
	GVariant *s;
	g_variant_iter_init(&groups, conn);
	while (g_variant_iter_next(&groups, "{&s@a{sv}}", &group, &s)) {
		GVariantIter keys;
		const char *key;
		GVariant *v;
		g_variant_iter_init(&keys, s);
		while (g_variant_iter_next(&keys, "{&sv}", &key, &v)) {
			if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) && !g_str_has_suffix(key, "-flags")) {
				guint32 f = secret_flags(conn, group, g_str_has_prefix(key, "wep-key") ? "wep-key" : key);
				if ((f & AGENT_OWNED) && !(f & NOT_SAVED)) {
					g_autofree char *label = g_strdup_printf("Network secret for %s/%s/%s", id ? id : uuid, group, key);
					ks.store(&SCHEMA, NULL, label, g_variant_get_string(v, NULL), NULL, NULL, NULL, "connection-uuid", uuid,
						"setting-name", group, "setting-key", key, NULL);
				}
			}
			g_variant_unref(v);
		}
		g_variant_unref(s);
	}
}

static void delete_secrets(GVariant *params) {
	g_autoptr(GVariant) conn = NULL;
	const char *path;
	g_variant_get(params, "(@a{sa{sv}}&o)", &conn, &path);
	g_autofree char *uuid = str(conn, "connection", "uuid");
	if (uuid && keyring())
		ks.clear(&SCHEMA, NULL, NULL, NULL, "connection-uuid", uuid, NULL);
}

static void on_call(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *method,
	GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
	if (!strcmp(method, "GetSecrets")) {
		get_secrets(inv, params);
		return;
	}
	if (!strcmp(method, "CancelGetSecrets"))
		cancel_get_secrets(params);
	else if (!strcmp(method, "SaveSecrets"))
		save_secrets(params);
	else if (!strcmp(method, "DeleteSecrets"))
		delete_secrets(params);
	g_dbus_method_invocation_return_value(inv, NULL);
}

// ---- registering, again whenever NetworkManager (re)starts ------------------------------------------

static void on_registered(GObject *src, GAsyncResult *res, gpointer data) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	if (err)
		g_warning("NetworkManager secret agent: %s", err->message);
}

static void on_nm_appeared(GDBusConnection *c, const char *name, const char *owner, gpointer data) {
	g_dbus_connection_call(c, NM_NAME, AGENT_MANAGER_PATH, AGENT_MANAGER, "Register", g_variant_new("(s)", "dev.lnome.Dialogs"),
		NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_registered, NULL);
}

static void on_system(GObject *src, GAsyncResult *res, gpointer data) {
	g_autoptr(GError) err = NULL;
	sys = g_bus_get_finish(res, &err);
	if (!sys)
		return;
	static const GDBusInterfaceVTable vt = {on_call, NULL, NULL, {0}};
	g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(XML, NULL);
	if (!g_dbus_connection_register_object(sys, AGENT_PATH, info->interfaces[0], &vt, NULL, NULL, &err)) {
		g_warning("NetworkManager secret agent: %s", err->message);
		return;
	}
	g_bus_watch_name_on_connection(sys, NM_NAME, G_BUS_NAME_WATCHER_FLAGS_NONE, on_nm_appeared, NULL, NULL, NULL);
}

void nm_agent_start(void) {
	if (!popup_setting_bool("network-passwords", TRUE))
		return;
	g_bus_get(G_BUS_TYPE_SYSTEM, NULL, on_system, NULL);
}

static void demo_done(gboolean ok, const char *password, gboolean choice, gpointer data) {
	char **user = data;
	g_message("demo: %s, user %s", ok ? "connect" : "cancelled", *user ? *user : "-");
	g_free(*user);
	g_free(user);
}

void nm_agent_demo(void) {
	char **user = g_new0(char *, 1);
	ask_show(&(AskSpec){.icon = "network-wireless-symbolic", .title = "Wi-Fi network password",
		.message = "“Eduroam” needs your user name and password.", .password = TRUE, .ok = "_Connect",
		.user_label = "User name", .user_out = user}, demo_done, user);
}
