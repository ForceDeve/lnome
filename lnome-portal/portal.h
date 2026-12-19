// lnome-portal: lnome's backend for xdg-desktop-portal, the service sandboxed apps (Flatpak, Snap)
// and browsers ask for things outside their sandbox. D-Bus starts it on demand.
//   main.c     — the bus: interfaces, and requests that end with one answer
//   chooser.c  — FileChooser: Open, Save, Select Folder (FHI asks)
//   screen.c   — Screenshot and PickColor (niri does the work), Access (permission dialogs)
//   settings.c — Settings: dark style and accent from lnome's theme, GNOME's desktop settings
//   cast.c     — ScreenCast: which screen or window to share (niri makes the stream)
//   apps.c     — AppChooser, DynamicLauncher, Account, Wallpaper: questions about apps and you
//   session.c  — Inhibit, Background, Lockdown, Email: passed on to the rest of the desktop
//   notify.c   — Notification: passed on to lnome-notifyd
//   print.c    — Print
//   ui.c       — windows in lnome's theme
// Only passwords (Secret) are somebody else's: the keyring's (resources/portals/*.portal says who does
// what). org.gnome.Mutter.* and org.gnome.Shell.* below are names niri answers to.
#pragma once
#include <gio/gdesktopappinfo.h>
#include <gtk/gtk.h>

extern GDBusConnection *bus;

// ---- main.c ----

// A call from the portal. It is answered exactly once, by request_finish(): from a dialog, or when
// the app gives up (Request.Close). Asynchronous work holds its own reference.
typedef struct Request {
	GDBusMethodInvocation *inv;
	guint reg;         // the Request object on the bus
	GtkWindow *window; // closed when the request ends
	gboolean done;
	gpointer data;
	GDestroyNotify free_data;
	void (*cancel)(struct Request *r); // the app gave up (may be NULL)
	void (*answer)(struct Request *r, gboolean ok); // ui_dialog()'s buttons
	gboolean bare; // the app gets only the response, no results
} Request;

enum { RESPONSE_OK = 0, RESPONSE_CANCELLED = 1, RESPONSE_FAILED = 2 };

Request *request_new(GDBusMethodInvocation *inv, const char *handle);
GDBusInterfaceInfo *request_interface(void); // org.freedesktop.impl.portal.Request
Request *request_ref(Request *r);
void request_unref(Request *r);
// `results` (a{sv}, floating or NULL) goes to the app; ends the request's own reference.
void request_finish(Request *r, guint response, GVariant *results);

// Something an app has open for longer than one call. Ends when either side closes it.
typedef struct Session {
	char *path;
	guint reg;
	gpointer data;
	void (*closed)(struct Session *s); // frees `data`
} Session;
Session *session_new(const char *path, void (*closed)(Session *s));
Session *session_find(const char *path); // or NULL
void session_end(Session *s, gboolean tell); // `tell` the portal, when it wasn't the one to end it
void portal_emit(const char *iface, const char *signal, GVariant *args); // `iface` without the prefix

// ---- cast.c ----
void cast_call(const char *method, GVariant *params, GDBusMethodInvocation *inv);

// ---- apps.c ----
void appchooser_call(const char *method, GVariant *params, GDBusMethodInvocation *inv);
void launcher_call(const char *method, GVariant *params, GDBusMethodInvocation *inv);
void account_call(GVariant *params, GDBusMethodInvocation *inv);
void wallpaper_call(GVariant *params, GDBusMethodInvocation *inv);

// ---- session.c ----
gboolean inhibit_busy(void);
void inhibit_call(const char *method, GVariant *params, GDBusMethodInvocation *inv);
void background_call(const char *method, GVariant *params, GDBusMethodInvocation *inv);
void email_call(GVariant *params, GDBusMethodInvocation *inv);
GVariant *lockdown_get(const char *prop);
void lockdown_set(const char *prop, gboolean on);
void lockdown_start(void);

// ---- notify.c ----
gboolean notify_busy(void);
void notify_call(const char *method, GVariant *params, GDBusMethodInvocation *inv);

// ---- print.c ----
gboolean print_busy(void); // remembers something for an app; the same for the next two
void print_call(const char *method, GVariant *params, GDBusMethodInvocation *inv);

// ---- chooser.c ----
void chooser_call(const char *method, GVariant *params, GDBusMethodInvocation *inv);

// ---- screen.c ----
void screen_call(const char *method, GVariant *params, GDBusMethodInvocation *inv);
void access_call(GVariant *params, GDBusMethodInvocation *inv);

// ---- settings.c ----
void settings_start(void);
void settings_call(const char *method, GVariant *params, GDBusMethodInvocation *inv);

// ---- ui.c ----
gboolean ui_ready(void); // starts GTK the first time; FALSE without a display
gboolean ui_started(void); // has it?
// Shows a request's window over the app's (`parent` as portals write it: "wayland:<handle>").
void ui_present(Request *r, GtkWidget *window, const char *parent, const char *app_id);
char *ui_app_name(const char *app_id); // "Firefox", or "An app"
GDesktopAppInfo *ui_app_info(const char *app_id); // or NULL; `app_id` with or without ".desktop"

// A window with a title, room for widgets (returned: a vertical box), Cancel and `ok_label`.
// Cancel ends the request; OK runs `answer(r, TRUE)`. Show it with ui_dialog_show().
GtkWidget *ui_dialog(Request *r, const char *icon, const char *title, const char *body, const char *ok_label,
	void (*answer)(Request *r, gboolean ok), GtkWidget **ok);
void ui_dialog_show(Request *r, const char *parent);
void ui_add_text(GtkWidget *box, const char *text, const char *class);
// A list to pick from, in a box that scrolls.
GtkWidget *ui_list(GtkWidget *box, int height);
// A row for it: icon (either), name, small text (NULL: none).
GtkWidget *ui_list_row(GtkWidget *list, GIcon *icon, const char *icon_name, const char *name, const char *detail);

typedef struct {
	const char *icon, *title, *subtitle, *body, *grant, *deny;
	GVariant *choices; // a(ssa(ss)s) or NULL
} Ask;
// A question with two buttons. `done(r, granted)` runs once; the request stays open after it.
void ui_ask(Request *r, const char *parent, const Ask *ask, void (*done)(Request *r, gboolean granted));
GVariant *ui_ask_choices(Request *r); // a(ss), what was picked
