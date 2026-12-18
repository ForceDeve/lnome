// After the screen didn't come back from sleep: niri wrote down what was open before sleeping
// (~/.local/state/lnome/session-apps), gave up, and the session ended (niri's
// utils/wake_guard.rs). At the next login this offers to open those apps again.
#include "dialogs.h"

#include <gio/gdesktopappinfo.h>
#include <glib/gstdio.h>
#include <string.h>

#define RECENT_S (30 * 60) // an older failure isn't offered any more

static char *state_file(const char *name) {
	return g_build_filename(g_get_user_state_dir(), "lnome", name, NULL);
}

// The app for an app id: its .desktop file by name, or by what a search finds, or by the program
// that was running.
static GAppInfo *find_app(const char *app_id, const char *exe) {
	g_autofree char *id = g_strdup_printf("%s.desktop", app_id);
	GDesktopAppInfo *a = g_desktop_app_info_new(id);
	if (!a) {
		g_autofree char *lower = g_ascii_strdown(id, -1);
		a = g_desktop_app_info_new(lower);
	}
	if (!a) {
		char ***found = g_desktop_app_info_search(app_id);
		if (found && found[0] && found[0][0])
			a = g_desktop_app_info_new(found[0][0]);
		for (char ***f = found; f && *f; f++)
			g_strfreev(*f);
		g_free(found);
	}
	if (a)
		return G_APP_INFO(a);
	if (!exe || !*exe)
		return NULL;
	g_autofree char *base = g_path_get_basename(exe);
	GList *all = g_app_info_get_all();
	GAppInfo *match = NULL;
	for (GList *l = all; l && !match; l = l->next) {
		const char *e = g_app_info_get_executable(l->data);
		g_autofree char *eb = e ? g_path_get_basename(e) : NULL;
		if (eb && !strcmp(eb, base) && g_app_info_should_show(l->data))
			match = g_object_ref(l->data);
	}
	g_list_free_full(all, g_object_unref);
	return match;
}

static void reopen(const char *key, gpointer data) {
	if (strcmp(key, "reopen"))
		return;
	g_autofree char *path = state_file("session-apps");
	g_autofree char *text = NULL;
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return;
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	g_autoptr(GHashTable) done = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (char **l = lines; *l; l++) {
		g_auto(GStrv) f = g_strsplit(*l, "\t", 2);
		if (!f[0] || !*f[0] || g_str_has_prefix(f[0], "dev.lnome."))
			continue;
		g_autoptr(GAppInfo) app = find_app(f[0], f[1]);
		if (!app || !g_hash_table_add(done, g_strdup(g_app_info_get_id(app) ? g_app_info_get_id(app) : f[0])))
			continue;
		if (g_getenv("LNOME_REOPEN_DRY_RUN")) { // what it would open, for testing
			g_message("%s -> %s", f[0], g_app_info_get_id(app));
			continue;
		}
		g_autoptr(GError) err = NULL;
		if (!g_app_info_launch(app, NULL, NULL, &err))
			g_warning("reopen %s: %s", f[0], err->message);
	}
}

static gboolean offer(gpointer _) {
	g_autofree char *failed = state_file("wake-failed");
	g_autofree char *text = NULL;
	if (!g_file_get_contents(failed, &text, NULL, NULL))
		return G_SOURCE_REMOVE;
	g_unlink(failed); // offered once
	gint64 when = g_ascii_strtoll(text, NULL, 10);
	if (g_get_real_time() / G_USEC_PER_SEC - when > RECENT_S)
		return G_SOURCE_REMOVE;
	if (g_getenv("LNOME_REOPEN_DRY_RUN")) {
		reopen("reopen", NULL);
		return G_SOURCE_REMOVE;
	}
	static const char *const actions[] = {"reopen", "Reopen apps", NULL};
	note_send("lnome", "view-refresh-symbolic", "The screen didn't come back after sleep",
		"lnome restarted to fix it. Reopen the apps you had open?", actions, reopen, NULL, NULL);
	return G_SOURCE_REMOVE;
}

void reopen_start(void) {
	// The notification service starts with the session too: give it a moment.
	g_timeout_add_seconds(4, offer, NULL);
}
