// lnome-settings: the Bluetooth page, over BlueZ's D-Bus interface. While the page is open, the
// computer looks for devices and can be found by them; closed, it listens to nothing.
//
// Pairing: BlueZ asks an "agent" for what the user has to see or type (a code to compare, a PIN).
// That's this program, from the first time the page is opened; it shows a small dialog.
#include "ui.h"

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#define BLUEZ "org.bluez"
#define ADAPTER "org.bluez.Adapter1"
#define DEVICE "org.bluez.Device1"
#define AGENT_PATH "/dev/lnome/Settings/BluetoothAgent"

typedef struct {
	char *path;
	gboolean mine; // paired: in the upper list
	gboolean seen; // by the refresh going on
	LiveRow r;
	GtkWidget *spinner, *button, *more, *trusted;
	const char *busy; // what's being done with it, or NULL
	char *problem;    // what went wrong last, or NULL
} Dev;

static struct {
	GtkWidget *power, *power_row, *note;
	GtkWidget *mine_heading, *mine_list;
	GtkWidget *near_heading, *near_list, *near_note;
	GDBusConnection *bus;
	GDBusObjectManager *om; // while the page is open
	GCancellable *starting;
	GHashTable *devs; // path -> Dev
	char *searching;  // the adapter that was told to search, or NULL
	guint refresh_id, power_retry;
	gboolean filling, agent;
	gint64 hold; // until then the switch is as the user left it: BlueZ is getting there
} b;

// The agent's dialog.
static struct {
	GtkWidget *window, *entry;
	GDBusMethodInvocation *inv; // what BlueZ waits for; NULL when only showing a code
	gboolean passkey;
} ask;

static void refresh_soon(void);
static void ask_end(gboolean ok);

// ---- D-Bus ----------------------------------------------------------------------------------

static GDBusProxy *proxy_of(const char *path, const char *iface) {
	GDBusInterface *i = b.om ? g_dbus_object_manager_get_interface(b.om, path, iface) : NULL;
	return i ? G_DBUS_PROXY(i) : NULL; // a reference
}

static gboolean get_bool(GDBusProxy *p, const char *name) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(p, name);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(v);
}

static char *get_string(GDBusProxy *p, const char *name) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(p, name);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) ? g_variant_dup_string(v, NULL) : NULL;
}

static void call(const char *path, const char *iface, const char *method, GVariant *args, int timeout, GAsyncReadyCallback cb,
	gpointer data) {
	g_dbus_connection_call(b.bus, BLUEZ, path, iface, method, args, NULL, G_DBUS_CALL_FLAGS_NONE, timeout, NULL, cb, data);
}

static void set(const char *path, const char *iface, const char *name, GVariant *value, GAsyncReadyCallback cb) {
	call(path, "org.freedesktop.DBus.Properties", "Set", g_variant_new("(ssv)", iface, name, value), 10000, cb, NULL);
}

// The first adapter's path.
static char *adapter(void) {
	if (!b.om)
		return NULL;
	char *found = NULL;
	GList *all = g_dbus_object_manager_get_objects(b.om);
	for (GList *l = all; l; l = l->next) {
		g_autoptr(GDBusInterface) i = g_dbus_object_get_interface(l->data, ADAPTER);
		const char *path = g_dbus_object_get_object_path(l->data);
		if (i && (!found || strcmp(path, found) < 0)) {
			g_free(found);
			found = g_strdup(path);
		}
	}
	g_list_free_full(all, g_object_unref);
	return found;
}

// ---- devices --------------------------------------------------------------------------------

static void dev_free(gpointer data) {
	Dev *d = data;
	gtk_list_box_remove(GTK_LIST_BOX(d->mine ? b.mine_list : b.near_list), d->r.row);
	g_free(d->path);
	g_free(d->problem);
	g_free(d);
}

static void dev_say(const char *path, const char *busy, const char *problem) {
	Dev *d = g_hash_table_lookup(b.devs, path);
	if (!d)
		return;
	d->busy = busy;
	g_free(d->problem);
	d->problem = g_strdup(problem);
	refresh_soon();
}

static const char *explain(GError *err) {
	g_autofree char *name = g_dbus_error_get_remote_error(err);
	if (!name)
		return g_error_matches(err, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) ? "It didn't answer" : "That didn't work";
	if (g_str_has_suffix(name, ".AuthenticationFailed"))
		return "The code was wrong, or it refused";
	if (g_str_has_suffix(name, ".AuthenticationCanceled") || g_str_has_suffix(name, ".AuthenticationRejected"))
		return "Cancelled";
	if (g_str_has_suffix(name, ".AuthenticationTimeout") || g_str_has_suffix(name, ".NoReply"))
		return "It didn't answer";
	if (g_str_has_suffix(name, ".ConnectionAttemptFailed"))
		return "Couldn't reach it. Is it on, and in pairing mode?";
	if (strstr(err->message, "profile-unavailable"))
		return "This computer can't use what it offers";
	if (strstr(err->message, "page-timeout") || strstr(err->message, "Host is down") || strstr(err->message, "create-socket"))
		return "Couldn't reach it. Is it on, and near?";
	if (g_str_has_suffix(name, ".InProgress"))
		return "Already busy with it; try again in a moment";
	return "That didn't work";
}

static void on_dev_done(GObject *src, GAsyncResult *res, gpointer data) {
	g_autofree char *path = data;
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	dev_say(path, NULL, v ? NULL : explain(err));
}

static void connect_dev(const char *path) {
	dev_say(path, "Connecting…", NULL);
	call(path, DEVICE, "Connect", NULL, 40000, on_dev_done, g_strdup(path));
}

static void on_paired(GObject *src, GAsyncResult *res, gpointer data) {
	g_autofree char *path = data;
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	if (ask.window && !ask.inv) // the code it was showing
		ask_end(FALSE);
	g_autofree char *name = err ? g_dbus_error_get_remote_error(err) : NULL;
	if (!v && g_strcmp0(name, "org.bluez.Error.AlreadyExists")) {
		dev_say(path, NULL, explain(err));
		return;
	}
	set(path, DEVICE, "Trusted", g_variant_new_boolean(TRUE), NULL); // it may connect by itself from now on
	connect_dev(path);
}

static void on_button(GtkButton *button, gpointer data) {
	Dev *d = data;
	g_autoptr(GDBusProxy) p = proxy_of(d->path, DEVICE);
	if (!p || d->busy)
		return;
	if (!d->mine) {
		dev_say(d->path, "Pairing…", NULL);
		call(d->path, DEVICE, "Pair", NULL, 120000, on_paired, g_strdup(d->path));
	} else if (get_bool(p, "Connected")) {
		dev_say(d->path, "Disconnecting…", NULL);
		call(d->path, DEVICE, "Disconnect", NULL, 20000, on_dev_done, g_strdup(d->path));
	} else {
		connect_dev(d->path);
	}
}

static void on_forget(GtkButton *button, gpointer data) {
	Dev *d = data;
	g_autofree char *on = g_path_get_dirname(d->path); // its adapter
	gtk_menu_button_popdown(GTK_MENU_BUTTON(d->more));
	d->busy = "Forgetting…";
	call(on, ADAPTER, "RemoveDevice", g_variant_new("(o)", d->path), 20000, on_dev_done, g_strdup(d->path));
	refresh_soon();
}

static void on_trusted(GtkCheckButton *c, gpointer data) {
	Dev *d = data;
	if (!b.filling)
		set(d->path, DEVICE, "Trusted", g_variant_new_boolean(gtk_check_button_get_active(c)), NULL);
}

static Dev *dev_new(const char *path, gboolean mine) {
	Dev *d = g_new0(Dev, 1);
	d->path = g_strdup(path);
	d->mine = mine;
	d->r = live_row("bluetooth-active-symbolic");
	g_object_set_data(G_OBJECT(d->r.row), "dev", d);
	d->spinner = live_row_add(&d->r, gtk_spinner_new());
	d->button = live_row_add(&d->r, gtk_button_new());
	g_signal_connect(d->button, "clicked", G_CALLBACK(on_button), d);
	if (mine) {
		d->more = live_row_add(&d->r, gtk_menu_button_new());
		gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(d->more), "view-more-symbolic");
		gtk_widget_add_css_class(d->more, "flat");
		gtk_widget_set_tooltip_text(d->more, "More");
		GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
		d->trusted = gtk_check_button_new_with_label("Connects by itself");
		g_signal_connect(d->trusted, "toggled", G_CALLBACK(on_trusted), d);
		gtk_box_append(GTK_BOX(v), d->trusted);
		GtkWidget *forget = gtk_button_new_with_label("Forget This Device");
		gtk_widget_add_css_class(forget, "destructive-action");
		g_signal_connect(forget, "clicked", G_CALLBACK(on_forget), d);
		gtk_box_append(GTK_BOX(v), forget);
		GtkWidget *pop = gtk_popover_new();
		gtk_popover_set_child(GTK_POPOVER(pop), v);
		gtk_menu_button_set_popover(GTK_MENU_BUTTON(d->more), pop);
	}
	gtk_list_box_append(GTK_LIST_BOX(mine ? b.mine_list : b.near_list), d->r.row);
	g_hash_table_insert(b.devs, d->path, d);
	return d;
}

static void dev_fill(Dev *d, GDBusProxy *p) {
	g_autofree char *alias = get_string(p, "Alias");
	g_autofree char *icon = get_string(p, "Icon");
	g_autofree char *icon_name = g_strdup_printf("%s-symbolic", icon && *icon ? icon : "bluetooth-active");
	gboolean connected = get_bool(p, "Connected");
	g_autofree char *state = NULL;
	if (d->busy) {
		state = g_strdup(d->busy);
	} else if (d->problem) {
		state = g_strdup(d->problem);
	} else if (connected) {
		g_autoptr(GDBusProxy) bat = proxy_of(d->path, "org.bluez.Battery1");
		g_autoptr(GVariant) pc = bat ? g_dbus_proxy_get_cached_property(bat, "Percentage") : NULL;
		state = pc ? g_strdup_printf("Connected · battery %d %%", g_variant_get_byte(pc)) : g_strdup("Connected");
	}
	if (connected && d->problem && !d->busy)
		g_clear_pointer(&d->problem, g_free);
	live_row_text(&d->r, alias ? alias : "Device", state);
	gtk_image_set_from_icon_name(GTK_IMAGE(d->r.icon), icon_name);
	gtk_button_set_label(GTK_BUTTON(d->button), !d->mine ? "Pair" : connected ? "Disconnect" : "Connect");
	gtk_widget_set_sensitive(d->button, !d->busy);
	gtk_widget_set_visible(d->spinner, d->busy != NULL);
	gtk_spinner_set_spinning(GTK_SPINNER(d->spinner), d->busy != NULL);
	g_object_set_data(G_OBJECT(d->r.row), "connected", GINT_TO_POINTER(connected));
	if (d->trusted)
		gtk_check_button_set_active(GTK_CHECK_BUTTON(d->trusted), get_bool(p, "Trusted"));
}

static int sort_mine(GtkListBoxRow *x, GtkListBoxRow *y, gpointer _) {
	int cx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(x), "connected"));
	int cy = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(y), "connected"));
	Dev *dx = g_object_get_data(G_OBJECT(x), "dev"), *dy = g_object_get_data(G_OBJECT(y), "dev");
	if (cx != cy)
		return cy - cx;
	return g_utf8_collate(gtk_label_get_text(GTK_LABEL(dx->r.title)), gtk_label_get_text(GTK_LABEL(dy->r.title)));
}

// ---- the whole page -------------------------------------------------------------------------

static void search(const char *on) {
	if (!g_strcmp0(on, b.searching))
		return;
	if (b.searching) {
		call(b.searching, ADAPTER, "StopDiscovery", NULL, -1, NULL, NULL);
		set(b.searching, ADAPTER, "Discoverable", g_variant_new_boolean(FALSE), NULL);
	}
	g_free(b.searching);
	b.searching = g_strdup(on);
	if (on) {
		call(on, ADAPTER, "StartDiscovery", NULL, -1, NULL, NULL);
		set(on, ADAPTER, "Discoverable", g_variant_new_boolean(TRUE), NULL); // for 3 minutes, unless told sooner
	}
}

static gboolean not_seen(gpointer path, gpointer data, gpointer _) {
	return !((Dev *)data)->seen;
}

static gboolean refresh(gpointer _) {
	b.refresh_id = 0;
	b.filling = TRUE;
	g_autofree char *on = adapter();
	g_autoptr(GDBusProxy) a = on ? proxy_of(on, ADAPTER) : NULL;
	gboolean powered = a && get_bool(a, "Powered");
	if (g_get_monotonic_time() >= b.hold)
		gtk_switch_set_active(GTK_SWITCH(b.power), powered);
	gtk_widget_set_sensitive(b.power_row, b.om != NULL);
	search(powered ? on : NULL);

	g_autofree char *name = a ? get_string(a, "Alias") : NULL;
	g_autofree char *text = !b.om ? g_strdup("Looking for Bluetooth…")
		: !a ? g_strdup("No Bluetooth adapter found, or it's switched off (airplane mode)")
		: powered && get_bool(a, "Discoverable") ? g_strdup_printf("Other devices can find this computer as “%s” while this page is open", name)
												 : g_strdup("");
	gtk_label_set_text(GTK_LABEL(b.note), text);
	gtk_widget_set_visible(b.note, *text != '\0');

	GHashTableIter it;
	gpointer value;
	g_hash_table_iter_init(&it, b.devs);
	while (g_hash_table_iter_next(&it, NULL, &value))
		((Dev *)value)->seen = FALSE;
	int mine = 0, near = 0;
	GList *all = powered ? g_dbus_object_manager_get_objects(b.om) : NULL;
	for (GList *l = all; l; l = l->next) {
		const char *path = g_dbus_object_get_object_path(l->data);
		g_autoptr(GDBusInterface) i = g_dbus_object_get_interface(l->data, DEVICE);
		if (!i || !g_str_has_prefix(path, on))
			continue;
		GDBusProxy *p = G_DBUS_PROXY(i);
		gboolean paired = get_bool(p, "Paired");
		g_autofree char *real_name = get_string(p, "Name");
		if (!paired && !real_name) // something that only says its address
			continue;
		Dev *d = g_hash_table_lookup(b.devs, path);
		if (d && d->mine != paired) { // it moves to the other list
			const char *busy = d->busy;
			g_hash_table_remove(b.devs, path);
			d = dev_new(path, paired);
			d->busy = busy;
		} else if (!d) {
			d = dev_new(path, paired);
		}
		d->seen = TRUE;
		dev_fill(d, p);
		*(paired ? &mine : &near) += 1;
	}
	g_list_free_full(all, g_object_unref);
	g_hash_table_foreach_remove(b.devs, not_seen, NULL);
	gtk_list_box_invalidate_sort(GTK_LIST_BOX(b.mine_list));

	gtk_widget_set_visible(b.mine_heading, mine > 0);
	gtk_widget_set_visible(b.mine_list, mine > 0);
	gtk_widget_set_visible(b.near_heading, powered);
	gtk_widget_set_visible(b.near_list, near > 0);
	gtk_widget_set_visible(b.near_note, powered);
	gtk_label_set_text(GTK_LABEL(b.near_note), near ? "Not there? Put it in pairing mode." : "Looking… Put the device in pairing mode to see it here.");
	b.filling = FALSE;
	return G_SOURCE_REMOVE;
}

static void refresh_soon(void) {
	if (!b.refresh_id)
		b.refresh_id = g_timeout_add(80, refresh, NULL);
}

// ---- on and off -----------------------------------------------------------------------------

// Lets Bluetooth out of airplane mode (a soft block; logind lets the session's user write this).
static void unblock(void) {
	const guint8 event[8] = {0, 0, 0, 0, 2 /* Bluetooth */, 3 /* change all */, 0 /* not blocked */, 0};
	int fd = open("/dev/rfkill", O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	if (write(fd, event, sizeof event) != sizeof event)
		g_warning("bluetooth: couldn't unblock it");
	close(fd);
}

static void on_power_set(GObject *src, GAsyncResult *res, gpointer _);

static gboolean power_again(gpointer _) {
	b.power_retry = 0;
	g_autofree char *on = adapter();
	if (on && gtk_switch_get_active(GTK_SWITCH(b.power)))
		set(on, ADAPTER, "Powered", g_variant_new_boolean(TRUE), on_power_set);
	else
		refresh_soon();
	return G_SOURCE_REMOVE;
}

static int power_tries;

static void on_power_set(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
	// Just unblocked, it can take a moment.
	if (!v && gtk_switch_get_active(GTK_SWITCH(b.power)) && power_tries++ < 3 && !b.power_retry)
		b.power_retry = g_timeout_add(800, power_again, NULL);
	else if (!v)
		b.hold = 0, refresh_soon();
}

static gboolean refresh_once(gpointer _) {
	if (b.om)
		refresh_soon();
	return G_SOURCE_REMOVE;
}

static void on_power(GObject *sw, GParamSpec *ps, gpointer _) {
	if (b.filling || !b.bus)
		return;
	gboolean want = gtk_switch_get_active(GTK_SWITCH(sw));
	power_tries = 0;
	b.hold = g_get_monotonic_time() + 4 * G_USEC_PER_SEC;
	g_timeout_add(4100, refresh_once, NULL);
	if (want)
		unblock();
	g_autofree char *on = adapter();
	if (on)
		set(on, ADAPTER, "Powered", g_variant_new_boolean(want), on_power_set);
	else if (want && !b.power_retry) // it may show up now
		b.power_retry = g_timeout_add(1500, power_again, NULL);
}

// ---- pairing dialogs ------------------------------------------------------------------------

static void ask_end(gboolean ok) {
	GDBusMethodInvocation *inv = g_steal_pointer(&ask.inv);
	GtkWidget *w = g_steal_pointer(&ask.window);
	if (inv && !ok) {
		g_dbus_method_invocation_return_dbus_error(inv, "org.bluez.Error.Rejected", "Declined");
	} else if (inv && ask.entry) {
		const char *text = gtk_editable_get_text(GTK_EDITABLE(ask.entry));
		if (ask.passkey)
			g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", (guint32)g_ascii_strtoull(text, NULL, 10)));
		else
			g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", text));
	} else if (inv) {
		g_dbus_method_invocation_return_value(inv, NULL);
	}
	ask.entry = NULL;
	if (w)
		gtk_window_destroy(GTK_WINDOW(w));
}

static void on_ask_ok(GtkWidget *w, gpointer _) {
	if (!ask.entry || *gtk_editable_get_text(GTK_EDITABLE(ask.entry)))
		ask_end(TRUE);
}

static gboolean on_ask_close(GtkWindow *w, gpointer _) {
	ask_end(FALSE);
	return TRUE;
}

static char *name_of(const char *path) {
	g_autoptr(GVariant) v = g_dbus_connection_call_sync(b.bus, BLUEZ, path, "org.freedesktop.DBus.Properties", "Get",
		g_variant_new("(ss)", DEVICE, "Alias"), G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
	g_autoptr(GVariant) alias = NULL;
	if (v)
		g_variant_get(v, "(v)", &alias);
	return alias && g_variant_is_of_type(alias, G_VARIANT_TYPE_STRING) ? g_variant_dup_string(alias, NULL) : g_strdup("A device");
}

// `ok`: the button that agrees; NULL when there's only something to show.
static void ask_show(const char *title, const char *text, const char *code, const char *ok, gboolean entry) {
	Dialog d = dialog_new(title, text);
	ask.window = d.window;
	if (code) {
		GtkWidget *l = gtk_label_new(code);
		gtk_widget_add_css_class(l, "lnome-code");
		gtk_box_append(GTK_BOX(d.column), l);
	}
	if (entry) {
		ask.entry = gtk_entry_new();
		gtk_entry_set_max_length(GTK_ENTRY(ask.entry), ask.passkey ? 6 : 16);
		g_signal_connect(ask.entry, "activate", G_CALLBACK(on_ask_ok), NULL);
		gtk_box_append(GTK_BOX(d.column), ask.entry);
	}
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	GtkWidget *yes = ok ? dialog_button(&d, ok, "suggested-action", G_CALLBACK(on_ask_ok), NULL) : NULL;
	g_signal_connect(d.window, "close-request", G_CALLBACK(on_ask_close), NULL);
	gtk_window_set_focus(GTK_WINDOW(d.window), entry ? ask.entry : yes);
	gtk_window_present(GTK_WINDOW(d.window));
}

static void on_agent(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *method,
	GVariant *args, GDBusMethodInvocation *inv, gpointer _) {
	if (!strcmp(method, "Cancel") || !strcmp(method, "Release")) {
		ask_end(FALSE);
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}
	const char *dev;
	g_variant_get_child(args, 0, "&o", &dev);

	// A code being shown is updated as its digits are typed.
	gboolean showing = !strcmp(method, "DisplayPasskey") || !strcmp(method, "DisplayPinCode");
	static char *shown;
	g_autofree char *code = NULL;
	guint32 number = 0;
	if (!strcmp(method, "DisplayPasskey") || !strcmp(method, "RequestConfirmation")) {
		g_variant_get_child(args, 1, "u", &number);
		code = g_strdup_printf("%06u", number);
	} else if (!strcmp(method, "DisplayPinCode")) {
		g_variant_get_child(args, 1, "s", &code);
	}
	if (showing && ask.window && !ask.inv && !g_strcmp0(shown, code)) {
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}

	if (ask.window)
		ask_end(FALSE);
	g_free(shown);
	shown = g_strdup(code);
	g_autofree char *name = name_of(dev);
	g_autofree char *text = NULL;
	ask.passkey = !strcmp(method, "RequestPasskey");
	if (showing) {
		g_dbus_method_invocation_return_value(inv, NULL);
		text = g_strdup_printf("Type this code on “%s”, then press Enter on it.", name);
		ask_show("Pairing", text, code, NULL, FALSE);
		return;
	}
	ask.inv = inv;
	if (!strcmp(method, "RequestConfirmation")) {
		text = g_strdup_printf("Does “%s” show this code too?", name);
		ask_show("Pairing", text, code, "Yes, Pair", FALSE);
	} else if (!strcmp(method, "RequestPinCode") || ask.passkey) {
		text = g_strdup_printf("Type the code of “%s”. It's on its screen or in its manual; often 0000 or 1234.", name);
		ask_show("Pairing", text, NULL, "Pair", TRUE);
	} else if (!strcmp(method, "RequestAuthorization")) {
		text = g_strdup_printf("“%s” wants to pair with this computer.", name);
		ask_show("Pairing", text, NULL, "Pair", FALSE);
	} else { // AuthorizeService
		text = g_strdup_printf("“%s” wants to connect to this computer.", name);
		ask_show("Bluetooth", text, NULL, "Allow", FALSE);
	}
}

static const char AGENT_XML[] =
	"<node><interface name='org.bluez.Agent1'>"
	"<method name='Release'/><method name='Cancel'/>"
	"<method name='RequestPinCode'><arg type='o' direction='in'/><arg type='s' direction='out'/></method>"
	"<method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
	"<method name='RequestPasskey'><arg type='o' direction='in'/><arg type='u' direction='out'/></method>"
	"<method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/><arg type='q' direction='in'/></method>"
	"<method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>"
	"<method name='RequestAuthorization'><arg type='o' direction='in'/></method>"
	"<method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
	"</interface></node>";

static void on_agent_registered(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
	if (v)
		call("/org/bluez", "org.bluez.AgentManager1", "RequestDefaultAgent", g_variant_new("(o)", AGENT_PATH), -1, NULL, NULL);
}

static void start_agent(void) {
	static const GDBusInterfaceVTable vt = {.method_call = on_agent};
	if (!b.agent) {
		g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(AGENT_XML, NULL);
		b.agent = g_dbus_connection_register_object(b.bus, AGENT_PATH, info->interfaces[0], &vt, NULL, NULL, NULL) > 0;
	}
	// Each time: BlueZ may have been restarted.
	call("/org/bluez", "org.bluez.AgentManager1", "RegisterAgent", g_variant_new("(os)", AGENT_PATH, "KeyboardDisplay"), -1,
		on_agent_registered, NULL);
}

// ---- opening and closing the page -----------------------------------------------------------

static void on_objects(GDBusObjectManager *om, GDBusObject *o, gpointer _) {
	refresh_soon();
}

static void on_interfaces(GDBusObjectManager *om, GDBusObject *o, GDBusInterface *i, gpointer _) {
	refresh_soon();
}

static void on_properties(GDBusObjectManagerClient *om, GDBusObjectProxy *o, GDBusProxy *p, GVariant *changed,
	const char *const *gone, gpointer _) {
	refresh_soon();
}

static void on_om(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GError) err = NULL;
	GDBusObjectManager *om = g_dbus_object_manager_client_new_for_bus_finish(res, &err);
	if (!om) {
		if (!g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_warning("bluetooth: %s", err->message);
		return;
	}
	b.om = om;
	g_clear_object(&b.starting);
	if (!b.bus) // the process's one
		b.bus = g_object_ref(g_dbus_object_manager_client_get_connection(G_DBUS_OBJECT_MANAGER_CLIENT(om)));
	g_signal_connect(om, "object-added", G_CALLBACK(on_objects), NULL);
	g_signal_connect(om, "object-removed", G_CALLBACK(on_objects), NULL);
	g_signal_connect(om, "interface-added", G_CALLBACK(on_interfaces), NULL);
	g_signal_connect(om, "interface-removed", G_CALLBACK(on_interfaces), NULL);
	g_signal_connect(om, "interface-proxy-properties-changed", G_CALLBACK(on_properties), NULL);
	start_agent();
	refresh(NULL);
}

static void on_open(GtkWidget *page, gpointer _) {
	if (b.om || b.starting)
		return;
	b.starting = g_cancellable_new();
	g_dbus_object_manager_client_new_for_bus(G_BUS_TYPE_SYSTEM, G_DBUS_OBJECT_MANAGER_CLIENT_FLAGS_NONE, BLUEZ, "/", NULL, NULL,
		NULL, b.starting, on_om, NULL);
	refresh_soon();
}

static void on_close(GtkWidget *page, gpointer _) {
	if (b.starting)
		g_cancellable_cancel(b.starting);
	g_clear_object(&b.starting);
	g_clear_handle_id(&b.refresh_id, g_source_remove);
	g_clear_handle_id(&b.power_retry, g_source_remove);
	search(NULL);
	if (b.om) {
		g_signal_handlers_disconnect_by_func(b.om, on_objects, NULL);
		g_signal_handlers_disconnect_by_func(b.om, on_interfaces, NULL);
		g_signal_handlers_disconnect_by_func(b.om, on_properties, NULL);
	}
	g_clear_object(&b.om);
	g_hash_table_remove_all(b.devs);
}

GtkWidget *bluetooth_page(void) {
	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);
	b.devs = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, dev_free);

	add_heading(column, "Bluetooth");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	b.power = gtk_switch_new();
	g_signal_connect(b.power, "notify::active", G_CALLBACK(on_power), NULL);
	b.power_row = make_row("Bluetooth", "Headphones, mice, keyboards, phones", b.power);
	gtk_list_box_append(GTK_LIST_BOX(list), b.power_row);
	b.note = gtk_label_new(NULL);
	b.near_note = gtk_label_new(NULL);
	for (int i = 0; i < 2; i++) {
		GtkWidget *l = i ? b.near_note : b.note;
		gtk_label_set_xalign(GTK_LABEL(l), 0);
		gtk_label_set_wrap(GTK_LABEL(l), TRUE);
		gtk_widget_add_css_class(l, "subtitle");
		gtk_widget_set_margin_top(l, 8);
		gtk_widget_set_margin_start(l, 4);
	}
	gtk_box_append(GTK_BOX(column), b.note);

	b.mine_heading = add_heading(column, "My devices");
	b.mine_list = new_list();
	gtk_list_box_set_sort_func(GTK_LIST_BOX(b.mine_list), sort_mine, NULL, NULL);
	gtk_box_append(GTK_BOX(column), b.mine_list);
	b.near_heading = add_heading(column, "Nearby devices");
	b.near_list = new_list();
	gtk_box_append(GTK_BOX(column), b.near_list);
	gtk_box_append(GTK_BOX(column), b.near_note);

	refresh(NULL);
	g_signal_connect(scroll, "map", G_CALLBACK(on_open), NULL);
	g_signal_connect(scroll, "unmap", G_CALLBACK(on_close), NULL);
	return scroll;
}
