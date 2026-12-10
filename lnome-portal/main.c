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
	"<interface name='" IMPL "Request'><method name='Close'/></interface>"
	"</node>";

GDBusConnection *bus;
static GDBusNodeInfo *node;
static GMainLoop *loop;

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
		g_dbus_method_invocation_return_value(r->inv, g_variant_new("(u@a{sv})", response, results));
		g_clear_pointer(&r->window, gtk_window_destroy);
		request_unref(r);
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

Request *request_new(GDBusMethodInvocation *inv, const char *handle) {
	static const GDBusInterfaceVTable vtable = {on_request_method, NULL, NULL, {0}};
	Request *r = g_rc_box_new0(Request);
	r->inv = inv;
	r->reg = g_dbus_connection_register_object(bus, handle,
		g_dbus_node_info_lookup_interface(node, IMPL "Request"), &vtable, r, NULL, NULL);
	return r;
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
	else
		settings_call(method, params, inv);
}

static GVariant *on_property(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *prop, GError **err, gpointer _) {
	// Screenshot 2: the portal itself asks for permission (through Access) and remembers it.
	return g_variant_new_uint32(g_str_has_suffix(iface, ".Screenshot") ? 2 : 1);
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
	static const GDBusInterfaceVTable vtable = {on_method, on_property, NULL, {0}};
	for (GDBusInterfaceInfo **i = node->interfaces; *i; i++)
		if (!g_str_has_suffix((*i)->name, ".Request")
			&& !g_dbus_connection_register_object(bus, PATH, *i, &vtable, NULL, NULL, &err)) {
			g_printerr("lnome-portal: %s\n", err->message);
			return 1;
		}
	g_bus_own_name_on_connection(bus, NAME,
		G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT | G_BUS_NAME_OWNER_FLAGS_REPLACE, NULL, on_name_lost, NULL, NULL);
	g_main_loop_run(loop);
	return 0;
}
