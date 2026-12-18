// lnome-settings: the Power page's battery, power mode and charging (the switches and times under
// them are rows of the options table). The battery comes from UPower, the power mode from
// power-profiles-daemon; both are system services, followed while they change.
//
// Charge limit: "conservation mode" of Lenovo laptops (the ideapad_acpi driver), a file only root
// can write, so changing it asks for the password (pkexec).
#include "ui.h"

#include <glib/gstdio.h>
#include <math.h>
#include <string.h>
#include <time.h>

#define UP_NAME "org.freedesktop.UPower"
#define UP_PATH "/org/freedesktop/UPower"
#define PPD_NAME "net.hadess.PowerProfiles"
#define PPD_PATH "/net/hadess/PowerProfiles"

enum { UP_LINE_POWER = 1, UP_BATTERY = 2 }; // org.freedesktop.UPower.Device Type

typedef struct {
	GDBusProxy *proxy;
	GtkWidget *row, *text; // NULL for the laptop's own battery
} Device;

static struct {
	GtkWidget *bat_heading, *bat_list;
	GtkWidget *icon, *percent, *state, *bar, *health, *health_row;
	GtkWidget *dev_heading, *dev_list;
	GDBusProxy *upower, *total; // total: all the laptop's batteries as one
	GPtrArray *devices;         // Device*

	GtkWidget *mode_heading, *mode_list, *mode_note;
	GtkWidget *mode[3];
	GDBusProxy *ppd;

	GtkWidget *limit;
	char *limit_path;

	gboolean filling; // widgets are being set
} p;

static const struct {
	const char *id, *title, *subtitle;
} MODES[3] = {
	{"performance", "Performance", "Fastest; more heat, noise and power use"},
	{"balanced", "Balanced", "Fast when it's needed"},
	{"power-saver", "Power saver", "Slower; the battery lasts longer"},
};

// ---- D-Bus properties -----------------------------------------------------------------------

static double prop_double(GDBusProxy *x, const char *name) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(x, name);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE) ? g_variant_get_double(v) : 0;
}

static guint prop_uint(GDBusProxy *x, const char *name) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(x, name);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(v) : 0;
}

static gint64 prop_int(GDBusProxy *x, const char *name) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(x, name);
	if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_INT64))
		return g_variant_get_int64(v);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_INT32) ? g_variant_get_int32(v) : 0;
}

static gboolean prop_bool(GDBusProxy *x, const char *name) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(x, name);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(v);
}

static char *prop_string(GDBusProxy *x, const char *name) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(x, name);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) ? g_variant_dup_string(v, NULL) : g_strdup("");
}

// ---- battery --------------------------------------------------------------------------------

static char *duration(gint64 seconds) {
	int min = (int)(seconds / 60);
	if (min < 1)
		return NULL;
	return min < 60 ? g_strdup_printf("%d min", min) : g_strdup_printf("%d h %d min", min / 60, min % 60);
}

// The top bar's steady estimate ($XDG_RUNTIME_DIR/lnome-battery-estimate, written by lnome-shell
// every 30 s from what the battery lost over the last ten minutes): TRUE while it's fresh.
static gboolean shell_estimate(gint64 *minutes, double *watts) {
	g_autofree char *path = g_build_filename(g_get_user_runtime_dir(), "lnome-battery-estimate", NULL);
	GStatBuf st;
	if (g_stat(path, &st) || time(NULL) - st.st_mtime > 120)
		return FALSE;
	g_autofree char *text = NULL;
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return FALSE;
	gboolean got = FALSE;
	for (char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
		if (g_str_has_prefix(l, "minutes=") && minutes)
			*minutes = g_ascii_strtoll(l + 8, NULL, 10), got = TRUE;
		else if (g_str_has_prefix(l, "watts=") && watts)
			*watts = g_ascii_strtod(l + 6, NULL);
	}
	return got;
}

static char *battery_state(void) {
	guint state = prop_uint(p.total, "State");
	gboolean charging = state == 1, draining = state == 2;
	gint64 secs = prop_int(p.total, charging ? "TimeToFull" : "TimeToEmpty");
	double watts = prop_double(p.total, "EnergyRate");
	gint64 min = 0;
	if (draining && shell_estimate(&min, &watts))
		secs = min * 60; // steady, and the same as the top bar
	g_autofree char *left = duration(secs);
	g_autofree char *rate = (charging || draining) && watts >= 0.1 ? g_strdup_printf(" · %.1f W", watts) : g_strdup("");
	if (charging)
		return left ? g_strdup_printf("Charging, full in %s%s", left, rate) : g_strdup_printf("Charging%s", rate);
	if (draining)
		return left ? g_strdup_printf("%s left%s", left, rate) : g_strdup_printf("On battery%s", rate);
	if (state == 3)
		return g_strdup("Empty");
	if (state == 4)
		return g_strdup("Full, plugged in");
	return g_strdup("Plugged in, not charging");
}

static void fill_battery(void) {
	gboolean here = p.total && prop_bool(p.total, "IsPresent") && prop_uint(p.total, "Type") == UP_BATTERY;
	gtk_widget_set_visible(p.bat_heading, here);
	gtk_widget_set_visible(p.bat_list, here);
	if (!here)
		return;
	double percent = prop_double(p.total, "Percentage");
	g_autofree char *text = g_strdup_printf("%.0f %%", percent);
	g_autofree char *state = battery_state();
	g_autofree char *icon = prop_string(p.total, "IconName");
	gtk_label_set_text(GTK_LABEL(p.percent), text);
	gtk_label_set_text(GTK_LABEL(p.state), state);
	gtk_level_bar_set_value(GTK_LEVEL_BAR(p.bar), CLAMP(percent, 0, 100));
	gtk_image_set_from_icon_name(GTK_IMAGE(p.icon), *icon ? icon : "battery-symbolic");

	gboolean known = FALSE;
	for (guint i = 0; i < p.devices->len && !known; i++) {
		GDBusProxy *x = ((Device *)g_ptr_array_index(p.devices, i))->proxy;
		double health = prop_double(x, "Capacity");
		if (prop_uint(x, "Type") != UP_BATTERY || !prop_bool(x, "PowerSupply") || health <= 0)
			continue;
		known = TRUE;
		int cycles = (int)prop_int(x, "ChargeCycles");
		g_autofree char *h = cycles > 0 ? g_strdup_printf("%.0f %% · %d charges", health, cycles) : g_strdup_printf("%.0f %%", health);
		gtk_label_set_text(GTK_LABEL(p.health), h);
	}
	gtk_widget_set_visible(p.health_row, known);
}

// ---- mice, headphones and so on -------------------------------------------------------------

static void device_free(gpointer data) {
	Device *x = data;
	if (x->row)
		gtk_list_box_remove(GTK_LIST_BOX(p.dev_list), x->row);
	g_signal_handlers_disconnect_by_data(x->proxy, x);
	g_object_unref(x->proxy);
	g_free(x);
}

static const char *device_kind(guint type) {
	switch (type) {
	case 5: return "Mouse";
	case 6: return "Keyboard";
	case 8: return "Phone";
	case 9: return "Media player";
	case 10: return "Tablet";
	case 12: return "Game controller";
	case 13: return "Pen";
	case 14: return "Touchpad";
	case 17: return "Headset";
	case 18: return "Speakers";
	case 19: return "Headphones";
	}
	return "Device";
}

static void fill_device(Device *x) {
	if (!x->row)
		return;
	gboolean here = prop_bool(x->proxy, "IsPresent");
	gtk_widget_set_visible(x->row, here);
	g_autofree char *text = g_strdup_printf("%.0f %%", prop_double(x->proxy, "Percentage"));
	gtk_label_set_text(GTK_LABEL(x->text), text);
}

static void show_devices(void) {
	gboolean any = FALSE;
	for (guint i = 0; i < p.devices->len; i++) {
		Device *x = g_ptr_array_index(p.devices, i);
		any |= x->row && gtk_widget_get_visible(x->row);
	}
	gtk_widget_set_visible(p.dev_heading, any);
	gtk_widget_set_visible(p.dev_list, any);
}

static void on_device_changed(GDBusProxy *proxy, GVariant *changed, char **gone, gpointer data) {
	fill_device(data);
	show_devices();
	fill_battery();
}

static Device *find_device(const char *path) {
	for (guint i = 0; i < p.devices->len; i++) {
		Device *x = g_ptr_array_index(p.devices, i);
		if (!strcmp(g_dbus_proxy_get_object_path(x->proxy), path))
			return x;
	}
	return NULL;
}

static void on_device(GObject *src, GAsyncResult *res, gpointer _) {
	GDBusProxy *proxy = g_dbus_proxy_new_finish(res, NULL);
	if (!proxy)
		return;
	guint type = prop_uint(proxy, "Type");
	if (type <= UP_LINE_POWER || find_device(g_dbus_proxy_get_object_path(proxy))) {
		g_object_unref(proxy);
		return;
	}
	Device *x = g_new0(Device, 1);
	x->proxy = proxy;
	if (type != UP_BATTERY || !prop_bool(proxy, "PowerSupply")) {
		g_autofree char *model = prop_string(proxy, "Model");
		x->text = gtk_label_new(NULL);
		x->row = make_row(*model ? model : device_kind(type), *model ? device_kind(type) : NULL, x->text);
		sidebar_forget_row(x->row); // it goes when the device does
		gtk_list_box_append(GTK_LIST_BOX(p.dev_list), x->row);
	}
	g_ptr_array_add(p.devices, x);
	g_signal_connect(proxy, "g-properties-changed", G_CALLBACK(on_device_changed), x);
	on_device_changed(proxy, NULL, NULL, x);
}

static void add_device(const char *path) {
	g_dbus_proxy_new(g_dbus_proxy_get_connection(p.upower), G_DBUS_PROXY_FLAGS_NONE, NULL, UP_NAME, path, UP_NAME ".Device",
		NULL, on_device, NULL);
}

static void on_devices(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GVariant) v = g_dbus_proxy_call_finish(G_DBUS_PROXY(src), res, NULL);
	if (!v || !g_variant_is_of_type(v, G_VARIANT_TYPE("(ao)")))
		return;
	g_autoptr(GVariant) paths = g_variant_get_child_value(v, 0);
	for (gsize i = 0; i < g_variant_n_children(paths); i++) {
		const char *path;
		g_variant_get_child(paths, i, "&o", &path);
		add_device(path);
	}
}

static void on_upower_signal(GDBusProxy *proxy, const char *sender, const char *name, GVariant *params, gpointer _) {
	const char *path;
	if (!g_variant_is_of_type(params, G_VARIANT_TYPE("(o)")))
		return;
	g_variant_get(params, "(&o)", &path);
	if (!strcmp(name, "DeviceAdded")) {
		add_device(path);
	} else if (!strcmp(name, "DeviceRemoved")) {
		Device *x = find_device(path);
		if (x)
			g_ptr_array_remove(p.devices, x);
		show_devices();
		fill_battery();
	}
}

static void on_total_changed(GDBusProxy *proxy, GVariant *changed, char **gone, gpointer _) {
	fill_battery();
}

static void on_total(GObject *src, GAsyncResult *res, gpointer _) {
	p.total = g_dbus_proxy_new_finish(res, NULL);
	if (p.total)
		g_signal_connect(p.total, "g-properties-changed", G_CALLBACK(on_total_changed), NULL);
	fill_battery();
}

static void on_upower(GObject *src, GAsyncResult *res, gpointer _) {
	p.upower = g_dbus_proxy_new_for_bus_finish(res, NULL);
	if (!p.upower)
		return;
	g_signal_connect(p.upower, "g-signal", G_CALLBACK(on_upower_signal), NULL);
	g_dbus_proxy_new(g_dbus_proxy_get_connection(p.upower), G_DBUS_PROXY_FLAGS_NONE, NULL, UP_NAME,
		UP_PATH "/devices/DisplayDevice", UP_NAME ".Device", NULL, on_total, NULL);
	g_dbus_proxy_call(p.upower, "EnumerateDevices", NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_devices, NULL);
}

// ---- power mode -----------------------------------------------------------------------------

static void fill_mode(void) {
	g_autofree char *active = p.ppd ? prop_string(p.ppd, "ActiveProfile") : g_strdup("");
	gboolean here = *active != '\0';
	gtk_widget_set_visible(p.mode_heading, here);
	gtk_widget_set_visible(p.mode_list, here);
	gtk_widget_set_visible(p.mode_note, FALSE);
	if (!here)
		return;

	g_autoptr(GVariant) profiles = g_dbus_proxy_get_cached_property(p.ppd, "Profiles");
	p.filling = TRUE;
	for (int i = 0; i < 3; i++) {
		gboolean has = FALSE;
		for (gsize j = 0; profiles && j < g_variant_n_children(profiles); j++) {
			g_autoptr(GVariant) one = g_variant_get_child_value(profiles, j);
			const char *id;
			has |= g_variant_lookup(one, "Profile", "&s", &id) && !strcmp(id, MODES[i].id);
		}
		gtk_widget_set_visible(gtk_widget_get_ancestor(p.mode[i], GTK_TYPE_LIST_BOX_ROW), has);
		if (!strcmp(active, MODES[i].id))
			gtk_check_button_set_active(GTK_CHECK_BUTTON(p.mode[i]), TRUE);
	}
	p.filling = FALSE;

	g_autofree char *why = prop_string(p.ppd, "PerformanceDegraded");
	if (*why && !strcmp(active, "performance")) {
		gtk_label_set_text(GTK_LABEL(p.mode_note),
			!strcmp(why, "lap-detected") ? "Slowed down for now: the computer seems to be on your lap."
			: !strcmp(why, "high-operating-temperature") ? "Slowed down for now: the computer is hot."
														 : "Slowed down for now.");
		gtk_widget_set_visible(p.mode_note, TRUE);
	}
}

static void on_mode_set(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_proxy_call_finish(G_DBUS_PROXY(src), res, &err);
	if (!v) {
		g_warning("power mode: %s", err->message);
		fill_mode(); // back to what it is
	}
}

static void on_mode(GtkCheckButton *button, gpointer i) {
	if (p.filling || !p.ppd || !gtk_check_button_get_active(button))
		return;
	g_dbus_proxy_call(p.ppd, "org.freedesktop.DBus.Properties.Set",
		g_variant_new("(ssv)", PPD_NAME, "ActiveProfile", g_variant_new_string(MODES[GPOINTER_TO_INT(i)].id)),
		G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_mode_set, NULL);
}

static void on_ppd_changed(GDBusProxy *proxy, GVariant *changed, char **gone, gpointer _) {
	fill_mode();
}

static void on_ppd(GObject *src, GAsyncResult *res, gpointer _) {
	p.ppd = g_dbus_proxy_new_for_bus_finish(res, NULL);
	if (p.ppd)
		g_signal_connect(p.ppd, "g-properties-changed", G_CALLBACK(on_ppd_changed), NULL);
	fill_mode();
}

// ---- charge limit ---------------------------------------------------------------------------

static char *find_limit(void) {
	const char *base = g_getenv("LNOME_SETTINGS_IDEAPAD"); // tests
	if (!base)
		base = "/sys/bus/platform/drivers/ideapad_acpi";
	g_autoptr(GDir) dir = g_dir_open(base, 0, NULL);
	const char *name;
	while (dir && (name = g_dir_read_name(dir))) {
		char *path = g_build_filename(base, name, "conservation_mode", NULL);
		if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
			return path;
		g_free(path);
	}
	return NULL;
}

static void fill_limit(void) {
	g_autofree char *text = NULL;
	if (!g_file_get_contents(p.limit_path, &text, NULL, NULL))
		return;
	gboolean was = p.filling;
	p.filling = TRUE;
	gtk_switch_set_active(GTK_SWITCH(p.limit), g_ascii_strtoll(text, NULL, 10) != 0);
	p.filling = was;
}

static void on_limit_done(GObject *src, GAsyncResult *res, gpointer _) {
	g_subprocess_wait_finish(G_SUBPROCESS(src), res, NULL);
	gtk_widget_set_sensitive(p.limit, TRUE);
	fill_limit(); // as it is now, also after Cancel
}

static void on_limit(GObject *sw, GParamSpec *ps, gpointer _) {
	if (p.filling)
		return;
	g_autoptr(GSubprocess) run = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, NULL, "pkexec", "/bin/sh", "-c", "echo \"$1\" >\"$2\"",
		"sh", gtk_switch_get_active(GTK_SWITCH(sw)) ? "1" : "0", p.limit_path, NULL);
	if (!run) {
		fill_limit();
		return;
	}
	gtk_widget_set_sensitive(p.limit, FALSE);
	g_subprocess_wait_async(run, NULL, on_limit_done, NULL);
}

// ---- suspend ------------------------------------------------------------------------------------

static void on_can_suspend(GObject *src, GAsyncResult *res, gpointer note) {
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
	const char *can = "na";
	if (v)
		g_variant_get(v, "(&s)", &can);
	if (!strcmp(can, "yes") || !strcmp(can, "challenge"))
		return;
	// E.g. sleep.target masked: logind then refuses every suspend.
	gtk_widget_set_visible(note, TRUE);
	gtk_widget_set_sensitive(option_row_of("power", "suspend-battery"), FALSE);
	gtk_widget_set_sensitive(option_row_of("power", "suspend-plugged"), FALSE);
}

static void on_system_bus(GObject *src, GAsyncResult *res, gpointer note) {
	GDBusConnection *bus = g_bus_get_finish(res, NULL);
	if (bus)
		g_dbus_connection_call(bus, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
			"CanSuspend", NULL, G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_can_suspend, note);
}

// ---- the page -----------------------------------------------------------------------------------

static GtkWidget *note(GtkWidget *column, const char *text) {
	GtkWidget *l = gtk_label_new(text);
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_label_set_wrap(GTK_LABEL(l), TRUE);
	gtk_widget_add_css_class(l, "subtitle");
	gtk_widget_set_margin_top(l, 8);
	gtk_widget_set_margin_start(l, 4);
	gtk_widget_set_visible(l, FALSE);
	gtk_box_append(GTK_BOX(column), l);
	return l;
}

static GtkWidget *battery_row(void) {
	GtkWidget *row = gtk_list_box_row_new();
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	p.icon = gtk_image_new_from_icon_name("battery-symbolic");
	gtk_image_set_pixel_size(GTK_IMAGE(p.icon), 24);
	p.percent = gtk_label_new(NULL);
	gtk_widget_add_css_class(p.percent, "lnome-big");
	p.state = gtk_label_new(NULL);
	gtk_widget_add_css_class(p.state, "subtitle");
	gtk_widget_set_hexpand(p.state, TRUE);
	gtk_label_set_xalign(GTK_LABEL(p.state), 1);
	gtk_box_append(GTK_BOX(h), p.icon);
	gtk_box_append(GTK_BOX(h), p.percent);
	gtk_box_append(GTK_BOX(h), p.state);
	gtk_box_append(GTK_BOX(v), h);
	p.bar = gtk_level_bar_new_for_interval(0, 100);
	gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(p.bar), GTK_LEVEL_BAR_OFFSET_LOW, 10);
	gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(p.bar), GTK_LEVEL_BAR_OFFSET_HIGH, 20);
	gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(p.bar), GTK_LEVEL_BAR_OFFSET_FULL, 100);
	gtk_box_append(GTK_BOX(v), p.bar);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), v);
	return row;
}

GtkWidget *power_page(void) {
	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);
	p.devices = g_ptr_array_new_with_free_func(device_free);

	p.bat_heading = add_heading(column, "Battery");
	p.bat_list = new_list();
	gtk_box_append(GTK_BOX(column), p.bat_list);
	gtk_list_box_append(GTK_LIST_BOX(p.bat_list), battery_row());
	p.health = gtk_label_new(NULL);
	p.health_row = make_row("Battery health", "How much it still holds, of what it held when new", p.health);
	gtk_list_box_append(GTK_LIST_BOX(p.bat_list), p.health_row);
	p.limit_path = find_limit();
	if (p.limit_path) {
		p.limit = gtk_switch_new();
		fill_limit();
		g_signal_connect(p.limit, "notify::active", G_CALLBACK(on_limit), NULL);
		gtk_list_box_append(GTK_LIST_BOX(p.bat_list),
			make_row("Limit charging", "Stops at about 60 %, so the battery ages slower: good for a computer that's "
				"mostly plugged in. Asks for your password", p.limit));
	}

	p.dev_heading = add_heading(column, "Devices");
	p.dev_list = new_list();
	gtk_box_append(GTK_BOX(column), p.dev_list);

	p.mode_heading = add_heading(column, "Power mode");
	p.mode_list = new_list();
	gtk_box_append(GTK_BOX(column), p.mode_list);
	for (int i = 0; i < 3; i++) {
		p.mode[i] = gtk_check_button_new();
		if (i)
			gtk_check_button_set_group(GTK_CHECK_BUTTON(p.mode[i]), GTK_CHECK_BUTTON(p.mode[0]));
		g_signal_connect(p.mode[i], "toggled", G_CALLBACK(on_mode), GINT_TO_POINTER(i));
		gtk_list_box_append(GTK_LIST_BOX(p.mode_list), make_row(MODES[i].title, MODES[i].subtitle, p.mode[i]));
	}
	p.mode_note = note(column, NULL);

	options_into(column, "power");
	GtkWidget *no_sleep = note(column, "Suspending by itself doesn't work here: suspend is turned off in this computer's "
		"system settings (systemd).");
	// Right under the rows it's about.
	gtk_box_reorder_child_after(GTK_BOX(column), no_sleep, gtk_widget_get_parent(option_row_of("power", "suspend-plugged")));

	fill_battery();
	show_devices();
	fill_mode();
	g_dbus_proxy_new_for_bus(G_BUS_TYPE_SYSTEM, G_DBUS_PROXY_FLAGS_NONE, NULL, UP_NAME, UP_PATH, UP_NAME, NULL, on_upower, NULL);
	g_dbus_proxy_new_for_bus(G_BUS_TYPE_SYSTEM, G_DBUS_PROXY_FLAGS_NONE, NULL, PPD_NAME, PPD_PATH, PPD_NAME, NULL, on_ppd, NULL);
	g_bus_get(G_BUS_TYPE_SYSTEM, NULL, on_system_bus, no_sleep);
	return scroll;
}
