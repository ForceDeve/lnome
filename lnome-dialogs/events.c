// The small pop-ups for what the system bus and the media players tell: Bluetooth devices coming
// and going, and the next song. (The charger: battery.c. The rest is lnome-shell's own.)
#include "dialogs.h"

#include <string.h>

// ---- Bluetooth ----------------------------------------------------------------------------------

static void on_device(GObject *src, GAsyncResult *res, gpointer connected) {
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
	if (!v)
		return; // it was removed altogether
	g_autoptr(GVariant) props = g_variant_get_child_value(v, 0);
	const char *name = NULL, *icon = NULL;
	if (!g_variant_lookup(props, "Alias", "&s", &name) || !*name)
		return;
	if (!g_variant_lookup(props, "Icon", "&s", &icon))
		icon = "";
	const char *symbol = strstr(icon, "head") ? "audio-headphones-symbolic"
		: strstr(icon, "keyboard")            ? "input-keyboard-symbolic"
		: strstr(icon, "mouse")               ? "input-mouse-symbolic"
		: strstr(icon, "gaming")              ? "input-gaming-symbolic"
		: strstr(icon, "audio")               ? "audio-speakers-symbolic"
											  : "bluetooth-active-symbolic";
	g_autofree char *text = g_strdup_printf("%s %s", name, GPOINTER_TO_INT(connected) ? "connected" : "disconnected");
	shell_popup("bluetooth", symbol, text);
}

static void on_bluez(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name,
	GVariant *params, gpointer _) {
	gboolean connected;
	if (!g_variant_is_of_type(params, G_VARIANT_TYPE("(sa{sv}as)")))
		return;
	g_autoptr(GVariant) changed = g_variant_get_child_value(params, 1);
	if (!g_variant_lookup(changed, "Connected", "b", &connected))
		return;
	g_dbus_connection_call(c, "org.bluez", path, "org.freedesktop.DBus.Properties", "GetAll",
		g_variant_new("(s)", "org.bluez.Device1"), G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, NULL,
		on_device, GINT_TO_POINTER(connected));
}

static void on_system(GObject *src, GAsyncResult *res, gpointer _) {
	GDBusConnection *sys = g_bus_get_finish(res, NULL); // kept
	if (sys)
		g_dbus_connection_signal_subscribe(sys, "org.bluez", "org.freedesktop.DBus.Properties", "PropertiesChanged", NULL,
			"org.bluez.Device1", G_DBUS_SIGNAL_FLAGS_NONE, on_bluez, NULL, NULL);
}

// ---- the next song ------------------------------------------------------------------------------

static char *next, *last;
static guint song_timer;

static gboolean show_song(gpointer _) {
	song_timer = 0;
	if (g_strcmp0(next, last)) {
		g_free(last);
		last = g_strdup(next);
		shell_popup("media", "audio-x-generic-symbolic", next);
	}
	return G_SOURCE_REMOVE;
}

static void on_player(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name,
	GVariant *params, gpointer _) {
	if (!g_variant_is_of_type(params, G_VARIANT_TYPE("(sa{sv}as)")))
		return;
	g_autoptr(GVariant) changed = g_variant_get_child_value(params, 1);
	g_autoptr(GVariant) meta = g_variant_lookup_value(changed, "Metadata", G_VARIANT_TYPE_VARDICT);
	const char *title = NULL, *status = NULL;
	if (!meta || !g_variant_lookup(meta, "xesam:title", "&s", &title) || !*title)
		return;
	if (g_variant_lookup(changed, "PlaybackStatus", "&s", &status) && strcmp(status, "Playing"))
		return;
	g_autofree const char **artists = NULL;
	g_variant_lookup(meta, "xesam:artist", "^a&s", &artists);
	g_free(next);
	next = artists && artists[0] && *artists[0] ? g_strdup_printf("%s, %s", title, artists[0]) : g_strdup(title);
	// Players often say it bit by bit.
	if (song_timer)
		g_source_remove(song_timer);
	song_timer = g_timeout_add(400, show_song, NULL);
}

void events_start(void) {
	g_bus_get(G_BUS_TYPE_SYSTEM, NULL, on_system, NULL);
	GDBusConnection *bus = g_application_get_dbus_connection(G_APPLICATION(dialogs_app));
	if (bus)
		g_dbus_connection_signal_subscribe(bus, NULL, "org.freedesktop.DBus.Properties", "PropertiesChanged",
			"/org/mpris/MediaPlayer2", "org.mpris.MediaPlayer2.Player", G_DBUS_SIGNAL_FLAGS_NONE, on_player, NULL, NULL);
}
