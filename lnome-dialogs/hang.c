// "… is not responding": niri asks programs whether they're still there when they're used
// (src/unresponsive.rs) and runs this when one doesn't answer for 5 seconds. After the time from
// lnome Settings → Pop-ups: wait, or force it to quit. An answer in the meantime takes it away.
#include "dialogs.h"

#include <errno.h>
#include <gio/gdesktopappinfo.h>
#include <glib-unix.h>
#include <signal.h>
#include <string.h>
#include <sys/pidfd.h>
#include <unistd.h>

#define NIRI_SECONDS 5 // what niri has waited already

typedef struct {
	int pid, pidfd;
	guint timer, gone;
	char *name;
	GtkWidget *window; // NULL: not yet, or the user wants to wait
} Hang;

static GList *hangs;

static Hang *find(int pid) {
	for (GList *l = hangs; l; l = l->next)
		if (((Hang *)l->data)->pid == pid)
			return l->data;
	return NULL;
}

static void hide(Hang *h) {
	if (h->window)
		gtk_window_destroy(GTK_WINDOW(h->window));
	h->window = NULL;
}

static void end(Hang *h) {
	hangs = g_list_remove(hangs, h);
	hide(h);
	if (h->timer)
		g_source_remove(h->timer);
	if (h->gone)
		g_source_remove(h->gone);
	if (h->pidfd >= 0)
		close(h->pidfd);
	g_free(h->name);
	g_free(h);
}

// The program ended.
static gboolean on_gone(int fd, GIOCondition c, gpointer p) {
	Hang *h = p;
	h->gone = 0;
	end(h);
	return G_SOURCE_REMOVE;
}

static void on_wait(GtkWidget *w, Hang *h) {
	hide(h); // until it has answered, and then hangs again
}

static void on_quit(GtkWidget *w, Hang *h) {
	// Through the pidfd: never another program that got the same number since.
	if (h->pidfd < 0)
		g_message("demo: would quit %s", h->name);
	else if (pidfd_send_signal(h->pidfd, SIGKILL, NULL, 0))
		g_warning("cannot quit %s: %s", h->name, g_strerror(errno));
	end(h);
}

static gboolean on_close(GtkWindow *w, Hang *h) {
	hide(h);
	return TRUE;
}

static gboolean on_key(GtkEventControllerKey *c, guint keyval, guint code, GdkModifierType m, Hang *h) {
	if (keyval != GDK_KEY_Escape)
		return FALSE;
	hide(h);
	return TRUE;
}

static gboolean show(gpointer p) {
	Hang *h = p;
	h->timer = 0;
	if (h->pidfd >= 0 && !popup_setting_bool("not-responding", TRUE))
		return G_SOURCE_REMOVE;
	Card c = card_new("Not Responding");
	h->window = c.window;
	card_icon(&c, "dialog-warning-symbolic");
	g_autofree char *title = g_strdup_printf("%s isn't responding", h->name);
	card_label(&c, title, "title");
	card_label(&c, "You can give it more time, or force it to quit. Anything in it that isn't saved would be lost.", "body");
	GtkWidget *wait = card_button(&c, "Wait", NULL, G_CALLBACK(on_wait), h);
	card_button(&c, "Force Quit", "destructive-action", G_CALLBACK(on_quit), h);
	g_signal_connect(c.window, "close-request", G_CALLBACK(on_close), h);
	GtkEventController *keys = gtk_event_controller_key_new();
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), h);
	gtk_widget_add_controller(c.window, keys);
	card_present(&c, wait);
	return G_SOURCE_REMOVE;
}

static char *nice_name(const char *app_id, const char *title) {
	g_autofree char *file = g_strconcat(app_id, ".desktop", NULL);
	g_autoptr(GDesktopAppInfo) info = *app_id ? g_desktop_app_info_new(file) : NULL;
	if (info)
		return g_strdup(g_app_info_get_display_name(G_APP_INFO(info)));
	return g_strdup(*title ? title : *app_id ? app_id : "A program");
}

void hang_report(int pid, const char *app_id, const char *title) {
	if (pid <= 1 || pid == getpid() || find(pid) || !popup_setting_bool("not-responding", TRUE))
		return;
	int fd = pidfd_open(pid, 0);
	if (fd < 0)
		return; // it's over
	Hang *h = g_new0(Hang, 1);
	h->pid = pid;
	h->pidfd = fd;
	h->name = nice_name(app_id, title);
	h->gone = g_unix_fd_add(fd, G_IO_IN, on_gone, h);
	hangs = g_list_prepend(hangs, h);
	int after = popup_setting_int("not-responding-seconds", 10, NIRI_SECONDS, 120) - NIRI_SECONDS;
	h->timer = g_timeout_add_seconds(after, show, h);
}

void hang_over(int pid) {
	Hang *h = find(pid);
	if (h)
		end(h);
}

void hang_demo(void) {
	Hang *h = g_new0(Hang, 1);
	h->pidfd = -1;
	h->name = g_strdup("Example App");
	hangs = g_list_prepend(hangs, h);
	show(h);
}
