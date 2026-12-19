// lnome-portal: see portal.h.
#include "portal.h"

#include <string.h>

#define NAME "org.freedesktop.impl.portal.desktop.lnome"
#define PATH "/org/freedesktop/portal/desktop"
#define IMPL "org.freedesktop.impl.portal."

#define CALL_ARGS \
	"<arg type='o' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>"
#define RESULT_ARGS \
	"<arg type='a{sv}' direction='in'/><arg type='u' direction='out'/><arg type='a{sv}' direction='out'/>"
#define CALL_ARGS_SESSION \
	"<arg type='o' direction='in'/><arg type='o' direction='in'/><arg type='s' direction='in'/>"
#define LOCK(what) "<property name='disable-" what "' type='b' access='readwrite'/>"
#define TITLE_ARG "<arg type='s' direction='in'/>"

static const char XML[] =
	"<node>"
	"<interface name='" IMPL "FileChooser'>"
	"<method name='OpenFile'>" CALL_ARGS TITLE_ARG RESULT_ARGS "</method>"
	"<method name='SaveFile'>" CALL_ARGS TITLE_ARG RESULT_ARGS "</method>"
	"<method name='SaveFiles'>" CALL_ARGS TITLE_ARG RESULT_ARGS "</method>"
	"</interface>"
	"<interface name='" IMPL "Screenshot'>"
	"<method name='Screenshot'>" CALL_ARGS RESULT_ARGS "</method>"
	"<method name='PickColor'>" CALL_ARGS RESULT_ARGS "</method>"
	"<property name='version' type='u' access='read'/>"
	"</interface>"
	"<interface name='" IMPL "Access'>"
	"<method name='AccessDialog'>" CALL_ARGS TITLE_ARG TITLE_ARG TITLE_ARG RESULT_ARGS "</method>"
	"</interface>"
	"<interface name='" IMPL "Settings'>"
	"<method name='Read'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
	"<arg type='v' direction='out'/></method>"
	"<method name='ReadAll'><arg type='as' direction='in'/><arg type='a{sa{sv}}' direction='out'/></method>"
	"<signal name='SettingChanged'><arg type='s'/><arg type='s'/><arg type='v'/></signal>"
	"<property name='version' type='u' access='read'/>"
	"</interface>"
	"<interface name='" IMPL "ScreenCast'>"
	"<method name='CreateSession'>" CALL_ARGS_SESSION RESULT_ARGS "</method>"
	"<method name='SelectSources'>" CALL_ARGS_SESSION RESULT_ARGS "</method>"
	"<method name='Start'>" CALL_ARGS_SESSION TITLE_ARG RESULT_ARGS "</method>"
	"<property name='AvailableSourceTypes' type='u' access='read'/>"
	"<property name='AvailableCursorModes' type='u' access='read'/>"
	"<property name='version' type='u' access='read'/>"
	"</interface>"
	"<interface name='" IMPL "AppChooser'>"
	"<method name='ChooseApplication'>" CALL_ARGS "<arg type='as' direction='in'/>" RESULT_ARGS "</method>"
	"<method name='UpdateChoices'><arg type='o' direction='in'/><arg type='as' direction='in'/></method>"
	"</interface>"
	"<interface name='" IMPL "DynamicLauncher'>"
	"<method name='PrepareInstall'>" CALL_ARGS TITLE_ARG "<arg type='v' direction='in'/>" RESULT_ARGS "</method>"
	"<method name='RequestInstallToken'><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/>"
	"<arg type='u' direction='out'/></method>"
	"<property name='SupportedLauncherTypes' type='u' access='read'/>"
	"<property name='version' type='u' access='read'/>"
	"</interface>"
	"<interface name='" IMPL "Account'>"
	"<method name='GetUserInformation'>" CALL_ARGS RESULT_ARGS "</method>"
	"</interface>"
	"<interface name='" IMPL "Wallpaper'>"
	"<method name='SetWallpaperURI'>" CALL_ARGS TITLE_ARG
	"<arg type='a{sv}' direction='in'/><arg type='u' direction='out'/></method>"
	"</interface>"
	"<interface name='" IMPL "Inhibit'>"
	"<method name='Inhibit'>" CALL_ARGS "<arg type='u' direction='in'/><arg type='a{sv}' direction='in'/></method>"
	"<method name='CreateMonitor'>" CALL_ARGS_SESSION TITLE_ARG "<arg type='u' direction='out'/></method>"
	"<method name='QueryEndResponse'><arg type='o' direction='in'/></method>"
	"<signal name='StateChanged'><arg type='o'/><arg type='a{sv}'/></signal>"
	"</interface>"
	"<interface name='" IMPL "Background'>"
	"<method name='GetAppState'><arg type='a{sv}' direction='out'/></method>"
	"<method name='NotifyBackground'>" CALL_ARGS
	"<arg type='u' direction='out'/><arg type='a{sv}' direction='out'/></method>"
	"<method name='EnableAutostart'><arg type='s' direction='in'/><arg type='b' direction='in'/>"
	"<arg type='as' direction='in'/><arg type='u' direction='in'/><arg type='b' direction='out'/></method>"
	"<signal name='RunningApplicationsChanged'/>"
	"</interface>"
	"<interface name='" IMPL "Lockdown'>"
	LOCK("printing") LOCK("save-to-disk") LOCK("application-handlers") LOCK("location") LOCK("camera")
	LOCK("microphone") LOCK("sound-output")
	"</interface>"
	"<interface name='" IMPL "Email'>"
	"<method name='ComposeEmail'>" CALL_ARGS RESULT_ARGS "</method>"
	"</interface>"
	"<interface name='" IMPL "Notification'>"
	"<method name='AddNotification'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
	"<arg type='a{sv}' direction='in'/></method>"
	"<method name='RemoveNotification'><arg type='s' direction='in'/><arg type='s' direction='in'/></method>"
	"<signal name='ActionInvoked'><arg type='s'/><arg type='s'/><arg type='s'/><arg type='av'/></signal>"
	"</interface>"
	"<interface name='" IMPL "Print'>"
	"<method name='PreparePrint'>" CALL_ARGS TITLE_ARG "<arg type='a{sv}' direction='in'/>"
	"<arg type='a{sv}' direction='in'/>" RESULT_ARGS "</method>"
	"<method name='Print'>" CALL_ARGS TITLE_ARG "<arg type='h' direction='in'/>" RESULT_ARGS "</method>"
	"</interface>"
	"<interface name='" IMPL "Request'><method name='Close'/></interface>"
	"<interface name='" IMPL "Session'><method name='Close'/><signal name='Closed'/>"
	"<property name='version' type='u' access='read'/></interface>"
	"</node>";

GDBusConnection *bus;
static GDBusNodeInfo *node;
static GMainLoop *loop;
static int open_requests;

static void rest_soon(void);

// ---- requests -----------------------------------------------------------------------------------

static void request_free(gpointer p) {
	Request *r = p;
	if (r->free_data)
		r->free_data(r->data);
}

Request *request_ref(Request *r) {
	return g_rc_box_acquire(r);
}

void request_unref(Request *r) {
	g_rc_box_release_full(r, request_free);
}

void request_finish(Request *r, guint response, GVariant *results) {
	if (!results)
		results = g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0);
	g_variant_ref_sink(results);
	if (!r->done) {
		r->done = TRUE;
		g_dbus_connection_unregister_object(bus, r->reg);
		g_dbus_method_invocation_return_value(r->inv,
			r->bare ? g_variant_new("(u)", response) : g_variant_new("(u@a{sv})", response, results));
		g_clear_pointer(&r->window, gtk_window_destroy);
		request_unref(r);
		open_requests--;
		rest_soon();
	}
	g_variant_unref(results);
}

static void on_request_method(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *method, GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
	Request *r = data;
	g_dbus_method_invocation_return_value(inv, NULL);
	if (r->cancel)
		r->cancel(r);
	request_finish(r, RESPONSE_FAILED, NULL);
}

GDBusInterfaceInfo *request_interface(void) {
	return g_dbus_node_info_lookup_interface(node, IMPL "Request");
}

Request *request_new(GDBusMethodInvocation *inv, const char *handle) {
	static const GDBusInterfaceVTable vtable = {on_request_method, NULL, NULL, {0}};
	Request *r = g_rc_box_new0(Request);
	open_requests++;
	r->inv = inv;
	r->reg = g_dbus_connection_register_object(bus, handle, request_interface(), &vtable, r, NULL, NULL);
	return r;
}

// ---- sessions -----------------------------------------------------------------------------------

static GHashTable *sessions; // path -> Session

Session *session_find(const char *path) {
	return sessions ? g_hash_table_lookup(sessions, path) : NULL;
}

void session_end(Session *s, gboolean tell) {
	if (tell)
		g_dbus_connection_emit_signal(bus, NULL, s->path, IMPL "Session", "Closed", NULL, NULL);
	g_dbus_connection_unregister_object(bus, s->reg);
	g_hash_table_remove(sessions, s->path);
	if (s->closed)
		s->closed(s);
	g_free(s->path);
	g_free(s);
}

static void on_session_method(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *method, GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
	g_dbus_method_invocation_return_value(inv, NULL);
	session_end(data, FALSE);
}

static GVariant *on_session_property(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *prop, GError **err, gpointer _) {
	return g_variant_new_uint32(1);
}

Session *session_new(const char *path, void (*closed)(Session *s)) {
	static const GDBusInterfaceVTable vtable = {on_session_method, on_session_property, NULL, {0}};
	if (!sessions)
		sessions = g_hash_table_new(g_str_hash, g_str_equal);
	Session *s = g_new0(Session, 1);
	s->path = g_strdup(path);
	s->closed = closed;
	s->reg = g_dbus_connection_register_object(bus, path, g_dbus_node_info_lookup_interface(node, IMPL "Session"),
		&vtable, s, NULL, NULL);
	g_hash_table_insert(sessions, s->path, s);
	return s;
}

// ---- resting ------------------------------------------------------------------------------------
// The first dialog brings GTK in, and it can't be let go of. So some time after the last one, with
// nothing open that has to be remembered, the portal starts itself anew, small again.

#define REST_SECS 60
static guint rest_id;

static gboolean rest(gpointer _) {
	if (open_requests || (sessions && g_hash_table_size(sessions)) || inhibit_busy() || notify_busy() || print_busy())
		return G_SOURCE_CONTINUE;
	rest_id = 0;
	g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
	if (exe && g_str_has_suffix(exe, " (deleted)")) // updated since: the new one
		exe[strlen(exe) - strlen(" (deleted)")] = '\0';
	g_dbus_connection_flush_sync(bus, NULL, NULL);
	if (exe && g_file_test(exe, G_FILE_TEST_IS_EXECUTABLE))
		execl(exe, "lnome-portal", NULL);
	return G_SOURCE_REMOVE; // it can't: everything stays as it is
}

static void rest_soon(void) {
	if (!ui_started())
		return;
	const char *secs = g_getenv("LNOME_PORTAL_REST"); // tests
	g_clear_handle_id(&rest_id, g_source_remove);
	rest_id = g_timeout_add_seconds(secs ? (guint)atoi(secs) : REST_SECS, rest, NULL);
}

void portal_emit(const char *iface, const char *signal, GVariant *args) {
	g_autofree char *name = g_strconcat(IMPL, iface, NULL);
	g_dbus_connection_emit_signal(bus, NULL, PATH, name, signal, args, NULL);
}

// ---- the bus ------------------------------------------------------------------------------------

static void on_method(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *method, GVariant *params, GDBusMethodInvocation *inv, gpointer _) {
	const char *what = iface + strlen(IMPL);
	if (!strcmp(what, "FileChooser"))
		chooser_call(method, params, inv);
	else if (!strcmp(what, "Screenshot"))
		screen_call(method, params, inv);
	else if (!strcmp(what, "Access"))
		access_call(params, inv);
	else if (!strcmp(what, "ScreenCast"))
		cast_call(method, params, inv);
	else if (!strcmp(what, "AppChooser"))
		appchooser_call(method, params, inv);
	else if (!strcmp(what, "DynamicLauncher"))
		launcher_call(method, params, inv);
	else if (!strcmp(what, "Account"))
		account_call(params, inv);
	else if (!strcmp(what, "Wallpaper"))
		wallpaper_call(params, inv);
	else if (!strcmp(what, "Inhibit"))
		inhibit_call(method, params, inv);
	else if (!strcmp(what, "Background"))
		background_call(method, params, inv);
	else if (!strcmp(what, "Email"))
		email_call(params, inv);
	else if (!strcmp(what, "Notification"))
		notify_call(method, params, inv);
	else if (!strcmp(what, "Print"))
		print_call(method, params, inv);
	else
		settings_call(method, params, inv);
}

static GVariant *on_property(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *prop, GError **err, gpointer _) {
	const char *what = iface + strlen(IMPL);
	if (!strcmp(what, "Lockdown"))
		return lockdown_get(prop);
	if (!strcmp(prop, "AvailableSourceTypes")) // screens and windows
		return g_variant_new_uint32(3);
	if (!strcmp(prop, "AvailableCursorModes")) // none, in the picture, beside it
		return g_variant_new_uint32(7);
	if (!strcmp(prop, "SupportedLauncherTypes")) // apps and web apps
		return g_variant_new_uint32(3);
	// ScreenCast 4: can be allowed for good. Screenshot 2: the portal itself asks for permission
	// (through Access) and remembers it.
	return g_variant_new_uint32(!strcmp(what, "ScreenCast") ? 4 : !strcmp(what, "Screenshot") ? 2 : 1);
}

static gboolean on_set_property(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *prop, GVariant *value, GError **err, gpointer _) {
	lockdown_set(prop, g_variant_get_boolean(value)); // the only ones that can be set
	return TRUE;
}

static void on_name_lost(GDBusConnection *c, const char *name, gpointer _) {
	g_main_loop_quit(loop); // another lnome-portal took over, or the bus is gone
}

int main(void) {
	// Cairo: GTK's GL renderer stalls new windows on NVIDIA (Debian 12).
	g_setenv("GSK_RENDERER", "cairo", FALSE);
	// GTK in here must never ask the portal, which is waiting for us.
	g_setenv("GTK_USE_PORTAL", "0", TRUE);

	GError *err = NULL;
	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
	if (!bus) {
		g_printerr("lnome-portal: %s\n", err->message);
		return 1;
	}
	loop = g_main_loop_new(NULL, FALSE);
	node = g_dbus_node_info_new_for_xml(XML, &err);
	if (!node)
		g_error("%s", err->message);
	settings_start();
	lockdown_start();
	static const GDBusInterfaceVTable vtable = {on_method, on_property, on_set_property, {0}};
	for (GDBusInterfaceInfo **i = node->interfaces; *i; i++)
		if (!g_str_has_suffix((*i)->name, ".Request") && !g_str_has_suffix((*i)->name, ".Session")
			&& !g_dbus_connection_register_object(bus, PATH, *i, &vtable, NULL, NULL, &err)) {
			g_printerr("lnome-portal: %s\n", err->message);
			return 1;
		}
	g_bus_own_name_on_connection(bus, NAME,
		G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT | G_BUS_NAME_OWNER_FLAGS_REPLACE, NULL, on_name_lost, NULL, NULL);
	g_main_loop_run(loop);
	return 0;
}
