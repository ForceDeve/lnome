// lnome-portal: lnome's backend for xdg-desktop-portal, the service sandboxed apps (Flatpak, Snap)
// and browsers ask for things outside their sandbox. D-Bus starts it on demand.
//   main.c     — the bus: interfaces, and requests that end with one answer
//   chooser.c  — FileChooser: Open, Save, Select Folder (FHI asks)
//   screen.c   — Screenshot and PickColor (niri does the work), Access (permission dialogs)
//   settings.c — Settings: dark style and accent from lnome's theme, GNOME's desktop settings
//   ui.c       — windows in lnome's theme
// Screen sharing, printing and the rest stay with the GNOME and GTK backends
// (resources/portals/*.portal says who does what).
#pragma once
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
} Request;

enum { RESPONSE_OK = 0, RESPONSE_CANCELLED = 1, RESPONSE_FAILED = 2 };

Request *request_new(GDBusMethodInvocation *inv, const char *handle);
Request *request_ref(Request *r);
void request_unref(Request *r);
// `results` (a{sv}, floating or NULL) goes to the app; ends the request's own reference.
void request_finish(Request *r, guint response, GVariant *results);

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
// Shows a request's window over the app's (`parent` as portals write it: "wayland:<handle>").
void ui_present(Request *r, GtkWidget *window, const char *parent, const char *app_id);
char *ui_app_name(const char *app_id); // "Firefox", or "An app"

typedef struct {
	const char *icon, *title, *subtitle, *body, *grant, *deny;
	GVariant *choices; // a(ssa(ss)s) or NULL
} Ask;
// A question with two buttons. `done(r, granted)` runs once; the request stays open after it.
void ui_ask(Request *r, const char *parent, const Ask *ask, void (*done)(Request *r, gboolean granted));
GVariant *ui_ask_choices(Request *r); // a(ss), what was picked
