// lnome-settings: the settings model.
//
// Every option lnome has is one row in the table in settings.c (group, key, type, default,
// range, label). The table drives both the settings window and what gets applied, so adding a
// feature means adding a row and, if the compositor needs it, a line in the KDL generator.
//
// Storage: ~/.config/lnome/settings.ini (GKeyFile). Who reads it:
//   - niri, through ~/.config/lnome/settings.kdl, generated from it (config.kdl includes that
//     file at its end, so these values win; niri live-reloads it);
//   - lnome-shell (dock, top bar), which watches the .ini;
//   - swayidle, started as `lnome-settings --run-idle`, which turns [idle] and [power]
//     into its arguments (idle.c);
//   - lnome-dialogs: [power] low-battery, auto-saver; [popups] usb…, not-responding…, keyring.
#pragma once

#include <glib.h>

typedef enum {
	OPT_BOOL,
	OPT_INT,
	OPT_DOUBLE,
	OPT_COLOR,  // "#rrggbb" or "#rrggbbaa"
	OPT_CHOICE, // one of `choices`
	OPT_SCALE,  // a whole number on a slider: from slow to fast, or with a `unit`
	OPT_TIME,   // "HH:MM"
} OptType;

typedef struct {
	const char *group;
	const char *key;
	OptType type;
	const char *def; // default, as text
	double min, max, step;
	const char *label;
	const char *subtitle; // may be NULL
	const char *unit;     // shown after numbers, may be NULL
	const char *section;  // heading of the box it's shown in
	// "group.key" of a bool that must be on for this row to be usable. Or a rule on choices:
	// "group.key=a,b" / "group.key!=a,b" (is / isn't one of those), joined with & (and) and | (or,
	// weaker than &); the row is shown only while the rule holds.
	const char *depends;
	// OPT_CHOICE: "id=Label|id=Label|…". A label with a '%' is a strftime format, shown
	// formatted with the current time (date formats show today's date).
	const char *choices;
} Option;

// OPT_CHOICE: the ids and labels (g_strfreev both).
void settings_choices(const Option *o, char ***ids, char ***labels);

// Every option: lnome's own, then the packages' (pages.c).
size_t settings_count(void);
const Option *settings_option(size_t i);
void settings_add_option(const Option *o); // lives as long as the program

// "ro,us,gb+pl" made of nothing but xkb names; NULL if it isn't.
char *settings_layouts(GKeyFile *kf);

// Page of each group in the window.
typedef struct {
	const char *group;
	const char *title;
	const char *icon;
} Page;

extern const Page PAGES[];
extern const size_t N_PAGES;

const Option *settings_find(const char *group, const char *key);

// The loaded values (defaults filled in).
GKeyFile *settings_load(void);
void settings_fill(GKeyFile *kf); // the defaults of options added since
gboolean settings_get_bool(GKeyFile *kf, const char *group, const char *key);
int settings_get_int(GKeyFile *kf, const char *group, const char *key);
double settings_get_double(GKeyFile *kf, const char *group, const char *key);
char *settings_get_string(GKeyFile *kf, const char *group, const char *key);

// The look (theme and wallpaper) there is for the day and the one for the night: one is in use, where
// everything reads it; the other waits in the group [look day] or [look night].
const char *settings_look(GKeyFile *kf); // "day" or "night"
gboolean settings_look_set(GKeyFile *kf, const char *look); // FALSE: it's that one already

// The whole settings.ini, as text.
char *settings_data(GKeyFile *kf);
gboolean settings_save_ini(GKeyFile *kf, GError **err);
// Writes what would be settings.kdl to a file next to it, for trying out: its path. NULL: an error, or
// settings.kdl is like that already.
char *settings_try_kdl(GKeyFile *kf, GError **err);

// Writes settings.ini and settings.kdl. Returns FALSE and sets *err on failure.
gboolean settings_save(GKeyFile *kf, GError **err);
gboolean settings_write_kdl(GKeyFile *kf, GError **err);
// FHI uses theme `id` (file `theme_path`, NULL for the built-in look): its settings.ini [fhi] gets
// the theme's keys, as FHI's own theme menu writes them. TRUE (nothing done) without FHI.
gboolean settings_sync_fhi(const char *id, const char *theme_path, GError **err);
// Theme `theme_id` for other GTK apps (and Chromium browsers in GTK mode): apptheme.c. `on` FALSE
// empties lnome.css (the import in gtk.css stays, harmless).
gboolean apps_theme_sync(const char *theme_id, gboolean on, GError **err);
char *settings_generate_kdl(GKeyFile *kf);

char *settings_dir(void);

// ---- shortcuts.c ----
void shortcuts_kdl(GKeyFile *kf, GString *out); // lines for niri's binds section

// ---- pages.c ----
void pages_load(void); // finds the packages' pages; before settings_load
// What each has for niri's config: a file of its own, that settings.kdl includes.
void pages_kdl(GKeyFile *kf, void (*each)(const char *name, const char *kdl, gpointer data), gpointer data);

// ---- extras.c ----
// What packages add to lists of lnome's own (extras.h), and a scene's own settings.
void extras_load(void);                       // before settings_load
char *extras_choices(const Option *o);        // all the choices, or NULL: no such list
void extras_effect_kdl(GKeyFile *kf, GString *out); // into niri's animations section

// ---- idle.c ----
// [idle] and [power] → swayidle's argv (NULL-terminated, g_strfreev it).
char **idle_argv(GKeyFile *kf);
int idle_run(void); // becomes swayidle (in place of the session's running one); returns on failure
long backlight(const char *file);
void idle_dim(void);
void idle_undim(void);
void idle_suspend(void);
