// lnome-settings: the Keyboard Shortcuts page.
//
// What can be done with the keyboard is read from the binds section of config.kdl, one shortcut a
// line. Changed ones are [shortcuts] in settings.ini: the action's id = its keys, comma separated
// (nothing: none). One's own are [custom-shortcuts]: a number = keys, name and command, with tabs
// between. shortcuts_kdl makes them niri's, in settings.kdl, over config.kdl's.
#include "settings.h"
#include "ui.h"

#include <string.h>

#define CUSTOM "custom-shortcuts"
#define MAX_CUSTOM 100

typedef struct {
	char *id, *action, *props, *label;
	const char *category;
	GPtrArray *keys; // char*, as config.kdl has them
	GtkWidget *text, *reset;
} Bind;

static struct {
	GPtrArray *binds; // Bind*
	GtkWidget *custom;
} k;

static const char *const CATEGORIES[] = {"Apps and lnome", "Windows", "Workspaces", "Monitors", "Tiled windows", "Screenshots and recording",
	"Sound, music and brightness", "Keyboard", "Other", NULL};

// How an action starts → its category (index above) and, if it needs a better one, its name.
static const struct {
	const char *action;
	int category;
	const char *label;
} NAMES[] = {
	{"spawn \"lnome-shell\" \"--toggle-apps\"", 0, "Show all apps"}, {"spawn \"FHI\"", 0, "Open FHI (terminal and files)"},
	{"spawn \"lnome-lock\"", 0, "Lock the screen"}, {"show-hotkey-overlay", 0, "Show the most important shortcuts"},
	{"quit", 0, "Log out"}, {"power-off-monitors", 0, "Turn the screens off"}, {"spawn-sh \"pkill orca", 0, "Screen reader on or off"},
	{"spawn \"lnome-shell\" \"--toggle-tiling\"", 4, "Tiling on or off"}, {"spawn \"lnome-recorder\"", 5, "Start or stop a recording"},
	{"toggle-overview", 2, "Overview: all windows and workspaces"},
	{"close-window", 1, "Close"}, {"minimize-window", 1, "Minimise"}, {"fullscreen-window", 1, "Full screen"},
	{"maximize-window-to-edges", 1, "Maximise to the screen's edges"}, {"maximize-column", 1, "Maximise"},
	{"toggle-window-floating", 1, "Float or tile"}, {"switch-focus-between-floating", 1, "Go between floating and tiled windows"},
	{"set-window-height \"-10%\"", 1, "Shorter"}, {"set-window-height \"+10%\"", 1, "Taller"},
	{"set-column-width \"-10%\"", 1, "Narrower"}, {"set-column-width \"+10%\"", 1, "Wider"},
	{"reset-window-height", 1, NULL}, {"focus-window", 1, NULL}, {"move-window", 1, NULL},
	{"focus-column", 1, NULL}, {"move-column-to-workspace", 2, "Move to workspace"}, {"move-column-to-monitor", 3, "Move to monitor"},
	{"move-column", 1, NULL}, {"focus-workspace", 2, "Go to workspace"}, {"move-workspace", 2, NULL}, {"focus-monitor", 3, "Go to monitor"},
	{"screenshot-screen", 5, "Screenshot of the screen"}, {"screenshot-window", 5, "Screenshot of the window"},
	{"screenshot", 5, "Screenshot or recording"},
	{"spawn \"lnome-sound\" \"volume\" \"0.1+\"", 6, "Louder"}, {"spawn \"lnome-sound\" \"volume\" \"0.1-\"", 6, "Quieter"},
	{"spawn \"lnome-sound\" \"mute\"", 6, "Sound on or off"}, {"spawn \"lnome-sound\" \"mic\"", 6, "Microphone on or off"},
	// What lnome's config had before lnome-sound.
	{"spawn-sh \"wpctl set-volume @DEFAULT_AUDIO_SINK@ 0.1+", 6, "Louder"}, {"spawn-sh \"wpctl set-volume @DEFAULT_AUDIO_SINK@ 0.1-", 6, "Quieter"},
	{"spawn-sh \"wpctl set-mute @DEFAULT_AUDIO_SINK@", 6, "Sound on or off"}, {"spawn-sh \"wpctl set-mute @DEFAULT_AUDIO_SOURCE@", 6, "Microphone on or off"},
	{"spawn-sh \"playerctl play-pause", 6, "Play or pause"}, {"spawn-sh \"playerctl stop", 6, "Stop the music"},
	{"spawn-sh \"playerctl previous", 6, "Previous song"}, {"spawn-sh \"playerctl next", 6, "Next song"},
	{"spawn \"lnome-brightness\" \"up\"", 6, "Brighter"}, {"spawn \"lnome-brightness\" \"down\"", 6, "Darker"},
	// What it had before lnome-brightness.
	{"spawn \"brightnessctl\" \"--class=backlight\" \"set\" \"+10%\"", 6, "Brighter"},
	{"spawn \"brightnessctl\" \"--class=backlight\" \"set\" \"10%-\"", 6, "Darker"},
	{"switch-layout \"next\"", 7, "Next keyboard layout"}, {"switch-layout \"prev\"", 7, "Previous keyboard layout"},
	{"toggle-keyboard-shortcuts-inhibit", 7, "Let an app have all the keys, or not"},
	{"consume-or-expel", 4, NULL}, {"consume-window", 4, NULL}, {"expel-window", 4, NULL}, {"switch-preset", 4, NULL},
	{"expand-column", 4, NULL}, {"center-", 4, NULL}, {"toggle-column-tabbed", 4, "Tabs on or off"},
};

// ---- config.kdl ------------------------------------------------------------------------------

static void bind_free(gpointer p) {
	Bind *b = p;
	g_free(b->id), g_free(b->action), g_free(b->props), g_free(b->label);
	g_ptr_array_unref(b->keys);
	g_free(b);
}

static char *id_of(const char *action) {
	GString *s = g_string_new(NULL);
	for (const char *c = action; *c; c++)
		if (g_ascii_isalnum(*c))
			g_string_append_c(s, g_ascii_tolower(*c));
		else if (*c == '+') // set-column-width "+10%" isn't "-10%"
			g_string_append(s, "-plus");
		else if (s->len && s->str[s->len - 1] != '-')
			g_string_append_c(s, '-');
	if (s->len && s->str[s->len - 1] == '-')
		g_string_truncate(s, s->len - 1);
	return g_string_free(s, FALSE);
}

// "move-column-left" → "Move column left"; "focus-workspace 3" → "Focus workspace 3".
static char *plain(const char *action) {
	char *s = g_strdup(action);
	for (char *c = s; *c; c++)
		if (*c == '-' || *c == '"')
			*c = ' ';
	*s = g_ascii_toupper(*s);
	return g_strchomp(s);
}

static void name_it(Bind *b) {
	b->category = CATEGORIES[8];
	g_autoptr(GRegex) title = g_regex_new("hotkey-overlay-title=\"([^\"]*)\"", 0, 0, NULL);
	g_autoptr(GMatchInfo) m = NULL;
	if (g_regex_match(title, b->props, 0, &m))
		b->label = g_match_info_fetch(m, 1);
	for (size_t i = 0; i < G_N_ELEMENTS(NAMES); i++) {
		if (!g_str_has_prefix(b->action, NAMES[i].action))
			continue;
		b->category = CATEGORIES[NAMES[i].category];
		if (NAMES[i].label) {
			const char *rest = b->action + strlen(NAMES[i].action); // "-left", " 3", or the rest of a command
			g_autofree char *more = plain(g_str_has_prefix(b->action, "spawn") ? "" : rest);
			g_free(b->label);
			b->label = g_strchomp(g_strdup_printf("%s %s", NAMES[i].label, g_strchug(more)));
		}
		break;
	}
	if (!b->label)
		b->label = plain(b->action);
}

static GPtrArray *binds_read(void) {
	GPtrArray *out = g_ptr_array_new_with_free_func(bind_free);
	g_autofree char *dir = settings_dir(), *path = g_build_filename(dir, "config.kdl", NULL), *text = NULL;
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return out;
	g_autoptr(GRegex) line = g_regex_new("^\\s*([A-Za-z0-9_+]+)((?:\\s+[a-z-]+=(?:\"[^\"]*\"|[^\\s{\"]+))*)\\s*\\{\\s*(.+?)\\s*;?\\s*\\}\\s*(?://.*)?$", 0, 0, NULL);
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	gboolean in = FALSE;
	for (char **l = lines; *l; l++) {
		if (!in) {
			in = g_regex_match_simple("^binds\\s*\\{\\s*$", *l, 0, 0);
			continue;
		}
		if (**l == '}') {
			in = FALSE;
			continue;
		}
		g_autoptr(GMatchInfo) m = NULL;
		if (!g_regex_match(line, *l, 0, &m))
			continue;
		g_autofree char *key = g_match_info_fetch(m, 1), *props = g_match_info_fetch(m, 2), *action = g_match_info_fetch(m, 3);
		if (strstr(key, "Wheel") || strstr(key, "TouchpadScroll") || strstr(key, "Mouse"))
			continue;
		g_autofree char *id = id_of(action);
		Bind *b = NULL;
		for (guint i = 0; i < out->len && !b; i++)
			if (!strcmp(((Bind *)out->pdata[i])->id, id))
				b = out->pdata[i];
		if (!b) {
			b = g_new0(Bind, 1);
			b->id = g_steal_pointer(&id);
			b->action = g_strdup(action);
			b->props = g_strdup(g_strstrip(props));
			b->keys = g_ptr_array_new_with_free_func(g_free);
			name_it(b);
			g_ptr_array_add(out, b);
		}
		g_ptr_array_add(b->keys, g_steal_pointer(&key));
	}
	return out;
}

// ---- keys ------------------------------------------------------------------------------------

// The same keys always look the same: "Shift+Super+q" → "Mod+Shift+Q".
static char *canonical(const char *keys) {
	g_auto(GStrv) w = g_strsplit(keys, "+", -1);
	guint n = g_strv_length(w);
	gboolean mod = FALSE, ctrl = FALSE, alt = FALSE, shift = FALSE;
	for (guint i = 0; i + 1 < n; i++) {
		mod |= !g_ascii_strcasecmp(w[i], "Mod") || !g_ascii_strcasecmp(w[i], "Super") || !g_ascii_strcasecmp(w[i], "Win");
		ctrl |= !g_ascii_strcasecmp(w[i], "Ctrl") || !g_ascii_strcasecmp(w[i], "Control");
		alt |= !g_ascii_strcasecmp(w[i], "Alt");
		shift |= !g_ascii_strcasecmp(w[i], "Shift");
	}
	g_autofree char *last = g_strdup(n ? w[n - 1] : "");
	*last = g_ascii_toupper(*last);
	return g_strconcat(mod ? "Mod+" : "", ctrl ? "Ctrl+" : "", alt ? "Alt+" : "", shift ? "Shift+" : "", last, NULL);
}

static char *shown(const char *keys) {
	static const char *const pretty[][2] = {{"Left", "←"}, {"Right", "→"}, {"Up", "↑"}, {"Down", "↓"}, {"Page_Up", "Page Up"}, {"Page_Down", "Page Down"},
		{"Minus", "-"}, {"Equal", "="}, {"Slash", "/"}, {"Comma", ","}, {"Period", "."}, {"BracketLeft", "["}, {"BracketRight", "]"},
		{"Return", "Enter"}, {"Grave", "`"}, {"Semicolon", ";"}, {"Apostrophe", "'"}, {"Backslash", "\\"}};
	g_autofree char *c = canonical(keys);
	char *plus = strrchr(c, '+'), *last = plus ? plus + 1 : c;
	g_autofree char *mods = g_strndup(c, last - c);
	const char *key = g_str_has_prefix(last, "XF86") ? last + 4 : last;
	for (size_t i = 0; i < G_N_ELEMENTS(pretty); i++)
		if (!g_ascii_strcasecmp(key, pretty[i][0]))
			key = pretty[i][1];
	return g_strconcat(g_str_has_prefix(mods, "Mod+") ? "Super+" : "", mods + (g_str_has_prefix(mods, "Mod+") ? 4 : 0), key, NULL);
}

static gboolean same_keys(const char *a, const char *b) {
	g_autofree char *x = canonical(a), *y = canonical(b);
	return !strcmp(x, y);
}

static gboolean has_keys(GStrv list, const char *keys) {
	for (char **x = list; *x; x++)
		if (same_keys(*x, keys))
			return TRUE;
	return FALSE;
}

static gboolean keys_ok(const char *s) {
	return g_regex_match_simple("^([A-Za-z0-9_]+\\+)*[A-Za-z0-9_]+$", s, 0, 0);
}

// The keys an action has now; `set`: what settings.ini says (NULL: nothing).
static GStrv keys_of(const Bind *b, const char *set) {
	if (set)
		return *set ? g_strsplit(set, ",", -1) : g_new0(char *, 1);
	GStrv out = g_new0(char *, b->keys->len + 1);
	for (guint i = 0; i < b->keys->len; i++)
		out[i] = g_strdup(b->keys->pdata[i]);
	return out;
}

// ---- for niri --------------------------------------------------------------------------------

static void kdl_string(GString *out, const char *s) {
	g_string_append_c(out, '"');
	for (; *s; s++) {
		if (*s == '"' || *s == '\\')
			g_string_append_c(out, '\\');
		if ((guchar)*s >= 0x20)
			g_string_append_c(out, *s);
	}
	g_string_append_c(out, '"');
}

// Only once per key: niri refuses the whole file otherwise.
static gboolean first_time(GHashTable *used, const char *keys) {
	return keys_ok(keys) && g_hash_table_add(used, canonical(keys));
}

void shortcuts_kdl(GKeyFile *kf, GString *out) {
	g_autoptr(GHashTable) used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	if (strstr(out->str, "XF86PowerOff"))
		g_hash_table_add(used, g_strdup("XF86PowerOff"));
	g_autoptr(GString) gone = g_string_new(NULL);
	if (g_key_file_has_group(kf, CUSTOM)) {
		g_auto(GStrv) keys = g_key_file_get_keys(kf, CUSTOM, NULL, NULL);
		for (char **key = keys; *key; key++) {
			g_autofree char *v = g_key_file_get_string(kf, CUSTOM, *key, NULL);
			g_auto(GStrv) w = g_strsplit(v ? v : "", "\t", 3);
			if (g_strv_length(w) < 3 || !*w[2] || !first_time(used, w[0]))
				continue;
			g_string_append_printf(out, "    %s hotkey-overlay-title=", w[0]);
			kdl_string(out, w[1]);
			g_string_append(out, " { spawn-sh ");
			kdl_string(out, w[2]);
			g_string_append(out, "; }\n");
		}
	}
	if (!g_key_file_has_group(kf, "shortcuts"))
		return;
	g_autoptr(GPtrArray) binds = binds_read();
	for (guint i = 0; i < binds->len; i++) {
		Bind *b = binds->pdata[i];
		g_autofree char *set = g_key_file_get_string(kf, "shortcuts", b->id, NULL);
		if (!set)
			continue;
		g_auto(GStrv) now = keys_of(b, set);
		for (char **x = now; *x; x++) {
			gboolean was = FALSE;
			for (guint j = 0; j < b->keys->len; j++)
				was |= same_keys(b->keys->pdata[j], *x);
			if (first_time(used, *x) && !was)
				g_string_append_printf(out, "    %s %s { %s; }\n", *x, b->props, b->action);
		}
	}
	// What lost its keys, unless something else has them now.
	for (guint i = 0; i < binds->len; i++) {
		Bind *b = binds->pdata[i];
		g_autofree char *set = g_key_file_get_string(kf, "shortcuts", b->id, NULL);
		if (!set)
			continue;
		g_auto(GStrv) now = keys_of(b, set);
		for (guint j = 0; j < b->keys->len; j++) {
			const char *old = b->keys->pdata[j];
			// (To niri, Super and Mod are different keys.)
			if (!has_keys(now, old) && (first_time(used, old) || strstr(old, "Super+")))
				g_string_append_printf(gone, "    %s { unbind; }\n", old);
		}
	}
	g_string_append(out, gone->str);
}

// ---- the page --------------------------------------------------------------------------------

static void bind_show(Bind *b) {
	g_autofree char *set = ui_get("shortcuts", b->id);
	g_auto(GStrv) now = keys_of(b, set);
	GString *s = g_string_new(NULL);
	for (char **x = now; *x; x++) {
		g_autofree char *one = shown(*x);
		g_string_append_printf(s, "%s%s", s->len ? ", " : "", one);
	}
	gtk_label_set_text(GTK_LABEL(b->text), s->len ? s->str : "None");
	g_string_free(s, TRUE);
	gtk_widget_set_visible(b->reset, set != NULL);
}

// Who has these keys: an action, or (`custom`) the number of one's own shortcut.
static Bind *user_of(const char *keys, const char **custom) {
	static char number[8];
	*custom = NULL;
	for (int i = 1; i <= MAX_CUSTOM; i++) {
		g_snprintf(number, sizeof number, "%d", i);
		g_autofree char *v = ui_get(CUSTOM, number);
		g_auto(GStrv) w = g_strsplit(v ? v : "", "\t", 3);
		if (g_strv_length(w) == 3 && same_keys(w[0], keys)) {
			*custom = number;
			break;
		}
	}
	for (guint i = 0; i < k.binds->len; i++) {
		Bind *b = k.binds->pdata[i];
		g_autofree char *set = ui_get("shortcuts", b->id);
		g_auto(GStrv) now = keys_of(b, set);
		if (has_keys(now, keys))
			return b;
	}
	return NULL;
}

static void take_away(Bind *b, const char *keys) {
	g_autofree char *set = ui_get("shortcuts", b->id);
	g_auto(GStrv) now = keys_of(b, set);
	GString *s = g_string_new(NULL);
	for (char **x = now; *x; x++)
		if (!same_keys(*x, keys))
			g_string_append_printf(s, "%s%s", s->len ? "," : "", *x);
	ui_set("shortcuts", b->id, s->str);
	g_string_free(s, TRUE);
	bind_show(b);
}

// Asking for keys.
typedef struct {
	GtkWidget *window, *label, *note, *ok;
	char *keys;
	void (*done)(const char *keys, gpointer data); // "" for none
	gpointer data;
	const char *self; // the custom one being changed
	Bind *bind;
} Ask;

static const char *key_name(GdkDisplay *display, guint code, guint val) {
	GdkKeymapKey *keys;
	guint *vals;
	int n;
	guint base = val;
	if (gdk_display_map_keycode(display, code, &keys, &vals, &n)) {
		for (int i = 0; i < n; i++)
			if (keys[i].group == 0 && keys[i].level == 0)
				base = vals[i];
		g_free(keys);
		g_free(vals);
	}
	return gdk_keyval_name(base);
}

static gboolean on_key(GtkEventControllerKey *c, guint val, guint code, GdkModifierType mods, gpointer data) {
	Ask *a = data;
	const char *name = key_name(gtk_widget_get_display(a->window), code, val);
	if (!name || g_str_has_prefix(name, "Shift_") || g_str_has_prefix(name, "Control_") || g_str_has_prefix(name, "Alt_") || g_str_has_prefix(name, "Super_") ||
		g_str_has_prefix(name, "Meta_") || g_str_has_prefix(name, "Hyper_") || g_str_has_prefix(name, "ISO_") || g_str_has_suffix(name, "_Lock"))
		return TRUE;
	gboolean held = mods & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK);
	if (!strcmp(name, "Escape") && !held)
		return FALSE; // closes it
	if (!held && a->keys && (val == GDK_KEY_Tab || val == GDK_KEY_ISO_Left_Tab || val == GDK_KEY_Return || val == GDK_KEY_KP_Enter || val == GDK_KEY_space))
		return FALSE; // to the buttons
	gboolean media = (val & 0xffffff00) == 0x1008ff00;
	if (!held && !media && !(name[0] == 'F' && g_ascii_isdigit(name[1])) && strcmp(name, "Print") && strcmp(name, "Pause") && strcmp(name, "Menu")) {
		gtk_label_set_text(GTK_LABEL(a->note), "Together with Super, Ctrl or Alt, please.");
		return TRUE;
	}
	g_free(a->keys);
	a->keys = g_strconcat(mods & GDK_SUPER_MASK ? "Mod+" : "", mods & GDK_CONTROL_MASK ? "Ctrl+" : "", mods & GDK_ALT_MASK ? "Alt+" : "",
		mods & GDK_SHIFT_MASK ? "Shift+" : "", media && !g_str_has_prefix(name, "XF86") ? "XF86" : "", name, NULL);
	g_autofree char *text = shown(a->keys);
	gtk_label_set_text(GTK_LABEL(a->label), text);
	const char *custom;
	Bind *other = user_of(a->keys, &custom);
	gboolean theirs = custom && g_strcmp0(custom, a->self);
	g_autofree char *warn = theirs ? g_strdup("One of your own shortcuts has these.")
		: other && other != a->bind ? g_strdup_printf("“%s” has these now, and would lose them.", other->label) : g_strdup("");
	gtk_label_set_text(GTK_LABEL(a->note), warn);
	gtk_widget_set_sensitive(a->ok, !theirs && keys_ok(a->keys));
	if (!theirs)
		gtk_widget_grab_focus(a->ok);
	return TRUE;
}

static void on_ask_ok(GtkButton *b, gpointer data) {
	Ask *a = data;
	const char *custom;
	Bind *other = user_of(a->keys, &custom);
	if (other && other != a->bind)
		take_away(other, a->keys);
	a->done(a->keys, a->data);
	gtk_window_close(GTK_WINDOW(a->window));
}

static void on_ask_none(GtkButton *b, gpointer data) {
	Ask *a = data;
	a->done("", a->data);
	gtk_window_close(GTK_WINDOW(a->window));
}

static void on_ask_map(GtkWidget *w, gpointer _) {
	// So keys that do something already come here instead.
	gdk_toplevel_inhibit_system_shortcuts(GDK_TOPLEVEL(gtk_native_get_surface(GTK_NATIVE(w))), NULL);
}

static void ask_free(gpointer data) {
	Ask *a = data;
	g_free(a->keys);
	g_free(a);
}

static void ask_keys(const char *title, Bind *bind, const char *self, gboolean can_none, void (*done)(const char *, gpointer), gpointer data) {
	Dialog d = dialog_new(title, "Press the new keys.");
	Ask *a = g_new0(Ask, 1);
	a->window = d.window;
	a->done = done;
	a->data = data;
	a->bind = bind;
	a->self = self;
	a->label = gtk_label_new("…");
	gtk_widget_add_css_class(a->label, "lnome-big");
	gtk_widget_set_margin_top(a->label, 8);
	gtk_box_append(GTK_BOX(d.column), a->label);
	a->note = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(a->note), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(a->note), 44);
	gtk_widget_add_css_class(a->note, "dim-label");
	gtk_box_append(GTK_BOX(d.column), a->note);
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	if (can_none)
		dialog_button(&d, "No Shortcut", NULL, G_CALLBACK(on_ask_none), a);
	a->ok = dialog_button(&d, "Set", "suggested-action", G_CALLBACK(on_ask_ok), a);
	gtk_widget_set_sensitive(a->ok, FALSE);
	gtk_window_set_default_widget(GTK_WINDOW(d.window), a->ok);
	GtkEventController *keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), a);
	gtk_widget_add_controller(d.window, keys);
	g_object_set_data_full(G_OBJECT(d.window), "ask", a, ask_free);
	g_signal_connect_after(d.window, "map", G_CALLBACK(on_ask_map), NULL);
	gtk_window_present(GTK_WINDOW(d.window));
}

static void bind_done(const char *keys, gpointer data) {
	Bind *b = data;
	ui_set("shortcuts", b->id, keys);
	bind_show(b);
}

static void on_change(GtkButton *button, gpointer data) {
	Bind *b = data;
	ask_keys(b->label, b, NULL, TRUE, bind_done, b);
}

static void on_reset(GtkButton *button, gpointer data) {
	Bind *b = data;
	for (guint i = 0; i < b->keys->len; i++) { // what took them meanwhile lets go
		const char *custom;
		Bind *other = user_of(b->keys->pdata[i], &custom);
		if (other && other != b)
			take_away(other, b->keys->pdata[i]);
	}
	ui_set("shortcuts", b->id, NULL);
	bind_show(b);
}

// ---- one's own -------------------------------------------------------------------------------

static struct {
	GtkWidget *window, *name, *command, *keys, *ok;
	char *set, *number;
} own;

static void custom_fill(void);

static void own_check(GtkWidget *w, gpointer _) {
	gtk_widget_set_sensitive(own.ok, own.set && *own.set && *gtk_editable_get_text(GTK_EDITABLE(own.name)) &&
		*gtk_editable_get_text(GTK_EDITABLE(own.command)));
}

static void own_keys(const char *keys, gpointer _) {
	g_free(own.set);
	own.set = g_strdup(keys);
	g_autofree char *text = shown(keys);
	gtk_button_set_label(GTK_BUTTON(own.keys), text);
	own_check(NULL, NULL);
}

static void on_own_keys(GtkButton *b, gpointer _) {
	ask_keys("Your shortcut", NULL, own.number, FALSE, own_keys, NULL);
}

static void on_own_save(GtkButton *b, gpointer _) {
	g_autofree char *v = g_strdup_printf("%s\t%s\t%s", own.set, gtk_editable_get_text(GTK_EDITABLE(own.name)), gtk_editable_get_text(GTK_EDITABLE(own.command)));
	ui_set(CUSTOM, own.number, v);
	gtk_window_close(GTK_WINDOW(own.window));
	custom_fill();
}

static void own_edit(const char *number) {
	g_autofree char *v = ui_get(CUSTOM, number);
	g_auto(GStrv) w = g_strsplit(v ? v : "\t\t", "\t", 3);
	g_free(own.set), g_free(own.number);
	own.set = g_strdup(w[0]);
	own.number = g_strdup(number);
	Dialog d = dialog_new("Your shortcut", NULL);
	own.window = d.window;
	own.name = gtk_entry_new();
	gtk_editable_set_text(GTK_EDITABLE(own.name), w[1]);
	dialog_field(&d, "Name", own.name);
	own.command = gtk_entry_new();
	gtk_editable_set_text(GTK_EDITABLE(own.command), w[2]);
	gtk_entry_set_placeholder_text(GTK_ENTRY(own.command), "An app or a command");
	dialog_field(&d, "Command", own.command);
	g_autofree char *text = *w[0] ? shown(w[0]) : g_strdup("Set…");
	own.keys = gtk_button_new_with_label(text);
	g_signal_connect(own.keys, "clicked", G_CALLBACK(on_own_keys), NULL);
	dialog_field(&d, "Keys", own.keys);
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	own.ok = dialog_button(&d, "Save", "suggested-action", G_CALLBACK(on_own_save), NULL);
	g_signal_connect(own.name, "changed", G_CALLBACK(own_check), NULL);
	g_signal_connect(own.command, "changed", G_CALLBACK(own_check), NULL);
	own_check(NULL, NULL);
	gtk_window_present(GTK_WINDOW(d.window));
}

static void on_own_add(GtkButton *b, gpointer _) {
	for (int i = 1; i <= MAX_CUSTOM; i++) {
		char number[8];
		g_snprintf(number, sizeof number, "%d", i);
		g_autofree char *v = ui_get(CUSTOM, number);
		if (!v) {
			own_edit(number);
			return;
		}
	}
}

static void on_own_edit(GtkButton *b, gpointer number) {
	own_edit(number);
}

static void on_own_remove(GtkButton *b, gpointer number) {
	ui_set(CUSTOM, number, NULL);
	custom_fill();
}

static void custom_fill(void) {
	clear_list(k.custom);
	for (int i = 1; i <= MAX_CUSTOM; i++) {
		char *number = g_strdup_printf("%d", i);
		g_autofree char *v = ui_get(CUSTOM, number);
		g_auto(GStrv) w = g_strsplit(v ? v : "", "\t", 3);
		if (g_strv_length(w) < 3) {
			g_free(number);
			continue;
		}
		LiveRow r = live_row("input-keyboard-symbolic");
		live_row_text(&r, w[1], w[2]);
		g_object_set_data_full(G_OBJECT(r.row), "number", number, g_free);
		g_autofree char *text = shown(w[0]);
		live_row_add(&r, gtk_label_new(text));
		GtkWidget *edit = live_row_add(&r, gtk_button_new_from_icon_name("document-edit-symbolic"));
		gtk_widget_add_css_class(edit, "flat");
		gtk_widget_set_tooltip_text(edit, "Change");
		g_signal_connect(edit, "clicked", G_CALLBACK(on_own_edit), number);
		GtkWidget *del = live_row_add(&r, gtk_button_new_from_icon_name("user-trash-symbolic"));
		gtk_widget_add_css_class(del, "flat");
		gtk_widget_set_tooltip_text(del, "Remove");
		g_signal_connect(del, "clicked", G_CALLBACK(on_own_remove), number);
		gtk_list_box_append(GTK_LIST_BOX(k.custom), r.row);
	}
	gtk_widget_set_visible(k.custom, gtk_widget_get_first_child(k.custom) != NULL);
}

void shortcuts_show(void) {
	if (!k.custom)
		return;
	for (guint i = 0; i < k.binds->len; i++)
		if (((Bind *)k.binds->pdata[i])->text)
			bind_show(k.binds->pdata[i]);
	custom_fill();
}

GtkWidget *shortcuts_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	k.binds = binds_read();
	options_into(column, "hotkeys");
	add_heading(column, "Your own");
	k.custom = new_list();
	gtk_box_append(GTK_BOX(column), k.custom);
	GtkWidget *add = gtk_button_new_with_label("Add a Shortcut…");
	gtk_widget_set_halign(add, GTK_ALIGN_START);
	gtk_widget_set_margin_top(add, 8);
	g_signal_connect(add, "clicked", G_CALLBACK(on_own_add), NULL);
	gtk_box_append(GTK_BOX(column), add);
	for (int c = 0; CATEGORIES[c]; c++) {
		GtkWidget *list = NULL;
		for (guint i = 0; i < k.binds->len; i++) {
			Bind *b = k.binds->pdata[i];
			if (b->category != CATEGORIES[c])
				continue;
			if (!list) {
				add_heading(column, CATEGORIES[c]);
				list = new_list();
				gtk_box_append(GTK_BOX(column), list);
			}
			GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
			b->text = gtk_label_new(NULL);
			gtk_label_set_ellipsize(GTK_LABEL(b->text), PANGO_ELLIPSIZE_END);
			gtk_label_set_max_width_chars(GTK_LABEL(b->text), 26);
			gtk_widget_add_css_class(b->text, "dim-label");
			gtk_box_append(GTK_BOX(h), b->text);
			b->reset = gtk_button_new_from_icon_name("edit-undo-symbolic");
			gtk_widget_add_css_class(b->reset, "flat");
			gtk_widget_set_tooltip_text(b->reset, "As it was");
			g_signal_connect(b->reset, "clicked", G_CALLBACK(on_reset), b);
			gtk_box_append(GTK_BOX(h), b->reset);
			GtkWidget *edit = gtk_button_new_from_icon_name("document-edit-symbolic");
			gtk_widget_add_css_class(edit, "flat");
			gtk_widget_set_tooltip_text(edit, "Change");
			g_signal_connect(edit, "clicked", G_CALLBACK(on_change), b);
			gtk_box_append(GTK_BOX(h), edit);
			gtk_list_box_append(GTK_LIST_BOX(list), make_row(b->label, NULL, h));
			bind_show(b);
		}
	}
	custom_fill();
	return scroll;
}
