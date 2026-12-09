// The Screenshot portal (pictures and the colour picker, both done by niri through GNOME's
// org.gnome.Shell.Screenshot interface) and the Access portal (permission questions).
#include "portal.h"

#include <string.h>

// ---- niri ---------------------------------------------------------------------------------------

static void shell_call(Request *r, const char *method, GVariant *args, GAsyncReadyCallback cb) {
	// No timeout: somebody may be choosing an area.
	g_dbus_connection_call(bus, "org.gnome.Shell.Screenshot", "/org/gnome/Shell/Screenshot",
		"org.gnome.Shell.Screenshot", method, args, NULL, G_DBUS_CALL_FLAGS_NONE, G_MAXINT, NULL, cb, request_ref(r));
}

static GVariant *shell_result(GAsyncResult *res, const char *type) {
	g_autoptr(GError) err = NULL;
	GVariant *v = g_dbus_connection_call_finish(bus, res, &err);
	if (!v)
		g_warning("niri: %s", err->message);
	else if (!g_variant_is_of_type(v, G_VARIANT_TYPE(type)))
		g_clear_pointer(&v, g_variant_unref);
	return v;
}

static void finish_uri(Request *r, const char *uri) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", "uri", g_variant_new_string(uri));
	request_finish(r, RESPONSE_OK, g_variant_builder_end(&b));
}

static void on_interactive(GObject *src, GAsyncResult *res, gpointer data) {
	Request *r = data;
	g_autoptr(GVariant) v = shell_result(res, "(bs)");
	gboolean ok = FALSE;
	const char *uri = "";
	if (v)
		g_variant_get(v, "(b&s)", &ok, &uri);
	if (ok)
		finish_uri(r, uri);
	else
		request_finish(r, v ? RESPONSE_CANCELLED : RESPONSE_FAILED, NULL);
	request_unref(r);
}

static void on_screenshot(GObject *src, GAsyncResult *res, gpointer data) {
	Request *r = data;
	g_autoptr(GVariant) v = shell_result(res, "(bs)");
	gboolean ok = FALSE;
	const char *path = "";
	if (v)
		g_variant_get(v, "(b&s)", &ok, &path);
	g_autofree char *uri = ok ? g_filename_to_uri(path, NULL, NULL) : NULL;
	if (uri)
		finish_uri(r, uri);
	else
		request_finish(r, RESPONSE_FAILED, NULL);
	request_unref(r);
}

static void on_color(GObject *src, GAsyncResult *res, gpointer data) {
	Request *r = data;
	g_autoptr(GVariant) v = shell_result(res, "(a{sv})");
	g_autoptr(GVariant) dict = v ? g_variant_get_child_value(v, 0) : NULL;
	g_autoptr(GVariant) color = dict ? g_variant_lookup_value(dict, "color", G_VARIANT_TYPE("(ddd)")) : NULL;
	if (color) {
		GVariantBuilder b;
		g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&b, "{sv}", "color", color);
		request_finish(r, RESPONSE_OK, g_variant_builder_end(&b));
	} else {
		request_finish(r, RESPONSE_CANCELLED, NULL);
	}
	request_unref(r);
}

static gboolean take_screenshot(gpointer data) {
	Request *r = data;
	if (!r->done)
		shell_call(r, "Screenshot", g_variant_new("(bbs)", FALSE, FALSE, ""), on_screenshot);
	return G_SOURCE_REMOVE;
}

// Once the question is off the screen (niri animates windows closing).
static void take_screenshot_soon(Request *r) {
	g_timeout_add_full(G_PRIORITY_DEFAULT, 300, take_screenshot, request_ref(r), (GDestroyNotify)request_unref);
}

static void on_screenshot_allowed(Request *r, gboolean granted) {
	if (granted)
		take_screenshot_soon(r);
	else
		request_finish(r, RESPONSE_CANCELLED, NULL);
}

void screen_call(const char *method, GVariant *params, GDBusMethodInvocation *inv) {
	const char *handle, *app_id, *parent;
	g_autoptr(GVariant) opts = NULL;
	g_variant_get(params, "(&o&s&s@a{sv})", &handle, &app_id, &parent, &opts);
	Request *r = request_new(inv, handle);
	if (!strcmp(method, "PickColor")) {
		shell_call(r, "PickColor", NULL, on_color);
		return;
	}
	gboolean interactive = FALSE, allowed = FALSE;
	g_variant_lookup(opts, "interactive", "b", &interactive);
	g_variant_lookup(opts, "permission_store_checked", "b", &allowed);
	if (interactive) {
		shell_call(r, "InteractiveScreenshot", NULL, on_interactive);
	} else if (allowed) {
		take_screenshot_soon(r);
	} else if (ui_ready()) {
		g_autofree char *name = ui_app_name(app_id);
		g_autofree char *body = g_strdup_printf("%s wants a picture of everything on your screens.", name);
		ui_ask(r, parent, &(Ask){.icon = "camera-photo-symbolic", .title = "Allow a screenshot?", .body = body},
			on_screenshot_allowed);
	} else {
		request_finish(r, RESPONSE_FAILED, NULL);
	}
}

// ---- Access -------------------------------------------------------------------------------------

static void on_access(Request *r, gboolean granted) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", "choices", ui_ask_choices(r));
	request_finish(r, granted ? RESPONSE_OK : RESPONSE_CANCELLED, g_variant_builder_end(&b));
}

void access_call(GVariant *params, GDBusMethodInvocation *inv) {
	const char *handle, *app_id, *parent;
	Ask ask = {0};
	g_autoptr(GVariant) opts = NULL;
	g_variant_get(params, "(&o&s&s&s&s&s@a{sv})", &handle, &app_id, &parent, &ask.title, &ask.subtitle, &ask.body, &opts);
	Request *r = request_new(inv, handle);
	if (!ui_ready()) {
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	g_variant_lookup(opts, "icon", "&s", &ask.icon);
	g_variant_lookup(opts, "grant_label", "&s", &ask.grant);
	g_variant_lookup(opts, "deny_label", "&s", &ask.deny);
	g_autoptr(GVariant) choices = g_variant_lookup_value(opts, "choices", G_VARIANT_TYPE("a(ssa(ss)s)"));
	ask.choices = choices;
	ui_ask(r, parent, &ask, on_access);
}
