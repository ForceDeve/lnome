// The low battery warning: a notification at the level from lnome Settings → Power, and critical
// ones (they stay, and get through Do Not Disturb) at 10 % and 5 %. Plugging in takes it away.
// UPower says what the battery does; at about 2 % it turns the computer off by itself.
//
// With "Power saver when low", the power saver profile is held from the first warning until plugged
// in. And when the charger comes or goes, swayidle gets the suspend time for that (lnome Settings).
#include "dialogs.h"

#include <glib/gstdio.h>
#include <string.h>
#include <time.h>

#define UP_NAME "org.freedesktop.UPower"
#define UP_PATH "/org/freedesktop/UPower"
#define NOTIFY_NAME "org.freedesktop.Notifications"
#define NOTIFY_PATH "/org/freedesktop/Notifications"
#define PPD_NAME "net.hadess.PowerProfiles"
#define PPD_PATH "/net/hadess/PowerProfiles"

enum { VERY_LOW = 10, ALMOST_EMPTY = 5 };
enum { UP_BATTERY = 2 };                    // org.freedesktop.UPower.Device Type
enum { UP_DISCHARGING = 2, UP_EMPTY = 3 }; // and State

static struct {
	GDBusConnection *session;
	GDBusProxy *upower, *device;
	int warned; // 0 not yet, 1 low, 2 very low, 3 almost empty
	guint32 note;
	gboolean sending;
	int retries;
	gboolean holding, hold_busy;
	guint32 hold;
	int on_battery; // -1 not known yet
	char *end;      // what UPower does when it's empty: PowerOff, Hibernate, HybridSleep
} b = {.on_battery = -1};

static void check(void);

// ---- settings -----------------------------------------------------------------------------------

static GKeyFile *load_settings(void) {
	GKeyFile *kf = g_key_file_new();
	g_autofree char *path = g_build_filename(g_get_user_config_dir(), "lnome", "settings.ini", NULL);
	g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
	return kf;
}

// ---- what UPower says ---------------------------------------------------------------------------

static double get_double(const char *prop) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(b.device, prop);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE) ? g_variant_get_double(v) : 0;
}

static guint32 get_uint(const char *prop) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(b.device, prop);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(v) : 0;
}

static gint64 get_int64(const char *prop) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(b.device, prop);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_INT64) ? g_variant_get_int64(v) : 0;
}

static gboolean get_bool(GDBusProxy *p, const char *prop) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(p, prop);
	return v && g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(v);
}

// ---- the notification ---------------------------------------------------------------------------

static void close_note(void) {
	if (b.note)
		g_dbus_connection_call(b.session, NOTIFY_NAME, NOTIFY_PATH, NOTIFY_NAME, "CloseNotification",
			g_variant_new("(u)", b.note), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
	b.note = 0;
}

static gboolean try_again(gpointer _) {
	check();
	return G_SOURCE_REMOVE;
}

static void on_sent(GObject *src, GAsyncResult *res, gpointer stage) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	b.sending = FALSE;
	if (v) {
		b.retries = 0;
		g_variant_get(v, "(u)", &b.note);
		if (b.warned == 0) // plugged in meanwhile
			close_note();
		else
			check();
		return;
	}
	g_warning("battery warning: %s", err->message);
	if (b.warned == GPOINTER_TO_INT(stage)) // at login, the notification service may not be up yet
		b.warned--;
	if (b.retries++ < 12)
		g_timeout_add_seconds(5, try_again, NULL);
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

static char *time_left(void) {
	gint64 min = 0;
	if (!shell_estimate(&min, NULL))
		min = get_int64("TimeToEmpty") / 60;
	if (min < 1)
		return g_strdup("");
	if (min < 60)
		return g_strdup_printf("About %d minute%s left. ", (int)min, min == 1 ? "" : "s");
	return g_strdup_printf("About %d h %d min left. ", (int)(min / 60), (int)(min % 60));
}

static void warn(int stage, int percent) {
	static const char *const titles[] = {"Battery low", "Battery very low", "Battery almost empty"};
	const char *end = !b.end || !strcmp(b.end, "PowerOff") ? "turns off" : "goes to sleep";
	g_autofree char *left = time_left();
	g_autofree char *title = g_strdup_printf("%s: %d %%", titles[stage - 1], percent);
	g_autofree char *body =
		stage == 1 ? g_strdup_printf("%sPlug in the charger soon.", left)
		: stage == 2 ? g_strdup_printf("%sPlug in the charger. When it's empty, the computer %s by itself.", left, end)
					 : g_strdup_printf("Save your work and plug in the charger now: the computer %s by itself very soon.", end);

	GVariantBuilder hints;
	g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(stage == 1 ? 1 : 2));
	const char *const actions[] = {"power", "Power Settings", NULL};
	b.sending = TRUE;
	g_dbus_connection_call(b.session, NOTIFY_NAME, NOTIFY_PATH, NOTIFY_NAME, "Notify",
		g_variant_new("(susss^asa{sv}i)", "Power", b.note, stage == 1 ? "battery-low-symbolic" : "battery-caution-symbolic",
			title, body, actions, &hints, -1),
		G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 10000, NULL, on_sent, GINT_TO_POINTER(stage));
}

static void on_note_signal(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name,
	GVariant *params, gpointer _) {
	guint32 id = 0;
	if (!b.note)
		return;
	if (!strcmp(name, "ActionInvoked") && g_variant_is_of_type(params, G_VARIANT_TYPE("(us)"))) {
		g_variant_get(params, "(u&s)", &id, NULL);
		if (id != b.note)
			return;
		const char *argv[] = {"lnome-settings", "--page", "power", NULL};
		g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
	} else if (!strcmp(name, "NotificationClosed") && g_variant_is_of_type(params, G_VARIANT_TYPE("(uu)"))) {
		g_variant_get(params, "(uu)", &id, NULL);
		if (id == b.note)
			b.note = 0;
	}
}

// ---- power saver when low -----------------------------------------------------------------------

static void on_held(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
	b.hold_busy = FALSE;
	if (!v) // no power-profiles-daemon
		return;
	g_variant_get(v, "(u)", &b.hold);
	b.holding = TRUE;
	check();
}

// The hold also ends by itself when the user picks another power mode.
static void hold_saver(gboolean want) {
	GDBusConnection *sys = g_dbus_proxy_get_connection(b.upower);
	if (b.hold_busy || want == b.holding)
		return;
	if (want) {
		b.hold_busy = TRUE;
		g_dbus_connection_call(sys, PPD_NAME, PPD_PATH, PPD_NAME, "HoldProfile",
			g_variant_new("(sss)", "power-saver", "The battery is low", "dev.lnome.Dialogs"), G_VARIANT_TYPE("(u)"),
			G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_held, NULL);
	} else {
		b.holding = FALSE;
		g_dbus_connection_call(sys, PPD_NAME, PPD_PATH, PPD_NAME, "ReleaseProfile", g_variant_new("(u)", b.hold), NULL,
			G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
	}
}

// ---- deciding -----------------------------------------------------------------------------------

static void check(void) {
	if (!b.device || b.sending)
		return;
	g_autoptr(GKeyFile) kf = load_settings();
	g_autoptr(GError) err = NULL;
	int low = g_key_file_get_integer(kf, "power", "low-battery", &err);
	if (err)
		low = 20;

	guint32 state = get_uint("State");
	gboolean draining = get_uint("Type") == UP_BATTERY && get_bool(b.device, "IsPresent") &&
		(state == UP_DISCHARGING || state == UP_EMPTY);
	int percent = (int)(get_double("Percentage") + 0.5);
	int stage = !draining ? 0 : percent <= ALMOST_EMPTY ? 3 : percent <= VERY_LOW ? 2 : percent <= low ? 1 : 0;

	if (!draining) {
		b.warned = 0;
		close_note();
	} else if (stage > b.warned) {
		b.warned = stage;
		warn(stage, percent);
	}

	// Once held, until plugged in: not again and again if the user picks another mode.
	static gboolean tried;
	if (!draining) {
		tried = FALSE;
		hold_saver(FALSE);
	} else if (stage && !tried && g_key_file_get_boolean(kf, "power", "auto-saver", NULL)) {
		tried = TRUE;
		hold_saver(TRUE);
	}
}

// The charger came or went: the time until an idle computer suspends may be another one now.
static void check_source(void) {
	g_autoptr(GVariant) v = g_dbus_proxy_get_cached_property(b.upower, "OnBattery");
	if (!v)
		return;
	int on = g_variant_get_boolean(v);
	gboolean changed = b.on_battery >= 0 && on != b.on_battery;
	b.on_battery = on;
	if (!changed)
		return;
	g_autofree char *text = b.device && get_bool(b.device, "IsPresent")
		? g_strdup_printf("%s, %d%%", on ? "On battery" : "Plugged in", (int)(get_double("Percentage") + 0.5))
		: g_strdup(on ? "On battery" : "Plugged in");
	shell_popup("charger", on ? "battery-symbolic" : "ac-adapter-symbolic", text);
	g_autoptr(GKeyFile) kf = load_settings();
	if (g_key_file_get_integer(kf, "power", "suspend-battery", NULL) == g_key_file_get_integer(kf, "power", "suspend-plugged", NULL))
		return;
	const char *argv[] = {"setsid", "-f", "lnome-settings", "--run-idle", NULL};
	g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
}

// ---- start --------------------------------------------------------------------------------------

static void on_device_changed(GDBusProxy *p, GVariant *changed, char **gone, gpointer _) {
	check();
}

static void on_upower_changed(GDBusProxy *p, GVariant *changed, char **gone, gpointer _) {
	check_source();
}

static void on_device(GObject *src, GAsyncResult *res, gpointer _) {
	b.device = g_dbus_proxy_new_for_bus_finish(res, NULL);
	if (!b.device)
		return;
	g_signal_connect(b.device, "g-properties-changed", G_CALLBACK(on_device_changed), NULL);
	check();
}

static void on_end(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GVariant) v = g_dbus_proxy_call_finish(G_DBUS_PROXY(src), res, NULL);
	if (v && g_variant_is_of_type(v, G_VARIANT_TYPE("(s)")))
		g_variant_get(v, "(s)", &b.end);
}

static void on_upower(GObject *src, GAsyncResult *res, gpointer _) {
	b.upower = g_dbus_proxy_new_for_bus_finish(res, NULL);
	if (!b.upower)
		return;
	g_signal_connect(b.upower, "g-properties-changed", G_CALLBACK(on_upower_changed), NULL);
	check_source();
	g_dbus_proxy_call(b.upower, "GetCriticalAction", NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_end, NULL);
	g_dbus_proxy_new_for_bus(G_BUS_TYPE_SYSTEM, G_DBUS_PROXY_FLAGS_NONE, NULL, UP_NAME, UP_PATH "/devices/DisplayDevice",
		UP_NAME ".Device", NULL, on_device, NULL);
}

void battery_start(void) {
	b.session = g_application_get_dbus_connection(G_APPLICATION(dialogs_app));
	if (!b.session)
		return;
	g_dbus_connection_signal_subscribe(b.session, NOTIFY_NAME, NOTIFY_NAME, NULL, NOTIFY_PATH, NULL,
		G_DBUS_SIGNAL_FLAGS_NONE, on_note_signal, NULL, NULL);
	g_dbus_proxy_new_for_bus(G_BUS_TYPE_SYSTEM, G_DBUS_PROXY_FLAGS_NONE, NULL, UP_NAME, UP_PATH, UP_NAME, NULL, on_upower, NULL);
}
