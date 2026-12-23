// lnome-settings: the Wi-Fi page, over NetworkManager's D-Bus interface. While the page is open it
// follows the networks and asks for a scan when it opens (and now and then while not connected); closed, it listens to nothing.
//
// Passwords go to NetworkManager, which keeps them (readable by root only). No "secret agent" runs
// in an lnome session, so when one is missing or wrong NetworkManager gives up, and this asks.
#include "ui.h"

#include <string.h>

#define NM "org.freedesktop.NetworkManager"
#define NM_PATH "/org/freedesktop/NetworkManager"
#define NM_DEVICE NM ".Device"
#define NM_WIFI NM ".Device.Wireless"
#define NM_AP NM ".AccessPoint"
#define NM_ACTIVE NM ".Connection.Active"
#define NM_SAVED NM ".Settings.Connection"
#define PROPS "org.freedesktop.DBus.Properties"
#define SCAN_SECONDS 15

typedef enum { SEC_OPEN, SEC_OWE, SEC_WEP, SEC_PSK, SEC_SAE, SEC_EAP } Security;

static const char *const SECURITY_NAMES[] = {"Open", "Enhanced open", "WEP", "WPA", "WPA3", "Enterprise"};

// A network NetworkManager knows (a "connection").
typedef struct {
	char *path, *name;
	GBytes *ssid;
	Security sec;
	GVariant *settings; // a{sa{sv}}, without passwords
	LiveRow r;          // in "Saved networks"
} Saved;

// A network in the air: all its access points.
typedef struct {
	char *key, *name, *ap; // ap: the strongest one's path
	GBytes *ssid;
	Security sec;
	int strength;
	guint32 freq;
	gboolean active, seen;
	int rank; // for sorting; only set when networks come and go, so that rows don't jump around
	LiveRow r;
	GtkWidget *lock, *spinner, *button, *more;
} Net;

// Which network to connect to.
typedef struct {
	GBytes *ssid;
	char *name, *ap, *saved; // saved: the connection's path, or NULL
	Security sec;
	gboolean hidden;
	char *identity;
} Target;

static struct {
	GtkWidget *power, *power_row, *list_top, *portal_row, *note;
	GtkWidget *net_heading, *net_list, *net_foot;
	GtkWidget *saved_button, *saved_label, *saved_list, *saved_heading;
	GDBusConnection *bus;
	GDBusObjectManager *om; // while the page is open
	GCancellable *starting;
	GHashTable *nets;  // key -> Net
	GHashTable *saved; // path -> Saved
	char *dev;         // the Wi-Fi adapter's path, or NULL
	char *active;      // the connection in use's path, or NULL
	guint dev_state;
	guint refresh_id, scan_id;
	gboolean filling, resort;
	gint64 hold; // until then the switch is as the user left it: NetworkManager is getting there
	char *problem; // what went wrong last
} w;

// The connection attempt going on.
static struct {
	guint id; // 0: none
	Target *to;
	char *active, *fresh; // fresh: the connection it made
	guint reason;         // why the adapter said it failed
	guint sub_active, sub_dev, timeout;
	char *early; // an attempt that ended before we knew it was ours
	guint early_state;
} job;

static void refresh_soon(void);
static void ask_password(Target *t, const char *error);

// ---- D-Bus ----------------------------------------------------------------------------------

static GDBusProxy *proxy_of(const char *path, const char *iface) {
	GDBusInterface *i = w.om && path ? g_dbus_object_manager_get_interface(w.om, path, iface) : NULL;
	return i ? G_DBUS_PROXY(i) : NULL; // a reference
}

static GVariant *get(GDBusProxy *p, const char *name, const char *type) {
	GVariant *v = p ? g_dbus_proxy_get_cached_property(p, name) : NULL;
	if (v && !g_variant_is_of_type(v, G_VARIANT_TYPE(type)))
		g_clear_pointer(&v, g_variant_unref);
	return v;
}

static gboolean get_bool(GDBusProxy *p, const char *name) {
	g_autoptr(GVariant) v = get(p, name, "b");
	return v && g_variant_get_boolean(v);
}

static guint32 get_uint(GDBusProxy *p, const char *name) {
	g_autoptr(GVariant) v = get(p, name, "u");
	return v ? g_variant_get_uint32(v) : 0;
}

static char *get_text(GDBusProxy *p, const char *name, const char *type) { // "s" or "o"; "/" is none
	g_autoptr(GVariant) v = get(p, name, type);
	const char *s = v ? g_variant_get_string(v, NULL) : NULL;
	return s && *s && strcmp(s, "/") ? g_strdup(s) : NULL;
}

static void call(const char *path, const char *iface, const char *method, GVariant *args, GAsyncReadyCallback cb, gpointer data) {
	g_dbus_connection_call(w.bus, NM, path, iface, method, args, NULL, G_DBUS_CALL_FLAGS_NONE, 30000, NULL, cb, data);
}

static GBytes *bytes_of(GVariant *ay) {
	gsize n;
	const void *d = g_variant_get_fixed_array(ay, &n, 1);
	return g_bytes_new(d, n);
}

static char *ssid_text(GBytes *ssid) {
	gsize n;
	const char *d = g_bytes_get_data(ssid, &n);
	return n ? g_utf8_make_valid(d, n) : g_strdup("");
}

// ---- settings dictionaries ------------------------------------------------------------------

static GVariant *setting(GVariant *all, const char *group, const char *key, const char *type) {
	g_autoptr(GVariant) g = g_variant_lookup_value(all, group, G_VARIANT_TYPE_VARDICT);
	return g ? g_variant_lookup_value(g, key, type ? G_VARIANT_TYPE(type) : NULL) : NULL;
}

// `all` with one value changed or added.
static GVariant *with_setting(GVariant *all, const char *group, const char *key, GVariant *value) {
	g_autoptr(GVariant) keep = g_variant_ref_sink(value);
	GVariantBuilder out;
	g_variant_builder_init(&out, G_VARIANT_TYPE("a{sa{sv}}"));
	gboolean found = FALSE;
	for (gsize i = 0; i < g_variant_n_children(all); i++) {
		const char *name, *k;
		g_autoptr(GVariant) g = NULL;
		g_variant_get_child(all, i, "{&s@a{sv}}", &name, &g);
		gboolean this = !strcmp(name, group);
		g_variant_builder_open(&out, G_VARIANT_TYPE("{sa{sv}}"));
		g_variant_builder_add(&out, "s", name);
		g_variant_builder_open(&out, G_VARIANT_TYPE("a{sv}"));
		for (gsize j = 0; j < g_variant_n_children(g); j++) {
			g_autoptr(GVariant) v = NULL;
			g_variant_get_child(g, j, "{&sv}", &k, &v);
			if (!this || strcmp(k, key))
				g_variant_builder_add(&out, "{sv}", k, v);
		}
		if (this) {
			found = TRUE;
			g_variant_builder_add(&out, "{sv}", key, keep);
		}
		g_variant_builder_close(&out);
		g_variant_builder_close(&out);
	}
	if (!found) {
		g_variant_builder_open(&out, G_VARIANT_TYPE("{sa{sv}}"));
		g_variant_builder_add(&out, "s", group);
		g_variant_builder_open(&out, G_VARIANT_TYPE("a{sv}"));
		g_variant_builder_add(&out, "{sv}", key, keep);
		g_variant_builder_close(&out);
		g_variant_builder_close(&out);
	}
	return g_variant_ref_sink(g_variant_builder_end(&out));
}

// In place.
static void put(GVariant **all, const char *group, const char *key, GVariant *value) {
	GVariant *next = with_setting(*all, group, key, value);
	g_variant_unref(*all);
	*all = next;
}

static Security saved_security(GVariant *s) {
	g_autoptr(GVariant) v = setting(s, "802-11-wireless-security", "key-mgmt", "s");
	const char *k = v ? g_variant_get_string(v, NULL) : "";
	if (!*k)
		return SEC_OPEN;
	if (!strcmp(k, "owe"))
		return SEC_OWE;
	if (!strcmp(k, "sae"))
		return SEC_SAE;
	if (!strcmp(k, "wpa-psk"))
		return SEC_PSK;
	return !strcmp(k, "none") ? SEC_WEP : SEC_EAP;
}

static Security ap_security(GDBusProxy *ap) {
	guint32 flags = get_uint(ap, "Flags"), rsn = get_uint(ap, "RsnFlags"), any = rsn | get_uint(ap, "WpaFlags");
	if (any & (0x200 | 0x2000)) // 802.1X, Suite B
		return SEC_EAP;
	if (any & 0x100) // a WPA2 + WPA3 one is joined as WPA; NetworkManager uses the better of the two
		return SEC_PSK;
	if (rsn & 0x400)
		return SEC_SAE;
	if (rsn & (0x800 | 0x1000))
		return SEC_OWE;
	return flags & 1 ? SEC_WEP : SEC_OPEN;
}

// One of the same name but with another kind of security isn't the same network: an open copy of a
// saved protected one could be anybody's.
static gboolean same_kind(Security a, Security b) {
	gboolean pa = a == SEC_PSK || a == SEC_SAE, pb = b == SEC_PSK || b == SEC_SAE;
	return a == b || (pa && pb);
}

static Saved *saved_for(GBytes *ssid, Security sec) {
	Saved *best = NULL;
	GHashTableIter it;
	gpointer v;
	g_hash_table_iter_init(&it, w.saved);
	while (g_hash_table_iter_next(&it, NULL, &v)) {
		Saved *s = v;
		if (g_bytes_equal(s->ssid, ssid) && same_kind(s->sec, sec) && (!best || !g_strcmp0(s->path, w.active)))
			best = s;
	}
	return best;
}

// ---- connecting -----------------------------------------------------------------------------

static void target_free(Target *t) {
	if (!t)
		return;
	g_bytes_unref(t->ssid);
	g_free(t->name);
	g_free(t->ap);
	g_free(t->saved);
	g_free(t->identity);
	g_free(t);
}

static Target *target_copy(const Target *t) {
	Target *n = g_new0(Target, 1);
	n->ssid = g_bytes_ref(t->ssid);
	n->name = g_strdup(t->name);
	n->ap = g_strdup(t->ap);
	n->saved = g_strdup(t->saved);
	n->identity = g_strdup(t->identity);
	n->sec = t->sec;
	n->hidden = t->hidden;
	return n;
}

static void problem(const char *text) {
	g_free(w.problem);
	w.problem = g_strdup(text);
	refresh_soon();
}

static void job_end(void) {
	if (job.sub_active)
		g_dbus_connection_signal_unsubscribe(w.bus, job.sub_active);
	if (job.sub_dev)
		g_dbus_connection_signal_unsubscribe(w.bus, job.sub_dev);
	g_clear_handle_id(&job.timeout, g_source_remove);
	target_free(job.to);
	g_free(job.active);
	g_free(job.fresh);
	g_free(job.early);
	memset(&job, 0, sizeof job);
	refresh_soon();
}

static void job_failed(const char *text) {
	guint why = job.reason;
	// Asked for the password and had none, or the network hung up on us.
	// (Only with the page open: what's saved isn't known otherwise.)
	gboolean password = w.om && !text && job.to->sec >= SEC_WEP && (why == 7 || (why >= 8 && why <= 11));
	g_autofree char *said = text ? g_strdup_printf("Couldn't connect to “%s”: %s", job.to->name, text)
		: why == 53 ? g_strdup_printf("“%s” isn't in range.", job.to->name)
		: why == 5 || (why >= 15 && why <= 17) ? g_strdup_printf("“%s” doesn't hand out an address. Try again in a moment.", job.to->name)
											   : g_strdup_printf("Couldn't connect to “%s”.", job.to->name);
	if (job.fresh) // not kept: it doesn't work
		call(job.fresh, NM_SAVED, "Delete", NULL, NULL, NULL);
	Target *t = password ? target_copy(job.to) : NULL;
	job_end();
	if (t)
		ask_password(t, "That password didn't work. Try again?");
	else
		problem(said);
}

static void job_state(const char *path, guint state) {
	if (!job.id)
		return;
	if (!job.active) { // no answer yet to what we asked for
		g_free(job.early);
		job.early = g_strdup(path);
		job.early_state = state;
		return;
	}
	if (strcmp(path, job.active))
		return;
	if (state == 2)
		job_end();
	else if (state == 4)
		job_failed(NULL);
}

static void on_active_signal(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name,
	GVariant *args, gpointer _) {
	guint state;
	if (!g_variant_is_of_type(args, G_VARIANT_TYPE("(uu)")))
		return;
	g_variant_get(args, "(uu)", &state, NULL);
	job_state(path, state);
}

static void on_dev_signal(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name,
	GVariant *args, gpointer _) {
	guint now, reason;
	if (!g_variant_is_of_type(args, G_VARIANT_TYPE("(uuu)")))
		return;
	g_variant_get(args, "(uuu)", &now, NULL, &reason);
	if (now == 120)
		job.reason = reason;
}

static gboolean on_job_timeout(gpointer _) {
	job.timeout = 0;
	job_failed("it took too long.");
	return G_SOURCE_REMOVE;
}

// Takes `t`.
static guint job_start(Target *t) {
	static guint last;
	job_end();
	g_clear_pointer(&w.problem, g_free);
	job.id = ++last;
	job.to = t;
	job.sub_active = g_dbus_connection_signal_subscribe(w.bus, NM, NM_ACTIVE, "StateChanged", NULL, NULL,
		G_DBUS_SIGNAL_FLAGS_NONE, on_active_signal, NULL, NULL);
	job.sub_dev = g_dbus_connection_signal_subscribe(w.bus, NM, NM_DEVICE, "StateChanged", w.dev, NULL,
		G_DBUS_SIGNAL_FLAGS_NONE, on_dev_signal, NULL, NULL);
	job.timeout = g_timeout_add_seconds(75, on_job_timeout, NULL);
	refresh_soon();
	return job.id;
}

static void on_activating(GObject *src, GAsyncResult *res, gpointer id) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	if (GPOINTER_TO_UINT(id) != job.id)
		return; // another one was picked meanwhile
	if (!v) {
		g_dbus_error_strip_remote_error(err);
		job_failed(err->message);
		return;
	}
	if (g_variant_is_of_type(v, G_VARIANT_TYPE("(oo)")))
		g_variant_get(v, "(oo)", &job.fresh, &job.active);
	else
		g_variant_get(v, "(o)", &job.active);
	if (!g_strcmp0(job.early, job.active))
		job_state(job.active, job.early_state);
}

static void activate(guint id) {
	call(NM_PATH, NM, "ActivateConnection", g_variant_new("(ooo)", job.to->saved, w.dev, "/"), on_activating, GUINT_TO_POINTER(id));
}

static void on_updated(GObject *src, GAsyncResult *res, gpointer id) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	if (GPOINTER_TO_UINT(id) != job.id)
		return;
	if (v) {
		activate(job.id);
	} else {
		g_dbus_error_strip_remote_error(err);
		job_failed(err->message);
	}
}

// Takes `t`. `extra`: security settings, NULL for none (open, or saved and good).
static void connect_to(Target *t, GVariant *extra) {
	if (!w.dev) {
		target_free(t);
		return;
	}
	Saved *known = t->saved ? g_hash_table_lookup(w.saved, t->saved) : NULL;
	if (t->saved && extra && !known) { // forgotten, or the page was left, while the password was typed
		problem("That network changed meanwhile. Try again.");
		target_free(t);
		return;
	}
	guint id = job_start(t);
	if (t->saved && !extra) {
		activate(id);
		return;
	}
	g_autoptr(GVariant) all = known ? g_variant_ref(known->settings)
									: g_variant_ref_sink(g_variant_new_array(G_VARIANT_TYPE("{sa{sv}}"), NULL, 0));
	for (gsize i = 0; extra && i < g_variant_n_children(extra); i++) {
		const char *group;
		g_autoptr(GVariant) g = NULL;
		g_variant_get_child(extra, i, "{&s@a{sv}}", &group, &g);
		for (gsize j = 0; j < g_variant_n_children(g); j++) {
			const char *key;
			g_autoptr(GVariant) v = NULL;
			g_variant_get_child(g, j, "{&sv}", &key, &v);
			put(&all, group, key, v);
		}
	}
	if (known) {
		call(t->saved, NM_SAVED, "Update", g_variant_new("(@a{sa{sv}})", all), on_updated, GUINT_TO_POINTER(id));
		return;
	}
	gsize n;
	const void *d = g_bytes_get_data(t->ssid, &n);
	put(&all, "connection", "id", g_variant_new_string(t->name));
	put(&all, "connection", "type", g_variant_new_string("802-11-wireless"));
	put(&all, "802-11-wireless", "ssid", g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, d, n, 1));
	if (t->hidden)
		put(&all, "802-11-wireless", "hidden", g_variant_new_boolean(TRUE));
	call(NM_PATH, NM, "AddAndActivateConnection", g_variant_new("(@a{sa{sv}}oo)", all, w.dev, t->ap ? t->ap : "/"), on_activating,
		GUINT_TO_POINTER(id));
}

// ---- the password dialog ------------------------------------------------------------------------

typedef struct {
	Target *t;
	GtkWidget *window, *ok;
	GtkWidget *name, *sec;                                    // hidden networks
	GtkWidget *password, *password_row;                       // all but open ones
	GtkWidget *eap, *inner, *identity, *anonymous, *cert, *domain;
	GtkWidget *eap_rows[6];
} Ask;

static const char *const EAP_IDS[] = {"peap", "ttls", "pwd"};
static const char *const EAP_NAMES[] = {"PEAP", "TTLS", "PWD", NULL};
static const char *const INNER_IDS[] = {"mschapv2", "gtc", "pap"};
static const char *const INNER_NAMES[] = {"MSCHAPv2", "GTC", "PAP", NULL};
static const Security ASK_SECURITY[] = {SEC_OPEN, SEC_PSK, SEC_SAE, SEC_EAP};

static const char *text_of(GtkWidget *e) {
	return gtk_editable_get_text(GTK_EDITABLE(e));
}

static void ask_check(Ask *a) {
	if (!a->ok) // still being put together, or closing
		return;
	Security sec = a->sec ? ASK_SECURITY[gtk_drop_down_get_selected(GTK_DROP_DOWN(a->sec))] : a->t->sec;
	a->t->sec = sec;
	gtk_widget_set_visible(a->password_row, sec >= SEC_WEP);
	gboolean pwd = gtk_drop_down_get_selected(GTK_DROP_DOWN(a->eap)) == 2; // has none of the rest
	for (int i = 0; i < 6; i++)
		gtk_widget_set_visible(a->eap_rows[i], sec == SEC_EAP && (i < 2 || !pwd));
	gtk_widget_set_visible(a->eap_rows[5], sec == SEC_EAP && !pwd && gtk_drop_down_get_selected(GTK_DROP_DOWN(a->cert)) == 0);

	size_t n = strlen(text_of(a->password));
	gboolean ok = sec < SEC_WEP || (sec == SEC_PSK ? n >= 8 && n <= 64 : n > 0);
	if (sec == SEC_EAP)
		ok = ok && *text_of(a->identity);
	if (a->name)
		ok = ok && *text_of(a->name) && strlen(text_of(a->name)) <= 32;
	gtk_widget_set_sensitive(a->ok, ok);
}

static void on_ask_edit(GtkWidget *e, gpointer a) {
	ask_check(a);
}

static void on_ask_pick(GObject *dd, GParamSpec *ps, gpointer a) {
	ask_check(a);
}

static GVariant *ask_settings(Ask *a) {
	const char *pw = text_of(a->password);
	GVariant *s = g_variant_ref_sink(g_variant_new_array(G_VARIANT_TYPE("{sa{sv}}"), NULL, 0));
	const char *const group = "802-11-wireless-security";
	switch (a->t->sec) {
	case SEC_OPEN:
		break;
	case SEC_OWE:
		put(&s, group, "key-mgmt", g_variant_new_string("owe"));
		break;
	case SEC_WEP:
		put(&s, group, "key-mgmt", g_variant_new_string("none"));
		put(&s, group, "wep-key0", g_variant_new_string(pw));
		put(&s, group, "wep-key-flags", g_variant_new_uint32(0));
		break;
	case SEC_PSK:
	case SEC_SAE:
		// An update keeps the kind it's saved with.
		if (!a->t->saved)
			put(&s, group, "key-mgmt", g_variant_new_string(a->t->sec == SEC_SAE ? "sae" : "wpa-psk"));
		put(&s, group, "psk", g_variant_new_string(pw));
		put(&s, group, "psk-flags", g_variant_new_uint32(0)); // kept by NetworkManager
		break;
	case SEC_EAP: {
		guint eap = gtk_drop_down_get_selected(GTK_DROP_DOWN(a->eap));
		const char *const list[] = {EAP_IDS[eap], NULL};
		put(&s, group, "key-mgmt", g_variant_new_string("wpa-eap"));
		put(&s, "802-1x", "eap", g_variant_new_strv(list, -1));
		put(&s, "802-1x", "identity", g_variant_new_string(text_of(a->identity)));
		put(&s, "802-1x", "password", g_variant_new_string(pw));
		put(&s, "802-1x", "password-flags", g_variant_new_uint32(0));
		if (eap != 2) {
			put(&s, "802-1x", "phase2-auth", g_variant_new_string(INNER_IDS[gtk_drop_down_get_selected(GTK_DROP_DOWN(a->inner))]));
			if (*text_of(a->anonymous))
				put(&s, "802-1x", "anonymous-identity", g_variant_new_string(text_of(a->anonymous)));
			gboolean checked = gtk_drop_down_get_selected(GTK_DROP_DOWN(a->cert)) == 0;
			put(&s, "802-1x", "system-ca-certs", g_variant_new_boolean(checked));
			if (checked && *text_of(a->domain))
				put(&s, "802-1x", "domain-suffix-match", g_variant_new_string(text_of(a->domain)));
		}
		break;
	}
	}
	return s;
}

static void on_ask_ok(GtkWidget *_, gpointer data) {
	Ask *a = data;
	if (!a->ok || !gtk_widget_get_sensitive(a->ok))
		return;
	if (a->name) {
		const char *name = text_of(a->name);
		g_free(a->t->name);
		a->t->name = g_strdup(name);
		g_bytes_unref(a->t->ssid);
		a->t->ssid = g_bytes_new(name, strlen(name));
	}
	if (a->t->sec == SEC_EAP) {
		g_free(a->t->identity);
		a->t->identity = g_strdup(text_of(a->identity));
	}
	g_autoptr(GVariant) s = ask_settings(a);
	connect_to(g_steal_pointer(&a->t), s);
	a->ok = NULL;
	gtk_window_destroy(GTK_WINDOW(a->window));
}

static void on_ask_destroy(GtkWidget *window, gpointer data) {
	((Ask *)data)->ok = NULL;
}

static void ask_free(gpointer data) {
	Ask *a = data;
	target_free(a->t);
	g_free(a);
}

static GtkWidget *ask_entry(Ask *a, const char *hint) {
	GtkWidget *e = gtk_entry_new();
	if (hint)
		gtk_entry_set_placeholder_text(GTK_ENTRY(e), hint);
	g_signal_connect(e, "changed", G_CALLBACK(on_ask_edit), a);
	g_signal_connect(e, "activate", G_CALLBACK(on_ask_ok), a);
	return e;
}

static GtkWidget *ask_drop(Ask *a, const char *const *names) {
	GtkWidget *dd = gtk_drop_down_new_from_strings(names);
	g_signal_connect(dd, "notify::selected", G_CALLBACK(on_ask_pick), a);
	return dd;
}

// Takes `t`.
static void ask_password(Target *t, const char *error) {
	Ask *a = g_new0(Ask, 1);
	a->t = t;
	g_autofree char *text = t->hidden && !*t->name ? g_strdup("A network that doesn't show its name.")
		: t->sec == SEC_EAP						  ? g_strdup_printf("“%s” asks for your account there.", t->name)
												  : g_strdup_printf("“%s” asks for its password.", t->name);
	Dialog d = dialog_new(t->hidden ? "Hidden Network" : "Connect to Wi-Fi", error ? error : text);
	a->window = d.window;
	g_object_set_data_full(G_OBJECT(d.window), "ask", a, ask_free);
	g_signal_connect(d.window, "destroy", G_CALLBACK(on_ask_destroy), a);
	if (t->hidden) {
		static const char *const kinds[] = {"None", "WPA / WPA2 password", "WPA3 password", "Enterprise (work, school)", NULL};
		a->name = ask_entry(a, NULL);
		dialog_field(&d, "Name", a->name);
		a->sec = ask_drop(a, kinds);
		dialog_field(&d, "Security", a->sec);
		gtk_editable_set_text(GTK_EDITABLE(a->name), t->name);
	}
	static const char *const certs[] = {"Check it (safer)", "Don't check", NULL};
	a->eap_rows[0] = dialog_field(&d, "Method", a->eap = ask_drop(a, EAP_NAMES));
	a->eap_rows[1] = dialog_field(&d, "User name", a->identity = ask_entry(a, "you@school.example"));
	if (t->identity)
		gtk_editable_set_text(GTK_EDITABLE(a->identity), t->identity);
	a->password = gtk_password_entry_new();
	gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(a->password), TRUE);
	g_signal_connect(a->password, "changed", G_CALLBACK(on_ask_edit), a);
	g_signal_connect(a->password, "activate", G_CALLBACK(on_ask_ok), a);
	a->password_row = dialog_field(&d, "Password", a->password);
	a->eap_rows[2] = dialog_field(&d, "Inner method", a->inner = ask_drop(a, INNER_NAMES));
	a->eap_rows[3] = dialog_field(&d, "Anonymous name", a->anonymous = ask_entry(a, "Optional"));
	a->eap_rows[4] = dialog_field(&d, "Certificate", a->cert = ask_drop(a, certs));
	a->eap_rows[5] = dialog_field(&d, "Server's domain", a->domain = ask_entry(a, "Optional: school.example"));
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	a->ok = dialog_button(&d, "Connect", "suggested-action", G_CALLBACK(on_ask_ok), a);
	if (a->sec)
		for (guint i = 0; i < G_N_ELEMENTS(ASK_SECURITY); i++)
			if (ASK_SECURITY[i] == t->sec)
				gtk_drop_down_set_selected(GTK_DROP_DOWN(a->sec), i);
	ask_check(a);
	gtk_window_set_focus(GTK_WINDOW(d.window), a->name ? a->name : t->sec == SEC_EAP && !t->identity ? a->identity : a->password);
	gtk_window_present(GTK_WINDOW(d.window));
}

// ---- a network's details ------------------------------------------------------------------------

typedef struct {
	char *path, *group, *key;
	GVariant *value;
} Change;

static void on_change_settings(GObject *src, GAsyncResult *res, gpointer data) {
	Change *c = data;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
	if (v && g_variant_is_of_type(v, G_VARIANT_TYPE("(a{sa{sv}})"))) {
		g_autoptr(GVariant) all = g_variant_get_child_value(v, 0);
		g_autoptr(GVariant) next = with_setting(all, c->group, c->key, c->value);
		call(c->path, NM_SAVED, "Update", g_variant_new("(@a{sa{sv}})", next), NULL, NULL);
	}
	g_variant_unref(c->value);
	g_free(c->path);
	g_free(c->group);
	g_free(c->key);
	g_free(c);
}

static void change_saved(const char *path, const char *group, const char *key, GVariant *value) {
	Change *c = g_new0(Change, 1);
	c->path = g_strdup(path);
	c->group = g_strdup(group);
	c->key = g_strdup(key);
	c->value = g_variant_ref_sink(value);
	call(path, NM_SAVED, "GetSettings", NULL, on_change_settings, c);
}

static void on_auto(GObject *sw, GParamSpec *ps, gpointer path) {
	change_saved(path, "connection", "autoconnect", g_variant_new_boolean(gtk_switch_get_active(GTK_SWITCH(sw))));
}

static void on_metered(GObject *sw, GParamSpec *ps, gpointer path) {
	change_saved(path, "connection", "metered", g_variant_new_int32(gtk_switch_get_active(GTK_SWITCH(sw)) ? 1 : 2));
}

static void forget(const char *path) {
	call(path, NM_SAVED, "Delete", NULL, NULL, NULL);
}

static void on_forget(GtkButton *button, gpointer path) {
	forget(path);
	gtk_window_destroy(GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(button))));
}

static void on_secrets(GObject *src, GAsyncResult *res, gpointer button) {
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
	g_autoptr(GtkWidget) b = button;
	GtkWidget *parent = gtk_widget_get_parent(b);
	if (!parent) // closed meanwhile
		return;
	g_autoptr(GVariant) all = v && g_variant_is_of_type(v, G_VARIANT_TYPE("(a{sa{sv}})")) ? g_variant_get_child_value(v, 0) : NULL;
	g_autoptr(GVariant) psk = all ? setting(all, "802-11-wireless-security", "psk", "s") : NULL;
	GtkWidget *l = gtk_label_new(psk ? g_variant_get_string(psk, NULL) : "Not kept here");
	gtk_label_set_selectable(GTK_LABEL(l), TRUE);
	gtk_widget_set_visible(b, FALSE);
	gtk_box_append(GTK_BOX(parent), l);
}

static void on_show_password(GtkButton *button, gpointer path) {
	gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
	call(path, NM_SAVED, "GetSecrets", g_variant_new("(s)", "802-11-wireless-security"), on_secrets, g_object_ref(button));
}

static void detail(GtkWidget *list, const char *title, const char *subtitle, GtkWidget *control) {
	GtkWidget *row = make_row(title, subtitle, control);
	sidebar_forget_row(row);
	gtk_list_box_append(GTK_LIST_BOX(list), row);
}

static void detail_text(GtkWidget *list, const char *title, const char *text) {
	if (!text || !*text)
		return;
	GtkWidget *l = gtk_label_new(text);
	gtk_label_set_selectable(GTK_LABEL(l), TRUE);
	gtk_label_set_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 34);
	gtk_label_set_xalign(GTK_LABEL(l), 1);
	gtk_widget_add_css_class(l, "dim-label");
	detail(list, title, NULL, l);
}

// "address" of each, one per line.
static char *addresses(GDBusProxy *p, const char *prop, gboolean prefix) {
	g_autoptr(GVariant) v = get(p, prop, "aa{sv}");
	GString *s = g_string_new(NULL);
	for (gsize i = 0; v && i < g_variant_n_children(v); i++) {
		g_autoptr(GVariant) one = g_variant_get_child_value(v, i);
		const char *a;
		guint32 n;
		if (!g_variant_lookup(one, "address", "&s", &a))
			continue;
		g_string_append_printf(s, "%s%s", s->len ? "\n" : "", a);
		if (prefix && g_variant_lookup(one, "prefix", "u", &n))
			g_string_append_printf(s, "/%u", n);
	}
	return g_string_free(s, FALSE);
}

static void show_details(Saved *s, Net *net) {
	gboolean active = !g_strcmp0(s->path, w.active);
	Dialog d = dialog_new(s->name, NULL);
	char *path = g_strdup(s->path); // for the callbacks; goes with the window
	g_object_set_data_full(G_OBJECT(d.window), "path", path, g_free);

	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(d.column), list);
	g_autoptr(GVariant) autov = setting(s->settings, "connection", "autoconnect", "b");
	GtkWidget *sw = gtk_switch_new();
	gtk_switch_set_active(GTK_SWITCH(sw), !autov || g_variant_get_boolean(autov));
	g_signal_connect(sw, "notify::active", G_CALLBACK(on_auto), path);
	detail(list, "Connect by itself", NULL, sw);
	g_autoptr(GVariant) metered = setting(s->settings, "connection", "metered", "i");
	sw = gtk_switch_new();
	gtk_switch_set_active(GTK_SWITCH(sw), metered && g_variant_get_int32(metered) == 1);
	g_signal_connect(sw, "notify::active", G_CALLBACK(on_metered), path);
	detail(list, "Limited data", "Apps hold back big downloads (a phone's hotspot)", sw);
	if (s->sec == SEC_PSK || s->sec == SEC_SAE) {
		GtkWidget *show = gtk_button_new_with_label("Show");
		g_signal_connect(show, "clicked", G_CALLBACK(on_show_password), path);
		detail(list, "Password", NULL, show);
	}

	GtkWidget *info = new_list();
	gtk_box_append(GTK_BOX(d.column), info);
	detail_text(info, "Security", SECURITY_NAMES[s->sec]);
	if (net) {
		g_autofree char *sig = g_strdup_printf("%d %%", net->strength);
		g_autofree char *freq = g_strdup_printf("%.1f GHz", net->freq / 1000.0);
		detail_text(info, "Signal", sig);
		detail_text(info, "Frequency", freq);
	}
	if (active && w.dev) {
		g_autoptr(GDBusProxy) dev = proxy_of(w.dev, NM_DEVICE);
		g_autoptr(GDBusProxy) wifi = proxy_of(w.dev, NM_WIFI);
		g_autofree char *p4 = get_text(dev, "Ip4Config", "o"), *p6 = get_text(dev, "Ip6Config", "o");
		g_autoptr(GDBusProxy) ip4 = proxy_of(p4, NM ".IP4Config");
		g_autoptr(GDBusProxy) ip6 = proxy_of(p6, NM ".IP6Config");
		g_autofree char *a4 = addresses(ip4, "AddressData", FALSE), *a6 = addresses(ip6, "AddressData", FALSE);
		g_autofree char *dns = addresses(ip4, "NameserverData", FALSE);
		g_autofree char *gw = get_text(ip4, "Gateway", "s"), *mac = get_text(dev, "HwAddress", "s");
		guint32 rate = get_uint(wifi, "Bitrate");
		g_autofree char *speed = rate ? g_strdup_printf("%u Mb/s", rate / 1000) : NULL;
		detail_text(info, "Speed", speed);
		detail_text(info, "IPv4 address", a4);
		detail_text(info, "IPv6 address", a6);
		detail_text(info, "Router", gw);
		detail_text(info, "DNS", dns);
		detail_text(info, "Hardware address", mac);
	}

	dialog_button(&d, "Forget Network", "destructive-action", G_CALLBACK(on_forget), path);
	GtkWidget *close = dialog_button(&d, "Close", NULL, NULL, NULL);
	gtk_window_set_focus(GTK_WINDOW(d.window), close);
	gtk_window_present(GTK_WINDOW(d.window));
}

// ---- the networks' rows ---------------------------------------------------------------------

static void net_free(gpointer data) {
	Net *n = data;
	gtk_list_box_remove(GTK_LIST_BOX(w.net_list), n->r.row);
	g_free(n->key);
	g_free(n->name);
	g_free(n->ap);
	g_bytes_unref(n->ssid);
	g_free(n);
}

static void on_net_button(GtkButton *b, gpointer data) {
	Net *n = data;
	if (n->active && w.dev) {
		call(w.dev, NM_DEVICE, "Disconnect", NULL, NULL, NULL);
		return;
	}
	Saved *s = saved_for(n->ssid, n->sec);
	Target *t = g_new0(Target, 1);
	t->ssid = g_bytes_ref(n->ssid);
	t->name = g_strdup(n->name);
	t->ap = g_strdup(n->ap);
	t->sec = n->sec;
	t->saved = s ? g_strdup(s->path) : NULL;
	if (s || n->sec == SEC_OPEN) {
		connect_to(t, NULL);
	} else if (n->sec == SEC_OWE) {
		g_autoptr(GVariant) x = g_variant_ref_sink(g_variant_new_array(G_VARIANT_TYPE("{sa{sv}}"), NULL, 0));
		put(&x, "802-11-wireless-security", "key-mgmt", g_variant_new_string("owe"));
		connect_to(t, x);
	} else {
		ask_password(t, NULL);
	}
}

static void on_net_more(GtkButton *b, gpointer data) {
	Net *n = data;
	Saved *s = saved_for(n->ssid, n->sec);
	if (s)
		show_details(s, n);
}

static Net *net_new(const char *key, GBytes *ssid, Security sec) {
	Net *n = g_new0(Net, 1);
	n->key = g_strdup(key);
	n->ssid = g_bytes_ref(ssid);
	n->name = ssid_text(ssid);
	n->sec = sec;
	n->r = live_row("network-wireless-symbolic");
	g_object_set_data(G_OBJECT(n->r.row), "net", n);
	n->spinner = live_row_add(&n->r, gtk_spinner_new());
	n->lock = live_row_add(&n->r, gtk_image_new_from_icon_name("network-wireless-encrypted-symbolic"));
	gtk_widget_add_css_class(n->lock, "dim-label");
	gtk_widget_set_visible(n->lock, sec >= SEC_WEP);
	n->button = live_row_add(&n->r, gtk_button_new());
	g_signal_connect(n->button, "clicked", G_CALLBACK(on_net_button), n);
	n->more = live_row_add(&n->r, gtk_button_new_from_icon_name("emblem-system-symbolic"));
	gtk_widget_add_css_class(n->more, "flat");
	gtk_widget_set_tooltip_text(n->more, "Details");
	g_signal_connect(n->more, "clicked", G_CALLBACK(on_net_more), n);
	gtk_list_box_append(GTK_LIST_BOX(w.net_list), n->r.row);
	g_hash_table_insert(w.nets, n->key, n);
	return n;
}

static void net_fill(Net *n) {
	Saved *s = saved_for(n->ssid, n->sec);
	gboolean busy = job.id && g_bytes_equal(job.to->ssid, n->ssid) && same_kind(job.to->sec, n->sec);
	// NetworkManager's own doing (at login, after a wake-up).
	gboolean getting = n->active && w.dev_state >= 40 && w.dev_state < 100;
	int q = n->strength;
	const char *icon = q >= 80 ? "network-wireless-signal-excellent-symbolic"
		: q >= 55			   ? "network-wireless-signal-good-symbolic"
		: q >= 30			   ? "network-wireless-signal-ok-symbolic"
		: q >= 5			   ? "network-wireless-signal-weak-symbolic"
							   : "network-wireless-signal-none-symbolic";
	live_row_text(&n->r, n->name,
		busy || getting ? "Connecting…" : n->active ? "Connected" : s ? "Saved" : n->sec == SEC_OPEN ? "Open: others can read what isn't encrypted" : NULL);
	gtk_image_set_from_icon_name(GTK_IMAGE(n->r.icon), icon);
	gtk_button_set_label(GTK_BUTTON(n->button), n->active && !busy ? "Disconnect" : "Connect");
	gtk_widget_set_sensitive(n->button, !busy);
	gtk_widget_set_visible(n->spinner, busy || getting);
	gtk_spinner_set_spinning(GTK_SPINNER(n->spinner), busy || getting);
	gtk_widget_set_visible(n->more, s != NULL);
}

static int sort_nets(GtkListBoxRow *x, GtkListBoxRow *y, gpointer _) {
	Net *a = g_object_get_data(G_OBJECT(x), "net"), *c = g_object_get_data(G_OBJECT(y), "net");
	return a->rank != c->rank ? c->rank - a->rank : g_utf8_collate(a->name, c->name);
}

// ---- saved networks -------------------------------------------------------------------------

static void saved_free(gpointer data) {
	Saved *s = data;
	if (s->r.row)
		gtk_list_box_remove(GTK_LIST_BOX(w.saved_list), s->r.row);
	g_free(s->path);
	g_free(s->name);
	g_bytes_unref(s->ssid);
	g_variant_unref(s->settings);
	g_free(s);
}

static void on_saved_more(GtkButton *b, gpointer data) {
	show_details(data, NULL);
}

static int sort_saved(GtkListBoxRow *x, GtkListBoxRow *y, gpointer _) {
	Saved *a = g_object_get_data(G_OBJECT(x), "saved"), *c = g_object_get_data(G_OBJECT(y), "saved");
	return a && c ? g_utf8_collate(a->name, c->name) : 0;
}

static void on_settings(GObject *src, GAsyncResult *res, gpointer data) {
	g_autofree char *path = data;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
	if (!v || !w.om || !g_variant_is_of_type(v, G_VARIANT_TYPE("(a{sa{sv}})")))
		return;
	g_autoptr(GVariant) all = g_variant_get_child_value(v, 0);
	g_autoptr(GVariant) ssid = setting(all, "802-11-wireless", "ssid", "ay");
	g_autoptr(GVariant) mode = setting(all, "802-11-wireless", "mode", "s");
	g_hash_table_remove(w.saved, path);
	if (!ssid || (mode && !strcmp(g_variant_get_string(mode, NULL), "ap"))) // not Wi-Fi, or our own hotspot
		return;
	Saved *s = g_new0(Saved, 1);
	s->path = g_strdup(path);
	s->ssid = bytes_of(ssid);
	s->name = ssid_text(s->ssid);
	s->sec = saved_security(all);
	s->settings = g_variant_ref(all);
	s->r = live_row("network-wireless-symbolic");
	g_object_set_data(G_OBJECT(s->r.row), "saved", s);
	live_row_text(&s->r, s->name, NULL);
	GtkWidget *more = live_row_add(&s->r, gtk_button_new_from_icon_name("emblem-system-symbolic"));
	gtk_widget_add_css_class(more, "flat");
	gtk_widget_set_tooltip_text(more, "Details");
	g_signal_connect(more, "clicked", G_CALLBACK(on_saved_more), s);
	gtk_list_box_append(GTK_LIST_BOX(w.saved_list), s->r.row);
	g_hash_table_insert(w.saved, s->path, s);
	w.resort = TRUE;
	refresh_soon();
}

static void read_saved(const char *path) {
	call(path, NM_SAVED, "GetSettings", NULL, on_settings, g_strdup(path));
}

static void on_saved_toggle(GtkToggleButton *b, gpointer _) {
	refresh_soon();
}

static void on_hidden(GtkButton *b, gpointer _) {
	Target *t = g_new0(Target, 1);
	t->ssid = g_bytes_new(NULL, 0);
	t->name = g_strdup("");
	t->sec = SEC_PSK;
	t->hidden = TRUE;
	ask_password(t, NULL);
}

// ---- the whole page -------------------------------------------------------------------------

static gboolean net_gone(gpointer key, gpointer data, gpointer _) {
	return !((Net *)data)->seen;
}

static gboolean refresh(gpointer _) {
	w.refresh_id = 0;
	w.filling = TRUE;
	g_autoptr(GDBusProxy) nm = proxy_of(NM_PATH, NM);
	GList *all = w.om ? g_dbus_object_manager_get_objects(w.om) : NULL;

	g_clear_pointer(&w.dev, g_free);
	g_clear_pointer(&w.active, g_free);
	for (GList *l = all; l; l = l->next) {
		g_autoptr(GDBusInterface) i = g_dbus_object_get_interface(l->data, NM_WIFI);
		const char *path = g_dbus_object_get_object_path(l->data);
		if (i && (!w.dev || strcmp(path, w.dev) < 0)) {
			g_free(w.dev);
			w.dev = g_strdup(path);
		}
	}
	g_autoptr(GDBusProxy) dev = proxy_of(w.dev, NM_DEVICE);
	g_autoptr(GDBusProxy) wifi = proxy_of(w.dev, NM_WIFI);
	w.dev_state = get_uint(dev, "State");
	g_autofree char *active_path = get_text(dev, "ActiveConnection", "o");
	g_autoptr(GDBusProxy) active = proxy_of(active_path, NM_ACTIVE);
	w.active = get_text(active, "Connection", "o");
	g_autofree char *active_ap = get_text(wifi, "ActiveAccessPoint", "o");

	gboolean hard = nm && !get_bool(nm, "WirelessHardwareEnabled");
	gboolean on = nm && get_bool(nm, "WirelessEnabled") && !hard;
	if (g_get_monotonic_time() >= w.hold)
		gtk_switch_set_active(GTK_SWITCH(w.power), on);
	gtk_widget_set_sensitive(w.power_row, nm && w.dev && !hard);
	gtk_widget_set_visible(w.portal_row, get_uint(nm, "Connectivity") == 2);
	const char *note = !w.om ? "Looking for Wi-Fi…"
		: !nm	? "NetworkManager isn't running."
		: hard	? "Wi-Fi is switched off by a key or switch on the computer."
		: !w.dev ? "No Wi-Fi adapter found."
				 : w.problem;
	gtk_label_set_text(GTK_LABEL(w.note), note ? note : "");
	gtk_widget_set_visible(w.note, note != NULL);

	// Gather the access points into networks.
	GHashTableIter it;
	gpointer v;
	g_hash_table_iter_init(&it, w.nets);
	while (g_hash_table_iter_next(&it, NULL, &v))
		((Net *)v)->seen = ((Net *)v)->active = FALSE;
	gboolean changed = w.resort;
	w.resort = FALSE;
	for (GList *l = all; l && on && w.dev; l = l->next) {
		const char *path = g_dbus_object_get_object_path(l->data);
		g_autoptr(GDBusInterface) i = g_dbus_object_get_interface(l->data, NM_AP);
		g_autoptr(GVariant) raw = i ? get(G_DBUS_PROXY(i), "Ssid", "ay") : NULL;
		if (!raw || !g_variant_n_children(raw)) // hidden
			continue;
		GDBusProxy *p = G_DBUS_PROXY(i);
		g_autoptr(GBytes) ssid = bytes_of(raw);
		Security sec = ap_security(p);
		gsize size;
		const guchar *data = g_bytes_get_data(ssid, &size);
		g_autofree char *b64 = g_base64_encode(data, size);
		g_autofree char *key = g_strdup_printf("%d %s", sec == SEC_SAE ? SEC_PSK : sec, b64);
		Net *n = g_hash_table_lookup(w.nets, key);
		if (!n) {
			n = net_new(key, ssid, sec);
			changed = TRUE;
		}
		g_autoptr(GVariant) sv = get(p, "Strength", "y");
		int strength = sv ? g_variant_get_byte(sv) : 0;
		gboolean in_use = !g_strcmp0(path, active_ap);
		// The one in use speaks for the network, else the strongest.
		if (!n->seen || in_use || (strength > n->strength && !n->active)) {
			n->strength = strength;
			n->freq = get_uint(p, "Frequency");
			n->sec = sec;
			g_free(n->ap);
			n->ap = g_strdup(path);
		}
		n->active |= in_use;
		n->seen = TRUE;
	}
	changed |= g_hash_table_foreach_remove(w.nets, net_gone, NULL) > 0;

	// Saved networks that came or went.
	GHashTable *there = g_hash_table_new(g_str_hash, g_str_equal);
	for (GList *l = all; l; l = l->next) {
		g_autoptr(GDBusInterface) i = g_dbus_object_get_interface(l->data, NM_SAVED);
		if (i)
			g_hash_table_add(there, (gpointer)g_dbus_object_get_object_path(l->data));
	}
	g_hash_table_iter_init(&it, w.saved);
	gpointer k;
	while (g_hash_table_iter_next(&it, &k, NULL))
		if (!g_hash_table_contains(there, k))
			g_hash_table_iter_remove(&it);
	g_hash_table_unref(there);

	g_hash_table_iter_init(&it, w.nets);
	static char *last_active;
	changed |= g_strcmp0(last_active, w.active) != 0;
	g_free(last_active);
	last_active = g_strdup(w.active);
	while (g_hash_table_iter_next(&it, NULL, &v)) {
		Net *n = v;
		net_fill(n);
		if (changed)
			n->rank = n->strength + (n->active ? 1000 : 0) + (saved_for(n->ssid, n->sec) ? 500 : 0);
	}
	if (changed)
		gtk_list_box_invalidate_sort(GTK_LIST_BOX(w.net_list));
	g_list_free_full(all, g_object_unref);

	guint nets = g_hash_table_size(w.nets), saved = g_hash_table_size(w.saved);
	gboolean usable = on && w.dev;
	gtk_widget_set_visible(w.net_heading, usable);
	gtk_widget_set_visible(w.net_list, nets > 0);
	gtk_widget_set_visible(w.net_foot, usable);
	gtk_label_set_text(GTK_LABEL(w.net_heading), nets ? "Networks" : "Looking for networks…");
	g_autofree char *count = g_strdup_printf("Saved networks (%u)", saved);
	gtk_label_set_text(GTK_LABEL(w.saved_label), count);
	gtk_widget_set_visible(w.saved_heading, saved > 0);
	gtk_widget_set_visible(w.saved_list, saved > 0 && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(w.saved_button)));
	w.filling = FALSE;
	return G_SOURCE_REMOVE;
}

static void refresh_soon(void) {
	if (!w.refresh_id)
		w.refresh_id = g_timeout_add(100, refresh, NULL);
}

static void on_power_set(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
	if (!v)
		w.hold = 0, refresh_soon();
}

static gboolean refresh_once(gpointer _) {
	if (w.om)
		refresh_soon();
	return G_SOURCE_REMOVE;
}

static void on_power(GObject *sw, GParamSpec *ps, gpointer _) {
	if (w.filling || !w.bus)
		return;
	g_clear_pointer(&w.problem, g_free);
	w.hold = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
	g_timeout_add(2100, refresh_once, NULL);
	call(NM_PATH, PROPS, "Set", g_variant_new("(ssv)", NM, "WirelessEnabled", g_variant_new_boolean(gtk_switch_get_active(GTK_SWITCH(sw)))),
		on_power_set, NULL);
}

static void on_sign_in(GtkButton *b, gpointer _) {
	g_autoptr(GDBusProxy) nm = proxy_of(NM_PATH, NM);
	g_autofree char *uri = get_text(nm, "ConnectivityCheckUri", "s");
	// The sign-in page takes over any plain http page.
	const char *argv[] = {"xdg-open", uri && g_str_has_prefix(uri, "http://") ? uri : "http://neverssl.com/", NULL};
	spawn_detached(argv);
}

// A scan takes the adapter off its network for seconds (4-7 s seen on Intel cards, every band):
// downloads stall meanwhile. So: one when the page opens, then again only while not connected
// (looking for a network); connected, NetworkManager's own list stays current enough.
#define NM_DEVICE_STATE_ACTIVATED 100
static gboolean scan(gpointer first) {
	if (w.dev && gtk_switch_get_active(GTK_SWITCH(w.power)) && (first || w.dev_state != NM_DEVICE_STATE_ACTIVATED))
		call(w.dev, NM_WIFI, "RequestScan", g_variant_new("(a{sv})", NULL), NULL, NULL);
	return G_SOURCE_CONTINUE;
}

// ---- opening and closing the page -----------------------------------------------------------

static void on_object_added(GDBusObjectManager *om, GDBusObject *o, gpointer _) {
	g_autoptr(GDBusInterface) i = g_dbus_object_get_interface(o, NM_SAVED);
	if (i)
		read_saved(g_dbus_object_get_object_path(o));
	refresh_soon();
}

static void on_object_removed(GDBusObjectManager *om, GDBusObject *o, gpointer _) {
	refresh_soon();
}

static void on_properties(GDBusObjectManagerClient *om, GDBusObjectProxy *o, GDBusProxy *p, GVariant *changed,
	const char *const *gone, gpointer _) {
	// The traffic counters and so on of the other adapters don't matter.
	const char *iface = g_dbus_proxy_get_interface_name(p);
	if (!strcmp(iface, NM) || !strcmp(iface, NM_WIFI) || !strcmp(iface, NM_AP) || !strcmp(iface, NM_DEVICE) || !strcmp(iface, NM_ACTIVE))
		refresh_soon();
}

static void on_signal(GDBusObjectManagerClient *om, GDBusObjectProxy *o, GDBusProxy *p, const char *sender, const char *name,
	GVariant *args, gpointer _) {
	if (!strcmp(name, "Updated") && !strcmp(g_dbus_proxy_get_interface_name(p), NM_SAVED))
		read_saved(g_dbus_proxy_get_object_path(p));
}

static void on_om(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GError) err = NULL;
	GDBusObjectManager *om = g_dbus_object_manager_client_new_for_bus_finish(res, &err);
	if (!om) {
		if (!g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_warning("wifi: %s", err->message);
		return;
	}
	w.om = om;
	g_clear_object(&w.starting);
	if (!w.bus)
		w.bus = g_object_ref(g_dbus_object_manager_client_get_connection(G_DBUS_OBJECT_MANAGER_CLIENT(om)));
	g_signal_connect(om, "object-added", G_CALLBACK(on_object_added), NULL);
	g_signal_connect(om, "object-removed", G_CALLBACK(on_object_removed), NULL);
	g_signal_connect(om, "interface-proxy-properties-changed", G_CALLBACK(on_properties), NULL);
	g_signal_connect(om, "interface-proxy-signal", G_CALLBACK(on_signal), NULL);
	GList *all = g_dbus_object_manager_get_objects(om);
	for (GList *l = all; l; l = l->next)
		on_object_added(om, l->data, NULL);
	g_list_free_full(all, g_object_unref);
	refresh(NULL);
	scan(GINT_TO_POINTER(1));
	w.scan_id = g_timeout_add_seconds(SCAN_SECONDS, scan, NULL);
}

static void on_open(GtkWidget *page, gpointer _) {
	if (w.om || w.starting)
		return;
	w.starting = g_cancellable_new();
	g_dbus_object_manager_client_new_for_bus(G_BUS_TYPE_SYSTEM, G_DBUS_OBJECT_MANAGER_CLIENT_FLAGS_DO_NOT_AUTO_START, NM,
		"/org/freedesktop", NULL, NULL, NULL, w.starting, on_om, NULL);
	refresh_soon();
}

static void on_close(GtkWidget *page, gpointer _) {
	if (w.starting)
		g_cancellable_cancel(w.starting);
	g_clear_object(&w.starting);
	g_clear_handle_id(&w.refresh_id, g_source_remove);
	g_clear_handle_id(&w.scan_id, g_source_remove);
	if (w.om) {
		g_signal_handlers_disconnect_by_func(w.om, on_object_added, NULL);
		g_signal_handlers_disconnect_by_func(w.om, on_object_removed, NULL);
		g_signal_handlers_disconnect_by_func(w.om, on_properties, NULL);
		g_signal_handlers_disconnect_by_func(w.om, on_signal, NULL);
	}
	g_clear_object(&w.om);
	g_clear_pointer(&w.problem, g_free);
	g_hash_table_remove_all(w.nets);
	g_hash_table_remove_all(w.saved);
}

GtkWidget *wifi_page(void) {
	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);
	w.nets = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, net_free);
	w.saved = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, saved_free);

	add_heading(column, "Wi-Fi");
	GtkWidget *list = w.list_top = new_list();
	gtk_box_append(GTK_BOX(column), list);
	w.power = gtk_switch_new();
	g_signal_connect(w.power, "notify::active", G_CALLBACK(on_power), NULL);
	w.power_row = make_row("Wi-Fi", NULL, w.power);
	gtk_list_box_append(GTK_LIST_BOX(list), w.power_row);
	GtkWidget *sign = gtk_button_new_with_label("Sign In…");
	g_signal_connect(sign, "clicked", G_CALLBACK(on_sign_in), NULL);
	w.portal_row = make_row("Sign-in required", "Open the network's sign-in page", sign);
	sidebar_forget_row(w.portal_row);
	gtk_list_box_append(GTK_LIST_BOX(list), w.portal_row);
	w.note = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(w.note), 0);
	gtk_label_set_wrap(GTK_LABEL(w.note), TRUE);
	gtk_widget_set_margin_top(w.note, 8);
	gtk_widget_set_margin_start(w.note, 4);
	gtk_box_append(GTK_BOX(column), w.note);

	w.net_heading = add_heading(column, "Networks");
	w.net_list = new_list();
	gtk_list_box_set_sort_func(GTK_LIST_BOX(w.net_list), sort_nets, NULL, NULL);
	gtk_box_append(GTK_BOX(column), w.net_list);
	w.net_foot = gtk_button_new_with_label("Connect to a Hidden Network…");
	gtk_widget_set_halign(w.net_foot, GTK_ALIGN_START);
	gtk_widget_set_margin_top(w.net_foot, 10);
	g_signal_connect(w.net_foot, "clicked", G_CALLBACK(on_hidden), NULL);
	gtk_box_append(GTK_BOX(column), w.net_foot);

	w.saved_heading = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(w.saved_heading, "lnome-heading");
	w.saved_label = gtk_label_new(NULL);
	gtk_box_append(GTK_BOX(w.saved_heading), w.saved_label);
	w.saved_button = gtk_toggle_button_new_with_label("Show");
	g_signal_connect(w.saved_button, "toggled", G_CALLBACK(on_saved_toggle), NULL);
	gtk_box_append(GTK_BOX(w.saved_heading), w.saved_button);
	gtk_box_append(GTK_BOX(column), w.saved_heading);
	w.saved_list = new_list();
	gtk_list_box_set_sort_func(GTK_LIST_BOX(w.saved_list), sort_saved, NULL, NULL);
	gtk_box_append(GTK_BOX(column), w.saved_list);

	refresh(NULL);
	g_signal_connect(scroll, "map", G_CALLBACK(on_open), NULL);
	g_signal_connect(scroll, "unmap", G_CALLBACK(on_close), NULL);
	return scroll;
}
