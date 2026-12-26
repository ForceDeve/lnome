// lnome-settings: what runs without a window, for when nobody's at the computer. swayidle does the
// waiting; `lnome-settings --run-idle` becomes it, with the times from settings.ini, and it runs:
//   lnome-settings --dim / --undim   the laptop's screen darker, and back
//   lnome-settings --idle-suspend    suspend, unless something asks not to
#define _GNU_SOURCE
#include "settings.h"

#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#define DIM_PERCENT 30

// In the runtime directory, so it's per session and gone after it.
static char *runtime_file(const char *name) {
	g_autofree char *dir = g_build_filename(g_get_user_runtime_dir(), "lnome", NULL);
	g_mkdir_with_parents(dir, 0700);
	return g_build_filename(dir, name, NULL);
}

// ---- dimming --------------------------------------------------------------------------------

static long read_number(const char *path) {
	g_autofree char *text = NULL;
	return g_file_get_contents(path, &text, NULL, NULL) ? strtol(text, NULL, 10) : -1;
}

// The backlight of the panel that's lit, a folder in sysfs (resources/lnome-brightness); NULL when
// there's none.
static char *backlight_dir(void) {
	const char *argv[] = {"lnome-brightness", "path", NULL};
	char *out = NULL;
	int status = 0;
	if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
			&out, NULL, &status, NULL) || status || !*g_strchomp(out))
		g_clear_pointer(&out, g_free);
	return out;
}

// One of its numbers. "max_brightness" is what counts as 100 %: the panel's real top, where the system
// knows it's below the driver's (as in resources/lnome-brightness). -1 when there's none.
long backlight(const char *file) {
	g_autofree char *dir = backlight_dir();
	if (!dir)
		return -1;
	g_autofree char *path = g_build_filename(dir, file, NULL), *name = g_path_get_basename(dir);
	long n = read_number(path);
	if (!strcmp(file, "max_brightness")) {
		g_autofree char *limit = g_build_filename("/run/backlight-max", name, NULL);
		long top = read_number(limit);
		if (top > 0 && top < n)
			return top;
	}
	return n;
}

static void set_backlight(long value) {
	g_autofree char *n = g_strdup_printf("%ld", value);
	const char *argv[] = {"lnome-brightness", "set", n, NULL};
	g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
}

void idle_dim(void) {
	g_autofree char *file = runtime_file("undimmed-brightness");
	long now = backlight("brightness"), max = backlight("max_brightness"), dim = max * DIM_PERCENT / 100;
	if (max <= 0 || now <= dim || g_file_test(file, G_FILE_TEST_EXISTS))
		return;
	g_autofree char *text = g_strdup_printf("%ld\n", now);
	if (g_file_set_contents(file, text, -1, NULL))
		set_backlight(dim);
}

void idle_undim(void) {
	g_autofree char *file = runtime_file("undimmed-brightness");
	long was = read_number(file);
	if (was > 0)
		set_backlight(was);
	unlink(file);
}

// ---- suspending -----------------------------------------------------------------------------

void idle_suspend(void) {
	// Apps that asked the session not to suspend (org.gnome.SessionManager, lnome-dialogs).
	g_autoptr(GDBusConnection) session = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	g_autoptr(GVariant) busy = session ? g_dbus_connection_call_sync(session, "org.gnome.SessionManager",
		"/org/gnome/SessionManager", "org.gnome.SessionManager", "IsInhibited", g_variant_new("(u)", 4),
		G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, NULL, NULL) : NULL;
	gboolean inhibited = FALSE;
	if (busy)
		g_variant_get(busy, "(b)", &inhibited);

	// And programs that asked the system (systemd-inhibit).
	g_autoptr(GDBusConnection) sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
	if (inhibited || !sys)
		return;
	g_autoptr(GVariant) block = g_dbus_connection_call_sync(sys, "org.freedesktop.login1", "/org/freedesktop/login1",
		"org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", "org.freedesktop.login1.Manager", "BlockInhibited"),
		G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
	if (block) {
		g_autoptr(GVariant) v = NULL;
		g_variant_get(block, "(v)", &v);
		g_auto(GStrv) what = g_strsplit(g_variant_get_string(v, NULL), ":", -1);
		if (g_strv_contains((const char *const *)what, "idle") || g_strv_contains((const char *const *)what, "sleep"))
			return;
	}
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) done = g_dbus_connection_call_sync(sys, "org.freedesktop.login1", "/org/freedesktop/login1",
		"org.freedesktop.login1.Manager", "Suspend", g_variant_new("(b)", FALSE), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
	if (!done)
		g_printerr("lnome-settings: cannot suspend: %s\n", err->message);
}

// ---- swayidle -------------------------------------------------------------------------------

static gboolean on_battery(void) {
	g_autoptr(GDir) dir = g_dir_open("/sys/class/power_supply", 0, NULL);
	const char *name;
	gboolean charger = FALSE;
	while (dir && (name = g_dir_read_name(dir))) {
		g_autofree char *type = g_build_filename("/sys/class/power_supply", name, "type", NULL);
		g_autofree char *online = g_build_filename("/sys/class/power_supply", name, "online", NULL);
		g_autofree char *text = NULL;
		if (!g_file_get_contents(type, &text, NULL, NULL) || strcmp(g_strstrip(text), "Mains"))
			continue;
		charger = TRUE;
		if (read_number(online) == 1)
			return FALSE;
	}
	return charger; // a computer that has none is always plugged in
}

// [idle] and [power] → swayidle's arguments.
char **idle_argv(GKeyFile *kf) {
	GPtrArray *a = g_ptr_array_new();
	g_ptr_array_add(a, g_strdup("swayidle"));
	g_ptr_array_add(a, g_strdup("-w"));
	int lock = settings_get_int(kf, "idle", "lock-after") * 60;
	int off = settings_get_int(kf, "idle", "screen-off-after") * 60;
	// lnome-dialogs runs this again when the charger comes or goes.
	int suspend = settings_get_int(kf, "power", on_battery() ? "suspend-battery" : "suspend-plugged") * 60;
	// Caffeine (lnome-shell's quick settings): a flag file that ends with the session; while it's
	// there, nothing happens by itself (what's in the file doesn't matter here). lnome-shell runs this again when it changes.
	g_autofree char *caffeine = runtime_file("caffeine");
	if (g_file_test(caffeine, G_FILE_TEST_EXISTS))
		lock = off = suspend = 0;

	// Dimmed some time before whatever comes first.
	int first = 0;
	for (int i = 0, t[] = {lock, off, suspend}; i < 3; i++)
		if (t[i] > 0 && (!first || t[i] < first))
			first = t[i];
	if (first && settings_get_bool(kf, "power", "dim")) {
		g_ptr_array_add(a, g_strdup("timeout"));
		g_ptr_array_add(a, g_strdup_printf("%d", first * 4 / 5));
		g_ptr_array_add(a, g_strdup("lnome-settings --dim"));
		g_ptr_array_add(a, g_strdup("resume"));
		g_ptr_array_add(a, g_strdup("lnome-settings --undim"));
	}
	if (lock > 0) {
		g_ptr_array_add(a, g_strdup("timeout"));
		g_ptr_array_add(a, g_strdup_printf("%d", lock));
		g_ptr_array_add(a, g_strdup("lnome-lock"));
	}
	if (off > 0) {
		g_ptr_array_add(a, g_strdup("timeout"));
		g_ptr_array_add(a, g_strdup_printf("%d", off));
		g_ptr_array_add(a, g_strdup("niri msg action power-off-monitors"));
		// Screens come back on by themselves at the next input.
	}
	if (suspend > 0) {
		g_ptr_array_add(a, g_strdup("timeout"));
		g_ptr_array_add(a, g_strdup_printf("%d", suspend));
		g_ptr_array_add(a, g_strdup("lnome-settings --idle-suspend"));
	}
	if (settings_get_bool(kf, "idle", "lock-before-suspend")) {
		g_ptr_array_add(a, g_strdup("before-sleep"));
		g_ptr_array_add(a, g_strdup("lnome-lock"));
	}
	g_ptr_array_add(a, NULL);
	return (char **)g_ptr_array_free(a, FALSE);
}

static gboolean is_swayidle(pid_t pid) {
	g_autofree char *path = g_strdup_printf("/proc/%d/comm", (int)pid);
	g_autofree char *comm = NULL;
	return g_file_get_contents(path, &comm, NULL, NULL) && !strcmp(g_strstrip(comm), "swayidle");
}

// swayidle reads its times only when it starts, so the session's running one goes first (by its
// pid, kept in a file: another session's is left alone).
int idle_run(void) {
	g_autofree char *lock_path = runtime_file("swayidle.lock");
	g_autofree char *pid_path = runtime_file("swayidle.pid");
	int lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600); // let go of by exec
	if (lock >= 0)
		flock(lock, LOCK_EX);
	pid_t old = (pid_t)read_number(pid_path);
	if (old > 0 && is_swayidle(old)) {
		kill(old, SIGTERM); // it runs what's to run on activity first, and waits for it
		for (int i = 0; i < 100 && is_swayidle(old); i++)
			g_usleep(20000);
	}
	idle_undim(); // in case it couldn't

	g_autofree char *pid = g_strdup_printf("%d\n", (int)getpid());
	g_file_set_contents(pid_path, pid, -1, NULL);
	g_autoptr(GKeyFile) kf = settings_load();
	g_auto(GStrv) args = idle_argv(kf);
	execvp(args[0], args);
	g_printerr("lnome-settings: cannot run swayidle: %s\n", g_strerror(errno));
	return 1;
}
