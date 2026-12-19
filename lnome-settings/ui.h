// lnome-settings: what the pages in their own files share with main.c and each other.
#pragma once

#include <gtk/gtk.h>

// main.c
GtkWindow *ui_window(void);
void spawn_detached(const char *const *argv);
// A row: title (+ subtitle, may be NULL) on the left, `control` (may be NULL) on the right. The
// sidebar's search finds it by its texts.
GtkWidget *make_row(const char *title, const char *subtitle, GtkWidget *control);
GtkWidget *new_list(void);
GtkWidget *add_heading(GtkWidget *page, const char *text);
// A scrollable page; *column is where its headings and lists go.
GtkWidget *new_page(GtkWidget **column);

// The rows of a group of the options table, under their headings; and one of them, once added.
void options_into(GtkWidget *column, const char *group);
GtkWidget *option_row_of(const char *group, const char *key);
// A setting that isn't in the options table (g_free it; NULL: not set). Setting it saves and applies;
// NULL removes it.
char *ui_get(const char *group, const char *key);
void ui_set(const char *group, const char *key, const char *value);

// wpcost.c: the Wallpaper page's "What it costs" box
void wallpaper_cost(GtkWidget *column);

// displays.c
GtkWidget *displays_page(void);

// wifi.c, bluetooth.c
GtkWidget *wifi_page(void);
GtkWidget *bluetooth_page(void);

// sound.c
GtkWidget *sound_page(void);
void sound_set_loud(gboolean loud); // the volume slider goes past 100 %
GtkWidget *new_slider(double min, double max, double step);

// keyboard.c
GtkWidget *keyboard_page(void);

// widgets.c: a row whose texts change; the search doesn't find it.
typedef struct {
	GtkWidget *row, *box, *icon, *title, *subtitle;
} LiveRow;

LiveRow live_row(const char *icon);
void live_row_text(LiveRow *r, const char *title, const char *subtitle);
GtkWidget *live_row_add(LiveRow *r, GtkWidget *w); // at its right end; returns `w`

// A small window over the main one; Escape closes it. Put things in column, then present it.
typedef struct {
	GtkWidget *window, *column, *buttons;
} Dialog;

Dialog dialog_new(const char *title, const char *text);
GtkWidget *dialog_field(Dialog *d, const char *label, GtkWidget *control); // returns the line
GtkWidget *dialog_button(Dialog *d, const char *label, const char *css_class, GCallback cb, gpointer data); // no cb: closes

// desktop-widgets.c
GtkWidget *widgets_page(void);

// power.c
GtkWidget *power_page(void);

// helpers.c
// A call on the system bus; it may ask for the password (polkit). `cb` (may be NULL) gets the answer,
// or NULL and what went wrong. Without a cb, problems are shown.
typedef void (*Reply)(GVariant *answer, const char *error, gpointer data);
void bus_call(const char *name, const char *path, const char *iface, const char *method, GVariant *args, Reply cb, gpointer data);
void bus_properties(const char *name, const char *path, const char *iface, Reply cb, gpointer data); // answer: a{sv}
void tell(const char *title, const char *text); // a problem, in a small window
// Asks first; `yes` runs if the button named `button` is pressed. data is g_free'd afterwards.
void confirm(const char *title, const char *text, const char *button, GCallback yes, gpointer data);
void clear_list(GtkWidget *list);
GtkWidget *add_note(GtkWidget *column, const char *text);
GtkWidget *link_button(const char *label, const char *page); // goes to another page
// A switch for a bool in GSettings; NULL if this computer doesn't know the key.
GtkWidget *gsettings_row(const char *schema, const char *key, const char *title, const char *subtitle);
gboolean gsettings_has(const char *schema, const char *key);
// A command's output, waiting for it (NULL: it failed).
char *command_output(const char *const *argv);
void show_page(const char *page); // main.c

// The pages in files of their own.
GtkWidget *apps_page(void);
GtkWidget *default_apps_page(void);
GtkWidget *startup_page(void);
GtkWidget *notifications_page(void);
GtkWidget *shortcuts_page(void);
void shortcuts_show(void); // the settings changed
void keyboard_show(void);
GtkWidget *network_page(void);
GtkWidget *about_page(void);
GtkWidget *datetime_page(void);
GtkWidget *region_page(void);
GtkWidget *users_page(void);
GtkWidget *privacy_page(void);
GtkWidget *access_page(void);
void access_start(void); // at login
void mouse_extras(GtkWidget *column);

// pages.c: packages' pages (page.h), for as long as they're installed. `changed`: they just did.
void pages_watch(void (*changed)(void));
void pages_into(GtkStack *stack); // there's a window now
// main.c: a page that is made the first time it's shown; returns its place in the stack.
GtkWidget *page_later(GtkWidget *(*make)(void), const char *name, const char *title);
// For the search: has every page been made? If not, they are soon, and then `done` is called.
gboolean pages_make_all(void (*done)(void));

// sidebar.c: the list of pages, grouped, with a search box over it.
typedef struct {
	const char *category; // the group it's in; "System/Time & Language" is one in another
	const char *page;     // its name in the stack
	const char *icon;
	const char *keywords; // more words the search finds the page by
} SidebarPage;

void sidebar_set_window(GtkWindow *window); // the window it was in is gone
GtkWidget *sidebar_new(GtkWindow *window, GtkStack *stack, const SidebarPage *pages, size_t n);
// One more, at the end of its category; its page is in the stack.
void sidebar_add(const SidebarPage *page);
void sidebar_show(const char *page, gboolean show);
// make_row tells the search about each row.
void sidebar_index_row(GtkWidget *row, const char *title, const char *subtitle);
// For a row that doesn't live as long as the app: the search leaves it out.
void sidebar_forget_row(GtkWidget *row);
