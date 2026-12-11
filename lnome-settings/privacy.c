// lnome-settings: the Privacy and Accessibility pages, and what the Mouse page has besides its options.
#define _GNU_SOURCE
#include "ui.h"

#include <string.h>

// ---- privacy ---------------------------------------------------------------------------------

#define PS "org.freedesktop.impl.portal.PermissionStore"
#define PS_PATH "/org/freedesktop/impl/portal/PermissionStore"

// What sandboxed apps asked the portal for, and where the answers are kept.
static const struct {
	const char *title, *table, *id;
} ASKED[] = {
	{"Camera", "devices", "camera"},
	{"Microphone", "devices", "microphone"},
	{"Screenshots", "screenshot", "screenshot"},
	{"Running in the background", "background", "background"},
};

static struct {
	GtkWidget *box;
	GDBusConnection *bus;
} pv;

static GVariant *store(const char *method, GVariant *args) {
	return !pv.bus ? NULL : g_dbus_connection_call_sync(pv.bus, PS, PS_PATH, PS, method, args, NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
}

static void on_allow(GObject *sw, GParamSpec *ps, gpointer i) {
	int n = GPOINTER_TO_INT(i);
	const char *const perms[] = {gtk_switch_get_active(GTK_SWITCH(sw)) ? "yes" : "no", NULL};
	g_autoptr(GVariant) v = store("SetPermission", g_variant_new("(sbss^as)", ASKED[n].table, TRUE, ASKED[n].id,
		(const char *)g_object_get_data(sw, "app"), perms));
}

static char *app_name(const char *id, GIcon **icon) {
	g_autofree char *file = g_strdup_printf("%s.desktop", id);
	GList *all = g_app_info_get_all();
	char *name = NULL;
	for (GList *l = all; l && !name; l = l->next)
		if (!g_strcmp0(g_app_info_get_id(l->data), file)) {
			name = g_strdup(g_app_info_get_name(l->data));
			*icon = g_app_info_get_icon(l->data) ? g_object_ref(g_app_info_get_icon(l->data)) : NULL;
		}
	g_list_free_full(all, g_object_unref);
	return name ? name : g_strdup(*id ? id : "Apps that aren't sandboxed");
}

static void on_privacy_map(GtkWidget *w, gpointer _) {
	if (!pv.bus)
		pv.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	GtkWidget *c;
	while ((c = gtk_widget_get_first_child(pv.box)))
		gtk_box_remove(GTK_BOX(pv.box), c);
	gboolean any = FALSE;
	for (size_t i = 0; i < G_N_ELEMENTS(ASKED); i++) {
		g_autoptr(GVariant) v = store("Lookup", g_variant_new("(ss)", ASKED[i].table, ASKED[i].id));
		g_autoptr(GVariant) apps = v ? g_variant_get_child_value(v, 0) : NULL;
		if (!apps || !g_variant_n_children(apps))
			continue;
		any = TRUE;
		add_heading(pv.box, ASKED[i].title);
		GtkWidget *list = new_list();
		gtk_box_append(GTK_BOX(pv.box), list);
		for (gsize j = 0; j < g_variant_n_children(apps); j++) {
			const char *app;
			g_autofree const char **perms = NULL;
			g_variant_get_child(apps, j, "{&s^a&s}", &app, &perms);
			g_autoptr(GIcon) icon = NULL;
			g_autofree char *name = app_name(app, &icon);
			LiveRow r = live_row("application-x-executable");
			if (icon)
				gtk_image_set_from_gicon(GTK_IMAGE(r.icon), icon);
			gtk_image_set_pixel_size(GTK_IMAGE(r.icon), 32);
			live_row_text(&r, name, NULL);
			GtkWidget *sw = live_row_add(&r, gtk_switch_new());
			gtk_switch_set_active(GTK_SWITCH(sw), perms && perms[0] && !strcmp(perms[0], "yes"));
			g_object_set_data_full(G_OBJECT(sw), "app", g_strdup(app), g_free);
			g_signal_connect(sw, "notify::active", G_CALLBACK(on_allow), GINT_TO_POINTER((int)i));
			gtk_list_box_append(GTK_LIST_BOX(list), r.row);
		}
	}
	if (!any)
		add_note(pv.box, "No app has asked for the camera, the microphone or the screen yet.");
}

static void allow_row(GtkWidget *list, const char *key, const char *title) {
	if (!gsettings_has("org.gnome.desktop.privacy", key))
		return;
	GtkWidget *sw = gtk_switch_new();
	g_settings_bind(g_settings_new("org.gnome.desktop.privacy"), key, sw, "active", G_SETTINGS_BIND_INVERT_BOOLEAN);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row(title, NULL, sw));
}

GtkWidget *privacy_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	add_heading(column, "Screen");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Locking", "When the screen locks by itself", link_button("Lock & Idle", "idle")));
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("On the lock screen", "What notifications show there", link_button("Notifications", "notifications")));
	add_heading(column, "Sandboxed apps may use");
	list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	allow_row(list, "disable-camera", "The camera");
	allow_row(list, "disable-microphone", "The microphone");
	add_note(column, "Off: none of them can, whatever they were allowed. Apps that aren't sandboxed (anything that isn't a Flatpak) don't ask, "
		"so this can't stop them.");
	pv.box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(column), pv.box);
	g_signal_connect(scroll, "map", G_CALLBACK(on_privacy_map), NULL);
	return scroll;
}

// ---- accessibility ---------------------------------------------------------------------------

#define IFACE "org.gnome.desktop.interface"
#define LARGE 1.25

static void on_large(GObject *sw, GParamSpec *ps, gpointer gs) {
	g_settings_set_double(gs, "text-scaling-factor", gtk_switch_get_active(GTK_SWITCH(sw)) ? LARGE : 1.0);
}

static void on_reader(GObject *sw, GParamSpec *ps, gpointer _) {
	const char *const start[] = {"orca", "--replace", NULL};
	const char *const stop[] = {"pkill", "-u", g_get_user_name(), "-x", "orca", NULL};
	spawn_detached(gtk_switch_get_active(GTK_SWITCH(sw)) ? start : stop);
}

void access_start(void) {
	if (!gsettings_has("org.gnome.desktop.a11y.applications", "screen-reader-enabled"))
		return;
	g_autoptr(GSettings) gs = g_settings_new("org.gnome.desktop.a11y.applications");
	if (g_settings_get_boolean(gs, "screen-reader-enabled"))
		spawn_detached((const char *const[]){"orca", NULL});
}

static void invert_row(GtkWidget *list, const char *key, const char *title, const char *subtitle) {
	if (!gsettings_has(IFACE, key))
		return;
	GtkWidget *sw = gtk_switch_new();
	g_settings_bind(g_settings_new(IFACE), key, sw, "active", G_SETTINGS_BIND_INVERT_BOOLEAN);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row(title, subtitle, sw));
}

static void append(GtkWidget *list, GtkWidget *row) {
	if (row)
		gtk_list_box_append(GTK_LIST_BOX(list), row);
}

GtkWidget *access_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	add_heading(column, "Seeing");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	GSettings *iface = g_settings_new(IFACE);
	GtkWidget *large = gtk_switch_new();
	gtk_switch_set_active(GTK_SWITCH(large), g_settings_get_double(iface, "text-scaling-factor") >= LARGE);
	g_signal_connect(large, "notify::active", G_CALLBACK(on_large), iface);
	append(list, make_row("Large text", "A quarter bigger; Appearance has any size", large));
	append(list, gsettings_row("org.gnome.desktop.a11y.interface", "high-contrast", "High contrast", "In apps that can"));
	invert_row(list, "enable-animations", "Less motion", "No animations in apps");
	append(list, make_row("lnome's animations", NULL, link_button("Animations", "animations")));
	append(list, make_row("Pointer size", NULL, link_button("Cursor", "cursor")));
	invert_row(list, "overlay-scrolling", "Scroll bars always there", "In apps that can");
	append(list, make_row("Bigger everything", "The display's scale", link_button("Displays", "displays")));

	g_autofree char *orca = g_find_program_in_path("orca");
	if (orca && gsettings_has("org.gnome.desktop.a11y.applications", "screen-reader-enabled")) {
		add_heading(column, "Hearing it instead");
		list = new_list();
		gtk_box_append(GTK_BOX(column), list);
		GtkWidget *sw = gtk_switch_new();
		g_settings_bind(g_settings_new("org.gnome.desktop.a11y.applications"), "screen-reader-enabled", sw, "active", G_SETTINGS_BIND_DEFAULT);
		g_signal_connect(sw, "notify::active", G_CALLBACK(on_reader), NULL);
		append(list, make_row("Screen reader", "Orca reads the screen aloud. Super+Alt+S too", sw));
	}

	add_heading(column, "Typing");
	list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	append(list, make_row("Repeating keys", NULL, link_button("Keyboard", "keyboard")));
	append(list, gsettings_row(IFACE, "cursor-blink", "Blinking text cursor", NULL));
	append(list, gsettings_row("org.gnome.desktop.a11y", "always-show-text-caret", "Text cursor always there", "Also in text that can't be changed"));
	append(list, gsettings_row(IFACE, "gtk-enable-primary-paste", "Middle click pastes", "What was last selected"));

	add_heading(column, "Pointing");
	list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	append(list, make_row("Double-click and pointer speed", NULL, link_button("Mouse", "mouse")));
	return scroll;
}

// ---- mouse -----------------------------------------------------------------------------------

static GtkWidget *test_label;

static void on_test_click(GtkGestureClick *g, int times, double x, double y, gpointer _) {
	guint b = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g));
	const char *which = b == 1 ? "Left" : b == 2 ? "Middle" : b == 3 ? "Right" : "Side";
	g_autofree char *t = g_strdup_printf("%s %s", which, times == 1 ? "click" : times == 2 ? "double click" : "click, many times");
	gtk_label_set_text(GTK_LABEL(test_label), t);
}

static gboolean on_test_scroll(GtkEventControllerScroll *c, double dx, double dy, gpointer _) {
	gtk_label_set_text(GTK_LABEL(test_label), dy > 0 ? "Scrolled down" : dy < 0 ? "Scrolled up" : dx > 0 ? "Scrolled right" : "Scrolled left");
	return TRUE;
}

void mouse_extras(GtkWidget *column) {
	add_heading(column, "Clicking");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	if (gsettings_has("org.gnome.desktop.peripherals.mouse", "double-click")) {
		GtkWidget *scale = new_slider(100, 1000, 50);
		g_settings_bind(g_settings_new("org.gnome.desktop.peripherals.mouse"), "double-click", gtk_range_get_adjustment(GTK_RANGE(scale)), "value",
			G_SETTINGS_BIND_DEFAULT);
		append(list, make_row("Double-click", "How much time there is for the second click", scale));
	}
	test_label = gtk_label_new("Try it here");
	gtk_widget_add_css_class(test_label, "lnome-big");
	gtk_widget_set_size_request(test_label, -1, 110);
	GtkWidget *row = gtk_list_box_row_new();
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), test_label);
	gtk_list_box_append(GTK_LIST_BOX(list), row);
	GtkGesture *click = gtk_gesture_click_new();
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
	g_signal_connect(click, "pressed", G_CALLBACK(on_test_click), NULL);
	gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(click));
	GtkEventController *scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
	g_signal_connect(scroll, "scroll", G_CALLBACK(on_test_scroll), NULL);
	gtk_widget_add_controller(row, scroll);
}
