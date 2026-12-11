// lnome-settings: small things several pages need: D-Bus calls, questions, problems, GSettings.
#define _GNU_SOURCE // strcasestr
#include "ui.h"

#include <string.h>

// ---- system bus ------------------------------------------------------------------------------

typedef struct {
	char *name, *path, *iface, *method;
	GVariant *args;
	Reply cb;
	gpointer data;
} Call;

static void call_free(Call *c) {
	g_free(c->name), g_free(c->path), g_free(c->iface), g_free(c->method);
	g_variant_unref(c->args);
	g_free(c);
}

static void answer(Call *c, GVariant *v, GError *err) {
	const char *text = NULL;
	if (err) {
		g_dbus_error_strip_remote_error(err);
		text = err->message;
	}
	if (c->cb)
		c->cb(v, text, c->data);
	else if (err && !strcasestr(text, "auth") && !strcasestr(text, "dismissed")) // not given the password: said enough
		tell("That didn't work", text);
	call_free(c);
}

static void on_answer(GObject *src, GAsyncResult *res, gpointer data) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	answer(data, v, err);
}

static void on_bus(GObject *src, GAsyncResult *res, gpointer data) {
	Call *c = data;
	g_autoptr(GError) err = NULL;
	GDBusConnection *bus = g_bus_get_finish(res, &err); // kept: it's shared
	if (!bus) {
		answer(c, NULL, err);
		return;
	}
	g_dbus_connection_call(bus, c->name, c->path, c->iface, c->method, c->args, NULL,
		G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, G_MAXINT, NULL, on_answer, c);
}

void bus_call(const char *name, const char *path, const char *iface, const char *method, GVariant *args, Reply cb, gpointer data) {
	Call *c = g_new0(Call, 1);
	*c = (Call){g_strdup(name), g_strdup(path), g_strdup(iface), g_strdup(method),
		g_variant_ref_sink(args ? args : g_variant_new("()")), cb, data};
	g_bus_get(G_BUS_TYPE_SYSTEM, NULL, on_bus, c);
}

typedef struct {
	Reply cb;
	gpointer data;
} Unpack;

static void on_properties(GVariant *v, const char *error, gpointer data) {
	Unpack *u = data;
	g_autoptr(GVariant) dict = v ? g_variant_get_child_value(v, 0) : NULL;
	u->cb(dict, error, u->data);
	g_free(u);
}

void bus_properties(const char *name, const char *path, const char *iface, Reply cb, gpointer data) {
	Unpack *u = g_new0(Unpack, 1);
	*u = (Unpack){cb, data};
	bus_call(name, path, "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", iface), on_properties, u);
}

// ---- windows ---------------------------------------------------------------------------------

void tell(const char *title, const char *text) {
	Dialog d = dialog_new(title, text);
	dialog_button(&d, "Close", NULL, NULL, NULL);
	gtk_window_present(GTK_WINDOW(d.window));
}

void confirm(const char *title, const char *text, const char *button, GCallback yes, gpointer data) {
	Dialog d = dialog_new(title, text);
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	GtkWidget *b = dialog_button(&d, button, "destructive-action", yes, data);
	g_signal_connect_swapped(b, "clicked", G_CALLBACK(gtk_window_close), d.window); // after `yes`
	g_object_set_data_full(G_OBJECT(b), "data", data, g_free);
	gtk_window_present(GTK_WINDOW(d.window));
}

// ---- rows ------------------------------------------------------------------------------------

void clear_list(GtkWidget *list) {
	GtkWidget *c;
	while ((c = gtk_widget_get_first_child(list)))
		gtk_list_box_remove(GTK_LIST_BOX(list), c);
}

GtkWidget *add_note(GtkWidget *column, const char *text) {
	GtkWidget *l = gtk_label_new(text);
	gtk_label_set_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_widget_add_css_class(l, "dim-label");
	gtk_widget_set_margin_start(l, 4);
	gtk_widget_set_margin_top(l, 8);
	gtk_widget_set_margin_bottom(l, 8);
	gtk_box_append(GTK_BOX(column), l);
	return l;
}

static void on_link(GtkButton *b, gpointer page) {
	show_page(page);
}

GtkWidget *link_button(const char *label, const char *page) {
	GtkWidget *b = gtk_button_new_with_label(label);
	g_signal_connect(b, "clicked", G_CALLBACK(on_link), (gpointer)page);
	return b;
}

gboolean gsettings_has(const char *schema, const char *key) {
	GSettingsSchemaSource *src = g_settings_schema_source_get_default();
	g_autoptr(GSettingsSchema) s = src ? g_settings_schema_source_lookup(src, schema, TRUE) : NULL;
	return s && g_settings_schema_has_key(s, key);
}

GtkWidget *gsettings_row(const char *schema, const char *key, const char *title, const char *subtitle) {
	if (!gsettings_has(schema, key))
		return NULL;
	GSettings *gs = g_settings_new(schema); // as long as the app
	GtkWidget *sw = gtk_switch_new();
	g_settings_bind(gs, key, sw, "active", G_SETTINGS_BIND_DEFAULT);
	return make_row(title, subtitle, sw);
}

char *command_output(const char *const *argv) {
	char *out = NULL;
	int status;
	if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL, &status, NULL) ||
		!g_spawn_check_wait_status(status, NULL)) {
		g_free(out);
		return NULL;
	}
	return g_strchomp(out);
}
