// lnome-settings: the Network page: cables (NetworkManager's wired devices) and the proxy (GSettings,
// as browsers and GTK apps read it).
#include "ui.h"

#include <arpa/inet.h>
#include <string.h>

#define NM "org.freedesktop.NetworkManager"
#define NM_PATH "/org/freedesktop/NetworkManager"
#define SETTING_IFACE NM ".Settings.Connection"

enum { TYPE_ETHERNET = 1, UNAVAILABLE = 20, DISCONNECTED = 30, ACTIVATED = 100 };

static struct {
	GDBusConnection *bus;
	GtkWidget *list, *none;
	guint soon, watch;
	GSettings *proxy;
	GtkWidget *mode, *manual, *auto_list;
} n;

// NetworkManager answers in a few milliseconds, or isn't there.
static GVariant *ask(const char *path, const char *iface, const char *method, GVariant *args) {
	return !n.bus ? NULL : g_dbus_connection_call_sync(n.bus, NM, path, iface, method, args, NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, NULL);
}

static GVariant *all_of(const char *path, const char *iface) {
	g_autoptr(GVariant) v = ask(path, "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", iface));
	return v ? g_variant_get_child_value(v, 0) : g_variant_ref_sink(g_variant_new("a{sv}", NULL));
}

static const char *path_in(GVariant *d, const char *key) {
	const char *p = NULL;
	return g_variant_lookup(d, key, "&o", &p) && strcmp(p, "/") ? p : NULL;
}

static void refresh(void);

static gboolean on_soon(gpointer _) {
	n.soon = 0;
	refresh();
	return G_SOURCE_REMOVE;
}

static void refresh_soon(void) {
	if (!n.soon)
		n.soon = g_timeout_add(300, on_soon, NULL);
}

static void on_done(GVariant *v, const char *error, gpointer _) {
	if (!v)
		tell("That didn't work", error);
	refresh_soon();
}

static void on_toggle(GtkButton *b, gpointer dev) {
	if (g_object_get_data(G_OBJECT(b), "on"))
		bus_call(NM, dev, NM ".Device", "Disconnect", NULL, on_done, NULL);
	else
		bus_call(NM, NM_PATH, NM, "ActivateConnection", g_variant_new("(ooo)", "/", dev, "/"), on_done, NULL);
}

// ---- addresses -------------------------------------------------------------------------------

static struct {
	GtkWidget *window, *how, *address, *prefix, *gateway, *dns, *ok;
	char *connection, *device;
} ip;

static gboolean is_ip(const char *s) {
	struct in_addr a;
	return inet_pton(AF_INET, s, &a) == 1;
}

static const char *text(GtkWidget *e) {
	return gtk_editable_get_text(GTK_EDITABLE(e));
}

static gboolean dns_ok(void) {
	g_auto(GStrv) w = g_strsplit_set(text(ip.dns), ", ", -1);
	for (char **x = w; *x; x++)
		if (**x && !is_ip(*x))
			return FALSE;
	return TRUE;
}

static void ip_check(GtkWidget *w, gpointer _) {
	gboolean manual = gtk_drop_down_get_selected(GTK_DROP_DOWN(ip.how)) == 1;
	gtk_widget_set_sensitive(ip.address, manual);
	gtk_widget_set_sensitive(ip.prefix, manual);
	gtk_widget_set_sensitive(ip.gateway, manual);
	gtk_widget_set_sensitive(ip.ok, dns_ok() && (!manual || (is_ip(text(ip.address)) && (!*text(ip.gateway) || is_ip(text(ip.gateway))))));
}

static void on_ip_how(GObject *dd, GParamSpec *ps, gpointer _) {
	ip_check(NULL, NULL);
}

static void on_updated(GVariant *v, const char *error, gpointer _) {
	if (!v)
		tell("The addresses weren't changed", error);
	else // again, so they count
		bus_call(NM, NM_PATH, NM, "ActivateConnection", g_variant_new("(ooo)", ip.connection, ip.device, "/"), on_done, NULL);
}

static void on_ip_ok(GtkButton *b, gpointer _) {
	g_autoptr(GVariant) v = ask(ip.connection, SETTING_IFACE, "GetSettings", NULL);
	if (!v)
		return;
	g_autoptr(GVariant) old = g_variant_get_child_value(v, 0);
	gboolean manual = gtk_drop_down_get_selected(GTK_DROP_DOWN(ip.how)) == 1;
	GVariantBuilder out;
	g_variant_builder_init(&out, G_VARIANT_TYPE("a{sa{sv}}"));
	GVariantIter it;
	const char *group;
	GVariant *dict;
	g_autoptr(GVariant) ipv4 = NULL;
	g_variant_iter_init(&it, old);
	while (g_variant_iter_next(&it, "{&s@a{sv}}", &group, &dict)) {
		if (!strcmp(group, "ipv4"))
			ipv4 = g_steal_pointer(&dict);
		else
			g_variant_builder_add(&out, "{s@a{sv}}", group, dict);
		g_clear_pointer(&dict, g_variant_unref);
	}
	GVariantDict d;
	g_variant_dict_init(&d, ipv4);
	for (const char *const *x = (const char *const[]){"addresses", "address-data", "gateway", "dns", "dns-data", "routes", NULL}; *x; x++)
		g_variant_dict_remove(&d, *x);
	g_variant_dict_insert(&d, "method", "s", manual ? "manual" : "auto");
	if (manual) {
		GVariantBuilder list, one;
		g_variant_builder_init(&list, G_VARIANT_TYPE("aa{sv}"));
		g_variant_builder_init(&one, G_VARIANT_TYPE("a{sv}"));
		g_variant_builder_add(&one, "{sv}", "address", g_variant_new_string(text(ip.address)));
		g_variant_builder_add(&one, "{sv}", "prefix", g_variant_new_uint32(gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(ip.prefix))));
		g_variant_builder_add(&list, "a{sv}", &one);
		g_variant_dict_insert_value(&d, "address-data", g_variant_builder_end(&list));
		if (*text(ip.gateway))
			g_variant_dict_insert(&d, "gateway", "s", text(ip.gateway));
	}
	GVariantBuilder dns;
	g_variant_builder_init(&dns, G_VARIANT_TYPE("au"));
	g_auto(GStrv) w = g_strsplit_set(text(ip.dns), ", ", -1);
	gboolean own_dns = FALSE;
	for (char **x = w; *x; x++) {
		struct in_addr a;
		if (inet_pton(AF_INET, *x, &a) == 1) {
			g_variant_builder_add(&dns, "u", a.s_addr);
			own_dns = TRUE;
		}
	}
	g_variant_dict_insert_value(&d, "dns", g_variant_builder_end(&dns));
	g_variant_dict_insert(&d, "ignore-auto-dns", "b", own_dns);
	g_variant_builder_add(&out, "{s@a{sv}}", "ipv4", g_variant_dict_end(&d));
	bus_call(NM, ip.connection, SETTING_IFACE, "Update", g_variant_new("(a{sa{sv}})", &out), on_updated, NULL);
	gtk_window_close(GTK_WINDOW(ip.window));
}

static void on_ip(GtkButton *b, gpointer dev) {
	g_autoptr(GVariant) props = all_of(dev, NM ".Device");
	const char *active = path_in(props, "ActiveConnection");
	g_autoptr(GVariant) ac = active ? all_of(active, NM ".Connection.Active") : NULL;
	const char *connection = ac ? path_in(ac, "Connection") : NULL;
	g_autoptr(GVariant) v = connection ? ask(connection, SETTING_IFACE, "GetSettings", NULL) : NULL;
	if (!v)
		return;
	g_autoptr(GVariant) all = g_variant_get_child_value(v, 0);
	g_autoptr(GVariant) v4 = g_variant_lookup_value(all, "ipv4", G_VARIANT_TYPE_VARDICT);
	g_free(ip.connection), g_free(ip.device);
	ip.connection = g_strdup(connection);
	ip.device = g_strdup(dev);

	Dialog d = dialog_new("Addresses", NULL);
	ip.window = d.window;
	ip.how = gtk_drop_down_new_from_strings((const char *const[]){"Automatic", "Set here", NULL});
	dialog_field(&d, "IPv4", ip.how);
	dialog_field(&d, "Address", ip.address = gtk_entry_new());
	ip.prefix = gtk_spin_button_new_with_range(1, 32, 1);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(ip.prefix), 24);
	dialog_field(&d, "Network size", ip.prefix);
	dialog_field(&d, "Gateway", ip.gateway = gtk_entry_new());
	dialog_field(&d, "Name servers", ip.dns = gtk_entry_new());
	gtk_entry_set_placeholder_text(GTK_ENTRY(ip.dns), "Automatic");
	const char *s;
	if (v4) {
		if (g_variant_lookup(v4, "method", "&s", &s) && !strcmp(s, "manual"))
			gtk_drop_down_set_selected(GTK_DROP_DOWN(ip.how), 1);
		g_autoptr(GVariant) list = g_variant_lookup_value(v4, "address-data", G_VARIANT_TYPE("aa{sv}"));
		if (list && g_variant_n_children(list)) {
			g_autoptr(GVariant) one = g_variant_get_child_value(list, 0);
			guint prefix;
			if (g_variant_lookup(one, "address", "&s", &s))
				gtk_editable_set_text(GTK_EDITABLE(ip.address), s);
			if (g_variant_lookup(one, "prefix", "u", &prefix))
				gtk_spin_button_set_value(GTK_SPIN_BUTTON(ip.prefix), prefix);
		}
		if (g_variant_lookup(v4, "gateway", "&s", &s))
			gtk_editable_set_text(GTK_EDITABLE(ip.gateway), s);
		g_autoptr(GVariant) dns = g_variant_lookup_value(v4, "dns", G_VARIANT_TYPE("au"));
		GString *t = g_string_new(NULL);
		for (gsize i = 0; dns && i < g_variant_n_children(dns); i++) {
			struct in_addr a;
			char buf[INET_ADDRSTRLEN];
			g_variant_get_child(dns, i, "u", &a.s_addr);
			g_string_append_printf(t, "%s%s", t->len ? ", " : "", inet_ntop(AF_INET, &a, buf, sizeof buf));
		}
		gtk_editable_set_text(GTK_EDITABLE(ip.dns), t->str);
		g_string_free(t, TRUE);
	}
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	ip.ok = dialog_button(&d, "Apply", "suggested-action", G_CALLBACK(on_ip_ok), NULL);
	g_signal_connect(ip.how, "notify::selected", G_CALLBACK(on_ip_how), NULL);
	for (GtkWidget **e = (GtkWidget *[]){ip.address, ip.gateway, ip.dns, NULL}; *e; e++)
		g_signal_connect(*e, "changed", G_CALLBACK(ip_check), NULL);
	ip_check(NULL, NULL);
	gtk_window_present(GTK_WINDOW(d.window));
}

// ---- the cables ------------------------------------------------------------------------------

static void refresh(void) {
	clear_list(n.list);
	g_autoptr(GVariant) nm = all_of(NM_PATH, NM);
	g_autoptr(GVariant) devices = g_variant_lookup_value(nm, "Devices", G_VARIANT_TYPE("ao"));
	for (gsize i = 0; devices && i < g_variant_n_children(devices); i++) {
		const char *dev;
		g_variant_get_child(devices, i, "&o", &dev);
		g_autoptr(GVariant) p = all_of(dev, NM ".Device");
		guint type = 0, state = 0, speed = 0;
		const char *name = "", *mac = "";
		gboolean managed = FALSE;
		g_variant_lookup(p, "DeviceType", "u", &type);
		g_variant_lookup(p, "Managed", "b", &managed);
		if (type != TYPE_ETHERNET || !managed)
			continue;
		g_variant_lookup(p, "State", "u", &state);
		g_variant_lookup(p, "Interface", "&s", &name);
		g_variant_lookup(p, "HwAddress", "&s", &mac);
		g_autoptr(GVariant) wired = all_of(dev, NM ".Device.Wired");
		g_variant_lookup(wired, "Speed", "u", &speed);
		GString *sub = g_string_new(state == ACTIVATED ? "Connected" : state <= UNAVAILABLE ? "No cable" : state == DISCONNECTED ? "Not connected"
			: state > ACTIVATED ? "Disconnecting…" : "Connecting…");
		if (state == ACTIVATED && speed >= 1000)
			g_string_append_printf(sub, " at %g Gb/s", speed / 1000.0);
		else if (state == ACTIVATED && speed)
			g_string_append_printf(sub, " at %u Mb/s", speed);
		const char *cfg = state == ACTIVATED ? path_in(p, "Ip4Config") : NULL;
		g_autoptr(GVariant) c = cfg ? all_of(cfg, NM ".IP4Config") : NULL;
		g_autoptr(GVariant) list = c ? g_variant_lookup_value(c, "AddressData", G_VARIANT_TYPE("aa{sv}")) : NULL;
		for (gsize j = 0; list && j < g_variant_n_children(list); j++) {
			g_autoptr(GVariant) one = g_variant_get_child_value(list, j);
			const char *a;
			if (g_variant_lookup(one, "address", "&s", &a))
				g_string_append_printf(sub, "\n%s", a);
		}
		g_string_append_printf(sub, "\n%s  %s", name, mac);
		LiveRow r = live_row("network-wired-symbolic");
		live_row_text(&r, "Wired", sub->str);
		g_string_free(sub, TRUE);
		char *keep = g_strdup(dev);
		g_object_set_data_full(G_OBJECT(r.row), "dev", keep, g_free);
		if (state == ACTIVATED) {
			GtkWidget *edit = live_row_add(&r, gtk_button_new_with_label("Addresses…"));
			g_signal_connect(edit, "clicked", G_CALLBACK(on_ip), keep);
		}
		if (state >= DISCONNECTED) {
			GtkWidget *b = live_row_add(&r, gtk_button_new_with_label(state > DISCONNECTED ? "Disconnect" : "Connect"));
			g_object_set_data(G_OBJECT(b), "on", GINT_TO_POINTER(state > DISCONNECTED));
			g_signal_connect(b, "clicked", G_CALLBACK(on_toggle), keep);
		}
		gtk_list_box_append(GTK_LIST_BOX(n.list), r.row);
	}
	gboolean any = gtk_widget_get_first_child(n.list) != NULL;
	gtk_widget_set_visible(n.list, any);
	gtk_widget_set_visible(n.none, !any);
}

static void on_signal(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name, GVariant *v, gpointer _) {
	refresh_soon();
}

static void on_map(GtkWidget *w, gpointer _) {
	if (!n.bus)
		n.bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
	if (n.bus && !n.watch) {
		n.watch = g_dbus_connection_signal_subscribe(n.bus, NM, NM ".Device", "StateChanged", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_signal, NULL, NULL);
		g_dbus_connection_signal_subscribe(n.bus, NM, NM, "DeviceAdded", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_signal, NULL, NULL);
		g_dbus_connection_signal_subscribe(n.bus, NM, NM, "DeviceRemoved", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_signal, NULL, NULL);
	}
	refresh();
}

// ---- proxy -----------------------------------------------------------------------------------

static const char *const MODES[] = {"none", "manual", "auto"};

static void show_mode(void) {
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(n.mode));
	gtk_widget_set_visible(n.manual, i == 1);
	gtk_widget_set_visible(n.auto_list, i == 2);
}

static void on_mode(GObject *dd, GParamSpec *ps, gpointer _) {
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (i < G_N_ELEMENTS(MODES))
		g_settings_set_string(n.proxy, "mode", MODES[i]);
	show_mode();
}

static void on_ignore(GtkEditable *e, gpointer _) {
	g_auto(GStrv) w = g_strsplit_set(gtk_editable_get_text(e), ", ", -1);
	g_autoptr(GPtrArray) out = g_ptr_array_new();
	for (char **x = w; *x; x++)
		if (**x)
			g_ptr_array_add(out, *x);
	g_ptr_array_add(out, NULL);
	g_settings_set_strv(n.proxy, "ignore-hosts", (const char *const *)out->pdata);
}

static GtkWidget *bound_entry(GSettings *gs, const char *key, const char *hint) {
	GtkWidget *e = gtk_entry_new();
	gtk_widget_set_size_request(e, 220, -1);
	gtk_entry_set_placeholder_text(GTK_ENTRY(e), hint);
	g_settings_bind(gs, key, e, "text", G_SETTINGS_BIND_DEFAULT);
	return e;
}

static void proxy_into(GtkWidget *column) {
	if (!gsettings_has("org.gnome.system.proxy", "mode"))
		return;
	n.proxy = g_settings_new("org.gnome.system.proxy");
	add_heading(column, "Proxy");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	n.mode = gtk_drop_down_new_from_strings((const char *const[]){"None", "Set here", "From an address", NULL});
	g_autofree char *now = g_settings_get_string(n.proxy, "mode");
	for (guint i = 0; i < G_N_ELEMENTS(MODES); i++)
		if (!strcmp(now, MODES[i]))
			gtk_drop_down_set_selected(GTK_DROP_DOWN(n.mode), i);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Proxy", "For browsers and most apps; the terminal has its own settings", n.mode));
	n.auto_list = new_list();
	gtk_widget_set_margin_top(n.auto_list, 8);
	gtk_box_append(GTK_BOX(column), n.auto_list);
	gtk_list_box_append(GTK_LIST_BOX(n.auto_list), make_row("Address", "Proxy auto-config URL. Leave empty to detect automatically",
		bound_entry(n.proxy, "autoconfig-url", "https://…")));
	n.manual = new_list();
	gtk_widget_set_margin_top(n.manual, 8);
	gtk_box_append(GTK_BOX(column), n.manual);
	static const char *const kinds[][2] = {{"http", "HTTP"}, {"https", "HTTPS"}, {"socks", "SOCKS"}};
	for (size_t i = 0; i < G_N_ELEMENTS(kinds); i++) {
		GSettings *gs = g_settings_get_child(n.proxy, kinds[i][0]);
		GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		gtk_box_append(GTK_BOX(h), bound_entry(gs, "host", "Address"));
		GtkWidget *port = gtk_spin_button_new_with_range(0, 65535, 1);
		g_settings_bind(gs, "port", port, "value", G_SETTINGS_BIND_DEFAULT);
		gtk_box_append(GTK_BOX(h), port);
		gtk_list_box_append(GTK_LIST_BOX(n.manual), make_row(kinds[i][1], NULL, h));
	}
	GtkWidget *e = gtk_entry_new();
	gtk_widget_set_size_request(e, 220, -1);
	g_auto(GStrv) ignore = g_settings_get_strv(n.proxy, "ignore-hosts");
	g_autofree char *joined = g_strjoinv(", ", ignore);
	gtk_editable_set_text(GTK_EDITABLE(e), joined);
	g_signal_connect(e, "changed", G_CALLBACK(on_ignore), NULL);
	gtk_list_box_append(GTK_LIST_BOX(n.manual), make_row("Not for", "Addresses reached without it", e));
	g_signal_connect(n.mode, "notify::selected", G_CALLBACK(on_mode), NULL);
	show_mode();
}

GtkWidget *network_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	add_heading(column, "Cables");
	n.none = add_note(column, "No network port found.");
	n.list = new_list();
	gtk_box_append(GTK_BOX(column), n.list);
	GtkWidget *list = new_list();
	gtk_widget_set_margin_top(list, 8);
	gtk_box_append(GTK_BOX(column), list);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Wireless", NULL, link_button("Wi-Fi", "wifi")));
	proxy_into(column);
	g_signal_connect(scroll, "map", G_CALLBACK(on_map), NULL);
	return scroll;
}
