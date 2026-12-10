// 400mg (lnome-shell's quick settings → Caffeine): while it's on, the computer doesn't sleep at all,
// not even with the lid closed. lnome-shell writes the state to $XDG_RUNTIME_DIR/lnome/caffeine;
// this holds systemd-logind's lock while that says "400mg". Letting go of the lock is closing its
// file descriptor, so it also ends if this program does.
#include "dialogs.h"

#include <gio/gunixfdlist.h>
#include <string.h>
#include <unistd.h>

// logind doesn't let a plain "sleep" lock stop the lid, so that's named too.
#define WHAT "sleep:idle:handle-lid-switch:handle-suspend-key:handle-hibernate-key"

static char *path;
static int held = -1;
static gboolean asking;

static void check(void);

static gboolean wanted(void) {
	g_autofree char *text = NULL;
	return g_file_get_contents(path, &text, NULL, NULL) && !strcmp(g_strstrip(text), "400mg");
}

static void on_lock(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GUnixFDList) fds = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(src), &fds, res, &err);
	asking = FALSE;
	int i = -1;
	if (v)
		g_variant_get(v, "(h)", &i);
	if (fds && i >= 0)
		held = g_unix_fd_list_get(fds, i, &err);
	if (held < 0) {
		g_warning("400mg: %s", err ? err->message : "no lock");
		return;
	}
	check(); // it may have been turned off meanwhile
}

static void on_bus(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GDBusConnection) bus = g_bus_get_finish(res, &err);
	if (!bus) {
		g_warning("400mg: %s", err->message);
		asking = FALSE;
		return;
	}
	g_dbus_connection_call_with_unix_fd_list(bus, "org.freedesktop.login1", "/org/freedesktop/login1",
		"org.freedesktop.login1.Manager", "Inhibit", g_variant_new("(ssss)", WHAT, "lnome", "400mg is on", "block"),
		G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, on_lock, NULL);
}

static void check(void) {
	gboolean want = wanted();
	if (want && held < 0 && !asking) {
		asking = TRUE;
		g_bus_get(G_BUS_TYPE_SYSTEM, NULL, on_bus, NULL);
	} else if (!want && held >= 0) {
		close(held);
		held = -1;
	}
}

static void on_changed(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent event, gpointer _) {
	check();
}

void awake_start(void) {
	g_autofree char *dir = g_build_filename(g_get_user_runtime_dir(), "lnome", NULL);
	g_mkdir_with_parents(dir, 0700);
	path = g_build_filename(dir, "caffeine", NULL);
	g_autoptr(GFile) file = g_file_new_for_path(path);
	GFileMonitor *monitor = g_file_monitor_file(file, G_FILE_MONITOR_NONE, NULL, NULL); // kept for good
	if (monitor)
		g_signal_connect(monitor, "changed", G_CALLBACK(on_changed), NULL);
	check();
}
