// lnome-dialogs: the session's system dialogs, in one small GTK4 service started at login.
//   polkit.c  — the polkit authentication agent ("Authentication Required" for admin actions)
//   session.c — org.gnome.SessionManager (apps' logout inhibitors) and the Log Out / Restart /
//               Power Off dialog with its 60 s countdown
//   battery.c — the low battery warning
//   awake.c   — no sleep at all while 400mg is on
//   usb.c     — USB sticks: mounted, and a notification with Open and Eject
//   keyring.c — the keyring's password prompts (only if built with gcr)
//   hang.c    — "… isn't responding"
//   events.c  — Bluetooth and media, for lnome-shell's small pop-ups
//   nmagent.c — NetworkManager's secret agent: Wi-Fi, work/school, mobile and VPN passwords
//   reopen.c  — after the screen didn't come back from sleep: reopen the apps that were open
//   popups.c  — lnome Settings → Pop-ups, lnome-shell's small pop-up, notifications
//   ask.c     — the card that asks for a password
//   ui.c      — the shared dialog card (lnome-common/dialog-style.h)
#pragma once
#include <gtk/gtk.h>

extern GtkApplication *dialogs_app;

// ---- ui.c ----
typedef struct {
	GtkWidget *window, *box, *buttons;
} Card;

void ui_init(void);
Card card_new(const char *title);
GtkWidget *card_icon(Card *c, const char *icon_name);
GtkWidget *card_label(Card *c, const char *text, const char *css_class);
GtkWidget *card_avatar(const char *user, int size);
GtkWidget *card_button(Card *c, const char *label, const char *css_class, GCallback cb, gpointer data);
void card_present(Card *c, GtkWidget *focus);
char *user_real_name(const char *user);

// ---- polkit.c ----
void polkit_agent_start(void);
void polkit_demo(void);

// ---- awake.c ----
void awake_start(void);

// ---- battery.c ----
void battery_start(void);

// ---- popups.c ----
// [popups] in settings.ini.
gboolean popup_setting_bool(const char *key, gboolean def);
int popup_setting_int(const char *key, int def, int min, int max);
char *popup_setting(const char *key, const char *def);
// lnome-shell's small pop-up (its osd.rs has the kinds).
void shell_popup(const char *kind, const char *icon, const char *text);
typedef void (*NoteAction)(const char *key, gpointer data);
// 0 if it couldn't be shown. `destroy` is called in any case.
guint32 note_send(const char *app, const char *icon, const char *title, const char *body, const char *const *actions,
	NoteAction action, gpointer data, GDestroyNotify destroy);
void note_close(guint32 id);

// ---- ask.c ----
typedef struct Ask Ask;
typedef struct {
	const char *icon, *title, *message, *warning;
	const char *choice, *ok, *cancel; // labels
	gboolean choice_on, password, new_password;
	// A user name above the password (work or school Wi-Fi): its label, what's there already, and
	// where the answer goes (g_free it) when OK is pressed.
	const char *user_label, *user;
	char **user_out;
} AskSpec;
// `password` is gone after the call.
typedef void (*AskDone)(gboolean ok, const char *password, gboolean choice, gpointer data);
Ask *ask_show(const AskSpec *spec, AskDone done, gpointer data);
void ask_cancel(Ask *a); // without calling `done`
void ask_demo(void);

// ---- reopen.c ----
void reopen_start(void);

// ---- nmagent.c ----
void nm_agent_start(void);
void nm_agent_demo(void);

// ---- hang.c, usb.c, keyring.c, events.c ----
void hang_report(int pid, const char *app_id, const char *title);
void hang_over(int pid);
void hang_demo(void);
void usb_start(void);
void keyring_start(void);
void events_start(void);

// ---- session.c ----
typedef enum { END_LOGOUT, END_RESTART, END_POWEROFF } EndKind;
void session_manager_start(void);
void end_session_show(EndKind kind, gboolean demo);
