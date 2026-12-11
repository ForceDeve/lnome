// lnome-settings: the Notifications page. Do Not Disturb belongs to lnome-notifyd (asked over its
// socket); the apps that ever sent one are listed in ~/.local/state/lnome/notification-apps, which
// lnome-notifyd writes. What each may do is in settings.ini, group "notify <app>".
#include "ui.h"

#include <gio/gunixsocketaddress.h>
#include <string.h>

static struct {
	GtkWidget *dnd, *list, *none;
	GSocketConnection *conn;
	GDataInputStream *in;
	gboolean filling;
} n;

// ---- Do Not Disturb --------------------------------------------------------------------------

static void disconnect_now(void) {
	if (n.conn)
		g_io_stream_close(G_IO_STREAM(n.conn), NULL, NULL);
	g_clear_object(&n.in);
	g_clear_object(&n.conn);
}

static void on_line(GObject *src, GAsyncResult *res, gpointer _) {
	g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(src), res, NULL, NULL);
	if (G_DATA_INPUT_STREAM(src) != n.in)
		return; // an earlier connection
	if (!line) {
		disconnect_now();
		gtk_widget_set_sensitive(n.dnd, FALSE);
		return;
	}
	n.filling = TRUE;
	gtk_switch_set_active(GTK_SWITCH(n.dnd), g_str_has_prefix(line, "{\"t\":\"state\",\"dnd\":true"));
	n.filling = FALSE;
	g_data_input_stream_read_line_async(n.in, G_PRIORITY_DEFAULT, NULL, on_line, NULL);
}

static void connect_now(void) {
	if (n.conn)
		return;
	const char *env = g_getenv("LNOME_NOTIFY_SOCKET"), *display = g_getenv("WAYLAND_DISPLAY");
	g_autofree char *name = g_strdup_printf("lnome-notify-%s.sock", display && *display ? display : "wayland-0");
	g_autofree char *path = env && *env ? g_strdup(env) : g_build_filename(g_get_user_runtime_dir(), name, NULL);
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) addr = g_unix_socket_address_new(path);
	n.conn = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr), NULL, NULL);
	gtk_widget_set_sensitive(n.dnd, n.conn != NULL);
	if (!n.conn)
		return;
	n.in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(n.conn)));
	g_data_input_stream_read_line_async(n.in, G_PRIORITY_DEFAULT, NULL, on_line, NULL);
}

static void on_dnd(GObject *sw, GParamSpec *ps, gpointer _) {
	if (n.filling || !n.conn)
		return;
	const char *cmd = gtk_switch_get_active(GTK_SWITCH(sw)) ? "dnd 1\n" : "dnd 0\n";
	g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(n.conn)), cmd, strlen(cmd), NULL, NULL, NULL);
}

// ---- apps ------------------------------------------------------------------------------------

static const char *const KEYS[][3] = {
	{"enabled", "Notifications", "Off: lnome throws them away"},
	{"popups", "Pop up", "Off: they only go into the list"},
	{"sound", "Sound", NULL},
	{"lock", "On the lock screen", NULL},
};

static void on_key(GObject *sw, GParamSpec *ps, gpointer key) {
	ui_set(g_object_get_data(sw, "group"), key, gtk_switch_get_active(GTK_SWITCH(sw)) ? "true" : "false");
	GtkWidget *rest = g_object_get_data(sw, "list");
	if (!strcmp(key, "enabled"))
		for (GtkWidget *r = gtk_widget_get_next_sibling(gtk_widget_get_first_child(rest)); r; r = gtk_widget_get_next_sibling(r))
			gtk_widget_set_sensitive(r, gtk_switch_get_active(GTK_SWITCH(sw)));
}

static void fill(void);

static gboolean on_closed(GtkWindow *w, gpointer _) {
	fill();
	return FALSE;
}

static void on_app(GtkButton *b, gpointer name) {
	Dialog d = dialog_new(name, NULL);
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(d.column), list);
	g_autofree char *group = g_strdup_printf("notify %s", (char *)name);
	gboolean enabled = TRUE;
	for (size_t i = 0; i < G_N_ELEMENTS(KEYS); i++) {
		g_autofree char *v = ui_get(group, KEYS[i][0]);
		GtkWidget *sw = gtk_switch_new();
		gtk_switch_set_active(GTK_SWITCH(sw), g_strcmp0(v, "false"));
		g_object_set_data_full(G_OBJECT(sw), "group", g_strdup(group), g_free);
		g_object_set_data(G_OBJECT(sw), "list", list);
		g_signal_connect(sw, "notify::active", G_CALLBACK(on_key), (gpointer)KEYS[i][0]);
		GtkWidget *row = make_row(KEYS[i][1], KEYS[i][2], sw);
		sidebar_forget_row(row);
		gtk_list_box_append(GTK_LIST_BOX(list), row);
		if (i == 0)
			enabled = gtk_switch_get_active(GTK_SWITCH(sw));
		else
			gtk_widget_set_sensitive(row, enabled);
	}
	dialog_button(&d, "Done", "suggested-action", NULL, NULL);
	g_signal_connect(d.window, "close-request", G_CALLBACK(on_closed), NULL);
	gtk_window_present(GTK_WINDOW(d.window));
}

static int by_name(const void *a, const void *b) {
	return g_utf8_collate(*(char *const *)a, *(char *const *)b);
}

static void fill(void) {
	clear_list(n.list);
	g_autofree char *path = g_build_filename(g_get_user_state_dir(), "lnome", "notification-apps", NULL);
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
	g_auto(GStrv) apps = g_key_file_get_groups(kf, NULL);
	qsort(apps, g_strv_length(apps), sizeof *apps, by_name);
	for (char **a = apps; *a; a++) {
		g_autofree char *icon = g_key_file_get_string(kf, *a, "icon", NULL);
		LiveRow r = live_row(icon && *icon ? icon : "preferences-system-notifications-symbolic");
		gtk_image_set_pixel_size(GTK_IMAGE(r.icon), 32);
		g_autofree char *group = g_strdup_printf("notify %s", *a);
		g_autofree char *on = ui_get(group, "enabled"), *pop = ui_get(group, "popups");
		live_row_text(&r, *a, !g_strcmp0(on, "false") ? "Off" : !g_strcmp0(pop, "false") ? "In the list only" : NULL);
		GtkWidget *b = live_row_add(&r, gtk_button_new_from_icon_name("go-next-symbolic"));
		gtk_widget_add_css_class(b, "flat");
		char *name = g_strdup(*a);
		g_object_set_data_full(G_OBJECT(b), "name", name, g_free);
		g_signal_connect(b, "clicked", G_CALLBACK(on_app), name);
		gtk_list_box_append(GTK_LIST_BOX(n.list), r.row);
	}
	gtk_widget_set_visible(n.list, *apps != NULL);
	gtk_widget_set_visible(n.none, *apps == NULL);
}

static void on_map(GtkWidget *w, gpointer _) {
	connect_now();
	fill();
}

static void on_unmap(GtkWidget *w, gpointer _) {
	disconnect_now();
}

GtkWidget *notifications_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	add_heading(column, "Do Not Disturb");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	n.dnd = gtk_switch_new();
	g_signal_connect(n.dnd, "notify::active", G_CALLBACK(on_dnd), NULL);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Do Not Disturb", "Nothing pops up but what's urgent", n.dnd));
	options_into(column, "notifications");
	list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	gtk_widget_set_margin_top(list, 12);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Where and how long", "The dot or pill in the top bar, and how long one pops up",
		link_button("Top Bar", "topbar")));
	add_heading(column, "Apps");
	n.none = add_note(column, "Apps show up here once they've sent a notification.");
	n.list = new_list();
	gtk_box_append(GTK_BOX(column), n.list);
	g_signal_connect(scroll, "map", G_CALLBACK(on_map), NULL);
	g_signal_connect(scroll, "unmap", G_CALLBACK(on_unmap), NULL);
	return scroll;
}
