// lnome Settings: lnome's own settings app (C + GTK4).
//
//   lnome-settings              the window
//   lnome-settings --apply      write settings.ini (defaults filled in) and settings.kdl, then exit
//   lnome-settings --page power  the window, at that page
//   lnome-settings --run-idle   exec swayidle with the [idle] settings (spawned at login; idle.c)
//
// Pages built from the options table (settings.c) plus Appearance (themes, dark style, text size),
// Wallpaper (the pictures folder, options, palette editor, cost), Displays (displays.c), Power (power.c), Wi-Fi (wifi.c),
// Bluetooth (bluetooth.c), Sound (sound.c), Keyboard (keyboard.c), packages' pages (pages.c) and More
// Settings (what still opens in GNOME Settings, until lnome has its own page for it). sidebar.c
// lists and searches them. Every change is saved and applied immediately (Displays: on Apply).
#define _GNU_SOURCE // memmem
#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <errno.h>
#include <malloc.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include "settings.h"
#include "ui.h"
#include "../lnome-common/theme.h"

#define APP_ID "dev.lnome.Settings"

typedef struct {
	GKeyFile *kf;
	guint save_id;
	gboolean idle_dirty;
	GPtrArray *dependents; // RowDep*
	GPtrArray *sections;   // GtkListBox* whose "heading" hides with it when none of its rows show
	GtkWidget *banner;
	GtkWidget *banner_label;
	GtkWidget *banner_button;
	char *problem; // what the banner says, also while there is no window
	gboolean problem_fix;
	GtkWindow *window;
	GtkStack *stack;
	GHashTable *rows; // "group.key" -> its row
	GHashTable *controls; // Option -> the switch, slider… that sets it
	gboolean syncing;     // they're being set to what the settings say, not changed
} App;

typedef struct {
	GtkWidget *row;
	const Option *on; // a bool: the row is usable while it's on
	char *rule;       // or a rule on choices (see Option.depends): the row is shown while it holds
} RowDep;

static App app;

void show_page(const char *page) {
	if (gtk_stack_get_child_by_name(app.stack, page))
		gtk_stack_set_visible_child_name(app.stack, page);
}

GtkWindow *ui_window(void) {
	return app.window;
}

// ---- applying -------------------------------------------------------------------------------

static char *niri_binary(void) {
	char *p = g_find_program_in_path("niri");
	return p ? p : g_build_filename(g_get_home_dir(), ".local/lnome/bin/niri", NULL);
}

static char *config_path(void) {
	g_autofree char *dir = settings_dir();
	return g_build_filename(dir, "config.kdl", NULL);
}

static gboolean config_includes_settings(void) {
	g_autofree char *path = config_path();
	g_autofree char *text = NULL;
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return TRUE; // no config yet: niri writes the default one, which includes it
	return strstr(text, "\"settings.kdl\"") != NULL;
}

static void show_banner(const char *text, gboolean offer_fix) {
	if (text != app.problem) {
		g_free(app.problem);
		app.problem = g_strdup(text);
	}
	app.problem_fix = offer_fix;
	if (!app.banner)
		return;
	gtk_label_set_text(GTK_LABEL(app.banner_label), text ? text : "");
	gtk_widget_set_visible(app.banner_button, offer_fix);
	gtk_revealer_set_reveal_child(GTK_REVEALER(app.banner), text != NULL);
}

static void check_include(void) {
	if (!config_includes_settings())
		show_banner("Your config.kdl doesn't include settings.kdl, so window settings have no effect.", TRUE);
}

static void on_add_include(GtkButton *b, gpointer _) {
	(void)b;
	g_autofree char *path = config_path();
	g_autofree char *text = NULL;
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return;
	g_autofree char *new_text = g_strconcat(text, g_str_has_suffix(text, "\n") ? "" : "\n",
		"\n// lnome Settings (lnome-settings) writes this file; keep this line last so it wins.\n"
		"include optional=true \"settings.kdl\"\n",
		NULL);
	GError *err = NULL;
	if (!g_file_set_contents(path, new_text, -1, &err)) {
		show_banner(err->message, FALSE);
		g_error_free(err);
		return;
	}
	show_banner(NULL, FALSE);
}

// Runs `niri validate` on a file in the background. FALSE: it can't be run.
static gboolean validate(const char *path, GAsyncReadyCallback done) {
	g_autofree char *niri = niri_binary();
	g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, NULL,
		niri, "validate", "-c", path, NULL);
	if (p)
		g_subprocess_communicate_utf8_async(p, NULL, NULL, done, NULL);
	return p != NULL;
}

// Did it like the file? What it said otherwise goes to the log.
static gboolean validated(GObject *src, GAsyncResult *res) {
	GSubprocess *p = G_SUBPROCESS(src);
	g_autofree char *out = NULL;
	if (!g_subprocess_communicate_utf8_finish(p, res, &out, NULL, NULL) || !g_subprocess_get_if_exited(p) ||
		g_subprocess_get_exit_status(p) == 0)
		return TRUE;
	g_warning("niri validate: %s", out ? out : "");
	return FALSE;
}

static void on_config_validated(GObject *src, GAsyncResult *res, gpointer _) {
	if (!validated(src, res))
		show_banner("There's a mistake in config.kdl, so changes to windows and shortcuts wait until it's fixed. "
			"To see where, run: niri validate", FALSE);
	else if (config_includes_settings())
		show_banner(NULL, FALSE);
}

static void validate_config(void) {
	g_autofree char *cfg = config_path();
	if (g_file_test(cfg, G_FILE_TEST_EXISTS))
		validate(cfg, on_config_validated);
}

void spawn_detached(const char *const *argv) {
	GError *err = NULL;
	GSubprocessLauncher *l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	GSubprocess *p = g_subprocess_launcher_spawnv(l, argv, &err);
	if (!p) {
		g_warning("cannot start %s: %s", argv[0], err->message);
		g_error_free(err);
	}
	g_clear_object(&p);
	g_object_unref(l);
}

/// swayidle reads its timeouts only at start: replace the running one (--run-idle does).
static void restart_idle(void) {
	const char *argv[] = {"setsid", "-f", "lnome-settings", "--run-idle", NULL};
	spawn_detached(argv);
}

static void save_soon(void);
static void show_settings(void);

// What niri reads is tried out before it gets it, so a mistake never reaches it: then the settings go
// back to how they were the last time they worked.
static struct {
	gboolean running, again; // trying one out; something changed meanwhile
	char *good, *now;        // settings.ini: as it last worked; as it is tried out
} tried;

static void try_kdl(void);

static void try_worked(void) {
	g_free(tried.good);
	tried.good = g_steal_pointer(&tried.now);
}

static void on_tried(GObject *src, GAsyncResult *res, gpointer _) {
	g_autofree char *dir = settings_dir(), *path = g_build_filename(dir, "settings-try.kdl", NULL);
	gboolean ok = validated(src, res);
	g_unlink(path);
	tried.running = FALSE;
	if (ok && tried.again) {
		try_worked();
		try_kdl();
		return;
	}
	g_autoptr(GError) err = NULL;
	if (ok) {
		try_worked();
		if (app.save_id) // changed since; that comes by here too
			return;
		if (settings_write_kdl(app.kf, &err))
			validate_config();
		else
			show_banner(err->message, FALSE);
		return;
	}
	tried.again = FALSE;
	if (app.save_id)
		g_source_remove(app.save_id);
	app.save_id = 0;
	if (!tried.good || !g_key_file_load_from_data(app.kf, tried.good, -1, G_KEY_FILE_KEEP_COMMENTS, NULL)) {
		show_banner("Something in your settings doesn't work, so windows and shortcuts keep the ones they had.", FALSE);
		return;
	}
	settings_fill(app.kf);
	settings_save_ini(app.kf, NULL);
	show_settings();
	if (app.save_id) // nothing to save: it's what the files have
		g_source_remove(app.save_id);
	app.save_id = 0;
	show_banner("That didn't work, so lnome put your settings back to how they were.", FALSE);
}

static void try_kdl(void) {
	tried.again = tried.running;
	if (tried.running)
		return;
	g_free(tried.now);
	tried.now = settings_data(app.kf);
	g_autoptr(GError) err = NULL;
	g_autofree char *path = settings_try_kdl(app.kf, &err);
	if (err) {
		show_banner(err->message, FALSE);
	} else if (!path) { // nothing new for niri
		try_worked();
		validate_config();
	} else if (validate(path, on_tried)) {
		tried.running = TRUE;
	} else { // no niri to ask
		g_unlink(path);
		settings_write_kdl(app.kf, NULL);
	}
}

static gboolean do_save(gpointer _) {
	app.save_id = 0;
	GError *err = NULL;
	if (!settings_save_ini(app.kf, &err)) {
		show_banner(err->message, FALSE);
		g_error_free(err);
		return G_SOURCE_REMOVE;
	}
	try_kdl();
	if (app.idle_dirty) {
		app.idle_dirty = FALSE;
		restart_idle();
	}
	return G_SOURCE_REMOVE;
}

static gboolean is_key(const Option *o, const char *group, const char *key);
static void look_follow(void);

static void changed(const Option *o) {
	if (!strcmp(o->group, "idle") || !strcmp(o->group, "power"))
		app.idle_dirty = TRUE;
	if (!strcmp(o->group, "sound"))
		sound_set_loud(settings_get_bool(app.kf, "sound", "loud"));
	if (is_key(o, "nightlight", "enabled")) { // does nothing if it's running
		const char *argv[] = {"lnome-nightlight", NULL};
		spawn_detached(argv);
	}
	if (is_key(o, "nightlight", "enabled") || is_key(o, "nightlight", "look"))
		look_follow();
	if (is_key(o, "cursor", "size")) { // for apps
		g_autoptr(GSettings) iface = g_settings_new("org.gnome.desktop.interface");
		g_settings_set_int(iface, "cursor-size", settings_get_int(app.kf, "cursor", "size"));
	}
	save_soon();
}

static void save_soon(void) {
	if (app.save_id)
		g_source_remove(app.save_id);
	app.save_id = g_timeout_add(250, do_save, NULL);
}

char *ui_get(const char *group, const char *key) {
	return settings_get_string(app.kf, group, key);
}

void ui_set(const char *group, const char *key, const char *value) {
	if (value)
		g_key_file_set_string(app.kf, group, key, value);
	else
		g_key_file_remove_key(app.kf, group, key, NULL);
	save_soon();
}

// "group.key=a,b" or "group.key!=a,b".
static gboolean rule_term(const char *term) {
	const char *eq = strchr(term, '=');
	const char *dot = strchr(term, '.');
	if (!eq || !dot || dot > eq)
		return TRUE;
	gboolean negate = eq > term && eq[-1] == '!';
	g_autofree char *group = g_strndup(term, dot - term);
	g_autofree char *key = g_strndup(dot + 1, (negate ? eq - 1 : eq) - dot - 1);
	g_autofree char *cur = settings_get_string(app.kf, group, key);
	g_auto(GStrv) values = g_strsplit(eq + 1, ",", -1);
	gboolean match = cur && g_strv_contains((const char *const *)values, cur);
	return match != negate;
}

// Terms joined with & and |, & binding tighter.
static gboolean rule_holds(const char *rule) {
	g_auto(GStrv) any = g_strsplit(rule, "|", -1);
	for (guint i = 0; any[i]; i++) {
		g_auto(GStrv) all = g_strsplit(any[i], "&", -1);
		gboolean ok = TRUE;
		for (guint j = 0; all[j] && ok; j++)
			ok = rule_term(g_strstrip(all[j]));
		if (ok)
			return TRUE;
	}
	return FALSE;
}

static void add_rule(GtkWidget *row, const char *rule) {
	RowDep *d = g_new0(RowDep, 1);
	d->row = row;
	d->rule = g_strdup(rule); // lives as long as the app
	g_ptr_array_add(app.dependents, d);
}

static void update_dependents(void) {
	for (guint i = 0; i < app.dependents->len; i++) {
		RowDep *d = g_ptr_array_index(app.dependents, i);
		if (d->rule) {
			gtk_widget_set_visible(d->row, rule_holds(d->rule));
			continue;
		}
		gboolean on = settings_get_bool(app.kf, d->on->group, d->on->key);
		// A chain (clock-seconds → clock → enabled) needs every link on.
		if (on && d->on->depends) {
			g_auto(GStrv) parts = g_strsplit(d->on->depends, ".", 2);
			on = settings_get_bool(app.kf, parts[0], parts[1]);
		}
		gtk_widget_set_sensitive(d->row, on);
	}
	// A section with nothing to show goes away with its heading.
	for (guint i = 0; app.sections && i < app.sections->len; i++) {
		GtkWidget *list = g_ptr_array_index(app.sections, i);
		gboolean any = FALSE;
		for (GtkWidget *c = gtk_widget_get_first_child(list); c && !any; c = gtk_widget_get_next_sibling(c))
			any = gtk_widget_get_visible(c);
		gtk_widget_set_visible(list, any);
		GtkWidget *h = g_object_get_data(G_OBJECT(list), "heading");
		if (h)
			gtk_widget_set_visible(h, any);
	}
}

// ---- rows -----------------------------------------------------------------------------------

static void on_switch(GObject *sw, GParamSpec *ps, gpointer data) {
	if (app.syncing)
		return;
	(void)ps;
	const Option *o = data;
	g_key_file_set_boolean(app.kf, o->group, o->key, gtk_switch_get_active(GTK_SWITCH(sw)));
	update_dependents();
	changed(o);
}

static GtkWidget *pal_source_dd; // the wallpaper "Colours from" drop-down
static GtkWidget *generated_dd;  // the wallpaper "Generated wallpaper" drop-down
static void update_file_label(void);
static void ensure_wallpaper(void);

static gboolean is_key(const Option *o, const char *group, const char *key) {
	return !strcmp(o->group, group) && !strcmp(o->key, key);
}

// The palette in use follows what was touched last: a preset, the colour count (auto), My palette.
static void set_palette_source(const char *id) {
	const Option *src = settings_find("wallpaper", "palette-source");
	g_autofree char *cur = settings_get_string(app.kf, "wallpaper", "palette-source");
	if (!src || !g_strcmp0(cur, id))
		return;
	char **ids, **labels;
	settings_choices(src, &ids, &labels);
	for (guint i = 0; ids[i]; i++)
		if (!strcmp(ids[i], id)) {
			if (pal_source_dd)
				gtk_drop_down_set_selected(GTK_DROP_DOWN(pal_source_dd), i); // saves, via on_choice
			else
				g_key_file_set_string(app.kf, "wallpaper", "palette-source", id);
		}
	g_strfreev(ids);
	g_strfreev(labels);
}

static void on_spin(GtkSpinButton *spin, gpointer data) {
	if (app.syncing)
		return;
	const Option *o = data;
	if (o->type == OPT_INT)
		g_key_file_set_integer(app.kf, o->group, o->key, gtk_spin_button_get_value_as_int(spin));
	else {
		char buf[G_ASCII_DTOSTR_BUF_SIZE];
		g_key_file_set_value(app.kf, o->group, o->key, g_ascii_formatd(buf, sizeof buf, "%.2f", gtk_spin_button_get_value(spin)));
	}
	if (is_key(o, "wallpaper", "colors"))
		set_palette_source("auto");
	changed(o);
}

static void on_scale(GtkRange *scale, gpointer data) {
	if (app.syncing)
		return;
	const Option *o = data;
	int v = (int)(gtk_range_get_value(scale) + (gtk_range_get_value(scale) < 0 ? -.5 : .5));
	g_key_file_set_integer(app.kf, o->group, o->key, v);
	changed(o);
}

static void on_color(GObject *btn, GParamSpec *ps, gpointer data) {
	if (app.syncing)
		return;
	(void)ps;
	const Option *o = data;
	GdkRGBA c;
	gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(btn), &c);
	int r = (int)(c.red * 255 + .5), g = (int)(c.green * 255 + .5), b = (int)(c.blue * 255 + .5), a = (int)(c.alpha * 255 + .5);
	g_autofree char *hex = a >= 255 ? g_strdup_printf("#%02x%02x%02x", r, g, b) : g_strdup_printf("#%02x%02x%02x%02x", r, g, b, a);
	g_key_file_set_string(app.kf, o->group, o->key, hex);
	changed(o);
}

static void on_choice(GObject *dd, GParamSpec *ps, gpointer data) {
	if (app.syncing)
		return;
	(void)ps;
	const Option *o = data;
	char **ids, **labels;
	settings_choices(o, &ids, &labels);
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (i < g_strv_length(ids)) {
		g_key_file_set_string(app.kf, o->group, o->key, ids[i]);
		if (is_key(o, "wallpaper", "palette"))
			set_palette_source("preset");
		if (is_key(o, "wallpaper", "generated")) {
			update_file_label();
			ensure_wallpaper();
		}
		update_dependents();
		changed(o);
	}
	g_strfreev(ids);
	g_strfreev(labels);
}

static GdkRGBA parse_hex(const char *hex) {
	GdkRGBA c = {0, 0, 0, 1};
	size_t n = strlen(hex);
	if (n == 9) { // gdk_rgba_parse doesn't take #rrggbbaa in GTK 4.8
		g_autofree char *rgb = g_strndup(hex, 7);
		gdk_rgba_parse(&c, rgb);
		c.alpha = g_ascii_strtoull(hex + 7, NULL, 16) / 255.0;
	} else {
		gdk_rgba_parse(&c, hex);
	}
	return c;
}

/// A row: title (+ subtitle) on the left, `control` on the right.
GtkWidget *make_row(const char *title, const char *subtitle, GtkWidget *control) {
	GtkWidget *row = gtk_list_box_row_new();
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_hexpand(v, TRUE);
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	GtkWidget *t = gtk_label_new(title);
	gtk_label_set_xalign(GTK_LABEL(t), 0);
	gtk_label_set_wrap(GTK_LABEL(t), TRUE);
	gtk_box_append(GTK_BOX(v), t);
	if (subtitle) {
		GtkWidget *s = gtk_label_new(subtitle);
		gtk_label_set_xalign(GTK_LABEL(s), 0);
		gtk_label_set_wrap(GTK_LABEL(s), TRUE);
		gtk_widget_add_css_class(s, "subtitle");
		gtk_box_append(GTK_BOX(v), s);
		g_object_set_data(G_OBJECT(row), "subtitle", s); // for rows whose subtitle changes
	}
	gtk_box_append(GTK_BOX(h), v);
	if (control) {
		gtk_widget_set_valign(control, GTK_ALIGN_CENTER);
		gtk_box_append(GTK_BOX(h), control);
	}
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), h);
	sidebar_index_row(row, title, subtitle);
	return row;
}

static char *scale_text(GtkScale *scale, double value, gpointer o) {
	return g_strdup_printf("%d %s", (int)value, ((const Option *)o)->unit);
}

static gboolean on_two_digits(GtkSpinButton *spin, gpointer _) {
	char text[8];
	g_snprintf(text, sizeof text, "%02d", gtk_spin_button_get_value_as_int(spin));
	gtk_editable_set_text(GTK_EDITABLE(spin), text);
	return TRUE;
}

static void on_time(GtkSpinButton *spin, gpointer data) {
	const Option *o = data;
	char text[16];
	g_snprintf(text, sizeof text, "%02d:%02d", gtk_spin_button_get_value_as_int(g_object_get_data(G_OBJECT(spin), "hours")),
		gtk_spin_button_get_value_as_int(g_object_get_data(G_OBJECT(spin), "minutes")));
	g_key_file_set_string(app.kf, o->group, o->key, text);
	changed(o);
}

// Its control shows what it's set to (after the look changed).
static void option_sync(const Option *o) {
	GtkWidget *c = app.controls ? g_hash_table_lookup(app.controls, o) : NULL;
	if (!c)
		return;
	g_autofree char *now = settings_get_string(app.kf, o->group, o->key);
	if (o->type == OPT_BOOL) {
		gtk_switch_set_active(GTK_SWITCH(c), settings_get_bool(app.kf, o->group, o->key));
	} else if (o->type == OPT_INT || o->type == OPT_DOUBLE) {
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(c), settings_get_double(app.kf, o->group, o->key));
	} else if (o->type == OPT_SCALE) {
		gtk_range_set_value(GTK_RANGE(c), settings_get_int(app.kf, o->group, o->key));
	} else if (o->type == OPT_COLOR) {
		GdkRGBA rgba = parse_hex(now ? now : o->def);
		gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(c), &rgba);
	} else if (o->type == OPT_CHOICE) {
		char **ids, **labels;
		settings_choices(o, &ids, &labels);
		for (guint i = 0; ids[i]; i++)
			if (!g_strcmp0(ids[i], now))
				gtk_drop_down_set_selected(GTK_DROP_DOWN(c), i);
		g_strfreev(ids);
		g_strfreev(labels);
	}
}

static GtkWidget *option_row(const Option *o) {
	GtkWidget *control = NULL, *main = NULL; // main: the part with the value, if it's not all of it
	switch (o->type) {
	case OPT_BOOL:
		control = gtk_switch_new();
		gtk_switch_set_active(GTK_SWITCH(control), settings_get_bool(app.kf, o->group, o->key));
		g_signal_connect(control, "notify::active", G_CALLBACK(on_switch), (gpointer)o);
		break;
	case OPT_INT:
	case OPT_DOUBLE: {
		GtkWidget *spin = gtk_spin_button_new_with_range(o->min, o->max, o->step);
		gtk_spin_button_set_digits(GTK_SPIN_BUTTON(spin), o->type == OPT_INT ? 0 : 2);
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), o->type == OPT_INT ? settings_get_int(app.kf, o->group, o->key)
																			 : settings_get_double(app.kf, o->group, o->key));
		g_signal_connect(spin, "value-changed", G_CALLBACK(on_spin), (gpointer)o);
		control = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		main = spin;
		gtk_box_append(GTK_BOX(control), spin);
		if (o->unit) {
			GtkWidget *u = gtk_label_new(o->unit);
			gtk_widget_add_css_class(u, "dim-label");
			gtk_box_append(GTK_BOX(control), u);
		}
		break;
	}
	case OPT_TIME: {
		g_autofree char *now = settings_get_string(app.kf, o->group, o->key);
		control = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		GtkWidget *part[2];
		for (int i = 0; i < 2; i++) {
			part[i] = gtk_spin_button_new_with_range(0, i ? 59 : 23, i ? 5 : 1);
			gtk_spin_button_set_wrap(GTK_SPIN_BUTTON(part[i]), TRUE);
			gtk_spin_button_set_value(GTK_SPIN_BUTTON(part[i]), atoi(now + (i ? 3 : 0)));
			gtk_orientable_set_orientation(GTK_ORIENTABLE(part[i]), GTK_ORIENTATION_HORIZONTAL);
			g_signal_connect(part[i], "output", G_CALLBACK(on_two_digits), NULL);
			if (i)
				gtk_box_append(GTK_BOX(control), gtk_label_new(":"));
			gtk_box_append(GTK_BOX(control), part[i]);
		}
		for (int i = 0; i < 2; i++) {
			g_object_set_data(G_OBJECT(part[i]), "hours", part[0]);
			g_object_set_data(G_OBJECT(part[i]), "minutes", part[1]);
			g_signal_connect(part[i], "value-changed", G_CALLBACK(on_time), (gpointer)o);
		}
		break;
	}
	case OPT_SCALE: {
		GtkWidget *scale = main = new_slider(o->min, o->max, o->step);
		gtk_scale_add_mark(GTK_SCALE(scale), g_ascii_strtod(o->def, NULL), GTK_POS_BOTTOM, NULL);
		gtk_scale_add_mark(GTK_SCALE(scale), g_ascii_strtod(o->def, NULL), GTK_POS_TOP, NULL);
		gtk_range_set_value(GTK_RANGE(scale), settings_get_int(app.kf, o->group, o->key));
		g_signal_connect(scale, "value-changed", G_CALLBACK(on_scale), (gpointer)o);
		if (o->unit) { // the number itself
			gtk_scale_set_draw_value(GTK_SCALE(scale), TRUE);
			gtk_scale_set_value_pos(GTK_SCALE(scale), GTK_POS_LEFT);
			gtk_scale_set_digits(GTK_SCALE(scale), 0);
			gtk_scale_set_format_value_func(GTK_SCALE(scale), scale_text, (gpointer)o, NULL);
			control = scale;
			break;
		}
		control = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		for (int i = 0; i < 2; i++) {
			GtkWidget *l = gtk_label_new(i ? "Fast" : "Slow"); // all of them are speeds
			gtk_widget_add_css_class(l, "dim-label");
			if (i)
				gtk_box_append(GTK_BOX(control), scale);
			gtk_box_append(GTK_BOX(control), l);
		}
		break;
	}
	case OPT_CHOICE: {
		char **ids, **labels;
		settings_choices(o, &ids, &labels);
		control = gtk_drop_down_new_from_strings((const char *const *)labels);
		g_autofree char *cur = settings_get_string(app.kf, o->group, o->key);
		for (guint i = 0; ids[i]; i++)
			if (!g_strcmp0(ids[i], cur))
				gtk_drop_down_set_selected(GTK_DROP_DOWN(control), i);
		g_signal_connect(control, "notify::selected", G_CALLBACK(on_choice), (gpointer)o);
		if (is_key(o, "wallpaper", "palette-source"))
			pal_source_dd = control;
		if (is_key(o, "wallpaper", "generated"))
			generated_dd = control;
		g_strfreev(ids);
		g_strfreev(labels);
		break;
	}
	case OPT_COLOR: {
		g_autofree char *hex = settings_get_string(app.kf, o->group, o->key);
		GdkRGBA c = parse_hex(hex ? hex : o->def);
		control = gtk_color_button_new_with_rgba(&c);
		gtk_color_chooser_set_use_alpha(GTK_COLOR_CHOOSER(control), TRUE);
		g_signal_connect(control, "notify::rgba", G_CALLBACK(on_color), (gpointer)o);
		break;
	}
	}
	if (!app.controls)
		app.controls = g_hash_table_new(NULL, NULL);
	g_hash_table_insert(app.controls, (gpointer)o, main ? main : control);
	GtkWidget *row = make_row(o->label, o->subtitle, control);
	if (o->depends && strchr(o->depends, '=')) {
		add_rule(row, o->depends);
	} else if (o->depends) {
		g_auto(GStrv) parts = g_strsplit(o->depends, ".", 2);
		RowDep *d = g_new0(RowDep, 1);
		d->row = row;
		d->on = settings_find(parts[0], parts[1]);
		if (d->on)
			g_ptr_array_add(app.dependents, d);
		else
			g_free(d);
	}
	return row;
}

GtkWidget *new_list(void) {
	GtkWidget *list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "lnome-list");
	return list;
}

GtkWidget *add_heading(GtkWidget *page, const char *text) {
	GtkWidget *h = gtk_label_new(text);
	gtk_label_set_xalign(GTK_LABEL(h), 0);
	gtk_widget_add_css_class(h, "lnome-heading");
	gtk_box_append(GTK_BOX(page), h);
	return h;
}

// Its heading hides with the list when none of the list's rows are shown.
static void track_section(GtkWidget *list, GtkWidget *heading) {
	g_object_set_data(G_OBJECT(list), "heading", heading);
	g_ptr_array_add(app.sections, list);
}

/// A scrollable page column, centred.
GtkWidget *new_page(GtkWidget **column) {
	GtkWidget *scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	*column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(*column, "lnome-page");
	gtk_widget_set_halign(*column, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(*column, 560, -1);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), *column);
	return scroll;
}

GtkWidget *option_row_of(const char *group, const char *key) {
	g_autofree char *id = g_strdup_printf("%s.%s", group, key);
	return app.rows ? g_hash_table_lookup(app.rows, id) : NULL;
}

// The group whose page it's on: the top bar's options for notifications are with the rest of those.
static const char *option_page(const Option *o) {
	return !strcmp(o->group, "topbar") && !strcmp(o->section, "Notifications") ? "notifications" : o->group;
}

void options_into(GtkWidget *column, const char *group) {
	const char *section = NULL;
	GtkWidget *list = NULL;
	for (size_t i = 0; i < settings_count(); i++) {
		const Option *o = settings_option(i);
		if (strcmp(option_page(o), group))
			continue;
		if (!section || strcmp(section, o->section)) {
			section = o->section;
			GtkWidget *h = add_heading(column, section);
			list = new_list();
			gtk_box_append(GTK_BOX(column), list);
			track_section(list, h);
		}
		GtkWidget *row = option_row(o);
		gtk_list_box_append(GTK_LIST_BOX(list), row);
		if (!app.rows)
			app.rows = g_hash_table_new(g_str_hash, g_str_equal);
		g_hash_table_insert(app.rows, g_strdup_printf("%s.%s", o->group, o->key), row); // as long as the app
	}
	update_dependents(); // a package's page can come at any time
}

static GtkWidget *options_page(const char *group) {
	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);
	options_into(column, group);
	if (!strcmp(group, "mouse"))
		mouse_extras(column);
	if (!strcmp(group, "nowplaying")) {
		add_heading(column, "On the desktop");
		GtkWidget *list = new_list();
		gtk_list_box_append(GTK_LIST_BOX(list), make_row("Now playing widget", "In several styles and sizes", link_button("Widgets", "widgets")));
		gtk_box_append(GTK_BOX(column), list);
	}
	return scroll;
}

// ---- Appearance: lnome's theme, GNOME's keys ---------------------------------------------------
// The theme (lnome-common/theme.h, FHI's file format) colours lnome-shell, lnome's dialogs, niri's
// focus ring (settings.kdl), this window and, while "Use in FHI too" is on, FHI (its settings.ini).
// Picking one also sets GNOME's dark style to match.
//
// The builder (Colours) edits the theme in use. A preset (or a theme from FHI's folder) is first
// copied into ~/.config/lnome/themes as "My <name>", so presets never change; the user's own
// themes are edited in place. Every edit is saved at once: lnome-shell redraws, FHI follows.

enum { TB_PANEL, TB_BG, TB_FG, TB_ACCENT, TB_RED, TB_COLORS };
static const char *const TB_KEYS[TB_COLORS] = {"panel_bg", "window_bg", "window_fg", "accent", "remove"};

static struct {
	GtkCssProvider *css;
	GPtrArray *themes;   // LnomeTheme*, in the order of the drop-down
	GtkWidget *picker;   // the drop-down
	GtkWidget *dark;     // the Dark style switch
	GSettings *iface;
	GtkWidget *color[TB_COLORS];
	GtkWidget *opacity, *radius, *scheme, *name, *delete_row, *copy_note;
	gboolean syncing;    // widgets being set from the theme, not edited
	guint name_id, fhi_id;
} th;

static char *user_theme_dir(void) {
	return g_build_filename(g_get_user_config_dir(), "lnome", "themes", NULL);
}

static char *current_theme_id(void) {
	char *id = g_key_file_get_string(app.kf, "appearance", "theme", NULL);
	if (!id || !*id) {
		g_free(id);
		id = g_strdup(LNOME_THEME_DEFAULT);
	}
	return id;
}

// One of the user's own lnome themes (edited in place)?
static gboolean is_user_theme(const char *path) {
	if (!path)
		return FALSE;
	g_autofree char *dir = user_theme_dir();
	g_autofree char *parent = g_path_get_dirname(path);
	return !g_strcmp0(dir, parent);
}

// "Use in FHI too": on unless switched off.
static gboolean fhi_follows(void) {
	GError *e = NULL;
	gboolean v = g_key_file_get_boolean(app.kf, "appearance", "fhi", &e);
	if (e) {
		g_error_free(e);
		return TRUE;
	}
	return v;
}

// "Use in other apps": on unless switched off.
static gboolean apps_follow(void) {
	GError *e = NULL;
	gboolean v = g_key_file_get_boolean(app.kf, "appearance", "apps", &e);
	if (e) {
		g_error_free(e);
		return TRUE;
	}
	return v;
}

static void sync_apps(void) {
	g_autofree char *id = current_theme_id();
	g_autoptr(GError) err = NULL;
	if (!apps_theme_sync(id, apps_follow(), &err))
		g_warning("other apps' theme: %s", err ? err->message : "not written");
}

static gboolean do_sync_fhi(gpointer data) {
	(void)data;
	th.fhi_id = 0;
	sync_apps();
	if (!fhi_follows())
		return G_SOURCE_REMOVE;
	g_autofree char *id = current_theme_id();
	LnomeTheme t;
	lnome_theme_load(&t, id);
	g_autoptr(GError) err = NULL;
	if (!settings_sync_fhi(t.id, t.path, &err))
		g_warning("FHI's settings: %s", err ? err->message : "not written");
	lnome_theme_clear(&t);
	return G_SOURCE_REMOVE;
}

// This window in theme `id` (from app.kf, so before it's saved too).
static void apply_theme(void) {
	g_autofree char *id = current_theme_id();
	LnomeTheme t;
	lnome_theme_load(&t, id);
	g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", t.dark, NULL);
	g_autofree char *css = lnome_theme_gtk_css(&t);
	if (!th.css) {
		th.css = gtk_css_provider_new();
		// Under the window's own CSS, above GTK's theme and ~/.config/gtk-4.0/gtk.css (LNOME_CSS_PRIORITY).
		gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(th.css),
			LNOME_CSS_PRIORITY);
		// GTK's own theme, whatever GNOME's gtk-theme says (see lnome_theme_pin_gtk in dialog-style.h).
		g_object_set(gtk_settings_get_default(), "gtk-theme-name", "Adwaita", NULL);
	}
	gtk_css_provider_load_from_data(th.css, css, -1);
	lnome_theme_clear(&t);
}

// After any theme change: this window, settings.ini (lnome-shell and niri follow it), FHI.
static void theme_applied(void) {
	apply_theme();
	if (app.save_id)
		g_source_remove(app.save_id);
	app.save_id = g_timeout_add(250, do_save, NULL);
	if (th.fhi_id)
		g_source_remove(th.fhi_id);
	th.fhi_id = g_timeout_add(300, do_sync_fhi, NULL);
}

// GNOME's dark style (other apps) to match the theme.
static void match_gnome_style(gboolean dark) {
	if (th.iface)
		g_settings_set_string(th.iface, "color-scheme", dark ? "prefer-dark" : "default");
	if (th.dark)
		gtk_switch_set_active(GTK_SWITCH(th.dark), dark);
}

// The drop-down from the theme files again (after a copy, rename or delete).
static void picker_refresh(void) {
	if (!th.picker)
		return;
	g_autofree char *cur = current_theme_id();
	if (th.themes)
		g_ptr_array_unref(th.themes);
	th.themes = lnome_theme_list();
	GtkStringList *names = gtk_string_list_new(NULL);
	guint sel = GTK_INVALID_LIST_POSITION;
	for (guint i = 0; i < th.themes->len; i++) {
		const LnomeTheme *t = g_ptr_array_index(th.themes, i);
		gtk_string_list_append(names, t->name);
		if (!g_strcmp0(t->id, cur))
			sel = i;
	}
	th.syncing = TRUE;
	gtk_drop_down_set_model(GTK_DROP_DOWN(th.picker), G_LIST_MODEL(names));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(th.picker), sel);
	th.syncing = FALSE;
	g_object_unref(names);
}

// The builder's rows show the theme in use.
static void theme_to_widgets(void) {
	if (!th.name)
		return;
	g_autofree char *id = current_theme_id();
	LnomeTheme t;
	lnome_theme_load(&t, id);
	const guint8 *c[TB_COLORS] = {t.panel, t.bg, t.fg, t.accent, t.red};
	th.syncing = TRUE;
	for (int i = 0; i < TB_COLORS; i++) {
		GdkRGBA rgba = {c[i][0] / 255.0, c[i][1] / 255.0, c[i][2] / 255.0, 1};
		gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(th.color[i]), &rgba);
	}
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(th.opacity), t.opacity);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(th.radius), t.radius >= 0 ? t.radius : 8);
	gtk_drop_down_set_selected(GTK_DROP_DOWN(th.scheme), t.dark ? 0 : 1);
	gtk_editable_set_text(GTK_EDITABLE(th.name), t.name);
	gboolean own = is_user_theme(t.path);
	gtk_widget_set_visible(th.delete_row, own);
	gtk_widget_set_visible(th.copy_note, !own);
	th.syncing = FALSE;
	lnome_theme_clear(&t);
}

// Is it the theme of the other look (day, night) too?
static gboolean other_look_has(const char *id) {
	gboolean day = !strcmp(settings_look(app.kf), "day");
	g_autofree char *other = g_key_file_get_string(app.kf, day ? "look night" : "look day", "appearance.theme", NULL);
	return !g_strcmp0(other, id);
}

// The file edits go to: the theme in use if it's the user's own, else a new copy of it ("my-nord").
// One that the other look has too is copied as well, or that one would change with it.
static char *editable_theme_path(void) {
	g_autofree char *id = current_theme_id();
	LnomeTheme t;
	lnome_theme_load(&t, id);
	gboolean shared = is_user_theme(t.path);
	if (shared && !other_look_has(id)) {
		char *p = g_strdup(t.path);
		lnome_theme_clear(&t);
		return p;
	}
	g_autofree char *dir = user_theme_dir();
	g_mkdir_with_parents(dir, 0755);
	char *path = NULL;
	g_autofree char *new_id = NULL;
	for (int n = 1;; n++) {
		g_free(new_id);
		g_autofree char *base = shared ? g_strdup_printf("%s-%s", t.id, settings_look(app.kf)) : g_strdup_printf("my-%s", t.id);
		new_id = n == 1 ? g_strdup(base) : g_strdup_printf("%s-%d", base, n);
		LnomeTheme other;
		gboolean taken = lnome_theme_load(&other, new_id);
		lnome_theme_clear(&other);
		if (!taken)
			break;
	}
	g_autofree char *file = g_strconcat(new_id, ".ini", NULL);
	path = g_build_filename(dir, file, NULL);
	// Everything the original has (FHI's terminal colours too); the edited keys are set after this.
	g_autoptr(GKeyFile) kf = g_key_file_new();
	if (t.path)
		g_key_file_load_from_file(kf, t.path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	g_autofree char *name = shared ? g_strdup_printf("%s (%s)", t.name, settings_look(app.kf)) : g_strdup_printf("My %s", t.name);
	g_key_file_set_string(kf, "theme", "name", name);
	g_key_file_save_to_file(kf, path, NULL);
	g_key_file_set_string(app.kf, "appearance", "theme", new_id);
	lnome_theme_clear(&t);
	picker_refresh();
	return path;
}

// A colour, see-through, corners or style changed: all of them into the theme file.
static void builder_write(void) {
	if (th.syncing)
		return;
	g_autofree char *path = editable_theme_path();
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	for (int i = 0; i < TB_COLORS; i++) {
		GdkRGBA c;
		gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(th.color[i]), &c);
		guint8 rgb[3] = {(guint8)(c.red * 255 + 0.5), (guint8)(c.green * 255 + 0.5), (guint8)(c.blue * 255 + 0.5)};
		char hex[8];
		lnome_theme_hex(rgb, hex);
		g_key_file_set_string(kf, "theme", TB_KEYS[i], hex);
	}
	gboolean dark = gtk_drop_down_get_selected(GTK_DROP_DOWN(th.scheme)) == 0;
	g_key_file_set_string(kf, "theme", "scheme", dark ? "dark" : "light");
	g_key_file_set_integer(kf, "theme", "radius", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(th.radius)));
	int op = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(th.opacity));
	if (op >= 100)
		g_key_file_remove_key(kf, "theme", "opacity", NULL);
	else
		g_key_file_set_integer(kf, "theme", "opacity", op);
	g_autoptr(GError) err = NULL;
	if (!g_key_file_save_to_file(kf, path, &err))
		g_warning("theme %s: %s", path, err->message);
	theme_to_widgets();
	match_gnome_style(dark);
	theme_applied();
}

static void on_builder_color(GObject *o, GParamSpec *ps, gpointer data) {
	(void)o, (void)ps, (void)data;
	builder_write();
}

static void on_builder_spin(GtkSpinButton *s, gpointer data) {
	(void)s, (void)data;
	builder_write();
}

static gboolean name_commit(gpointer data) {
	(void)data;
	th.name_id = 0;
	g_autofree char *name = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(th.name))));
	if (!*name)
		return G_SOURCE_REMOVE;
	g_autofree char *path = editable_theme_path();
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	g_key_file_set_string(kf, "theme", "name", name);
	g_key_file_save_to_file(kf, path, NULL);
	picker_refresh();
	th.syncing = TRUE; // the copy note and Delete row; keep the text as typed
	gtk_widget_set_visible(th.delete_row, TRUE);
	gtk_widget_set_visible(th.copy_note, FALSE);
	th.syncing = FALSE;
	theme_applied();
	return G_SOURCE_REMOVE;
}

static void on_builder_name(GtkEditable *e, gpointer data) {
	(void)e, (void)data;
	if (th.syncing)
		return;
	if (th.name_id)
		g_source_remove(th.name_id);
	th.name_id = g_timeout_add(700, name_commit, NULL);
}

static void on_theme_delete(GtkButton *b, gpointer data) {
	(void)b, (void)data;
	g_autofree char *id = current_theme_id();
	LnomeTheme t;
	lnome_theme_load(&t, id);
	if (is_user_theme(t.path) && g_unlink(t.path) != 0)
		g_warning("cannot delete %s: %s", t.path, g_strerror(errno));
	lnome_theme_clear(&t);
	g_key_file_set_string(app.kf, "appearance", "theme", LNOME_THEME_DEFAULT);
	picker_refresh();
	theme_to_widgets();
	match_gnome_style(TRUE);
	theme_applied();
}

static void on_apps_follow(GObject *sw, GParamSpec *ps, gpointer data) {
	(void)ps, (void)data;
	if (th.syncing)
		return;
	g_key_file_set_boolean(app.kf, "appearance", "apps", gtk_switch_get_active(GTK_SWITCH(sw)));
	theme_applied();
}

static void on_fhi_follow(GObject *sw, GParamSpec *ps, gpointer data) {
	(void)ps, (void)data;
	if (th.syncing)
		return;
	g_key_file_set_boolean(app.kf, "appearance", "fhi", gtk_switch_get_active(GTK_SWITCH(sw)));
	theme_applied();
}

static void on_theme(GObject *dd, GParamSpec *ps, gpointer data) {
	(void)ps;
	(void)data;
	if (th.syncing)
		return;
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (!th.themes || i >= th.themes->len)
		return;
	const LnomeTheme *t = g_ptr_array_index(th.themes, i);
	g_autofree char *cur = current_theme_id();
	if (!g_strcmp0(cur, t->id))
		return;
	g_key_file_set_string(app.kf, "appearance", "theme", t->id);
	gboolean dark = t->dark;
	theme_to_widgets();
	match_gnome_style(dark);
	theme_applied();
}

static void on_themes_folder(GtkButton *b, gpointer data) {
	(void)data;
	g_autofree char *dir = g_build_filename(g_get_user_config_dir(), "lnome", "themes", NULL);
	g_mkdir_with_parents(dir, 0755);
	g_autofree char *uri = g_filename_to_uri(dir, NULL, NULL);
	gtk_show_uri(GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(b))), uri, GDK_CURRENT_TIME);
}

static void on_dark(GObject *sw, GParamSpec *ps, gpointer data) {
	(void)ps;
	GSettings *gs = data;
	g_settings_set_string(gs, "color-scheme", gtk_switch_get_active(GTK_SWITCH(sw)) ? "prefer-dark" : "default");
}

// ---- Wallpaper ------------------------------------------------------------------------------
// lnome-wallpaper watches settings.ini, so changes apply by themselves; this page only makes
// sure it runs (it exits quietly if it already does) and shows what it costs.

static struct {
	GtkWidget *file_label;
} wp;

static void ensure_wallpaper(void) {
	// The old swaybg-based wallpaper (before lnome-wallpaper) would sit on top.
	const char *pk[] = {"pkill", "-x", "swaybg", NULL};
	g_spawn_sync(NULL, (char **)pk, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		NULL, NULL, NULL, NULL, NULL, NULL);
	const char *argv[] = {"setsid", "-f", "lnome-wallpaper", NULL};
	spawn_detached(argv);
}

static void update_file_label(void) {
	if (!wp.file_label)
		return;
	g_autofree char *file = g_key_file_get_string(app.kf, "wallpaper", "file", NULL);
	g_autofree char *gen = g_key_file_get_string(app.kf, "wallpaper", "generated", NULL);
	const Option *go = settings_find("wallpaper", "generated");
	if (go && gen && *gen && g_strcmp0(gen, "none")) {
		char **ids, **labels;
		settings_choices(go, &ids, &labels);
		for (guint i = 0; ids[i]; i++)
			if (!g_strcmp0(ids[i], gen)) {
				g_autofree char *t = g_strdup_printf("%s (generated)", labels[i]);
				gtk_label_set_text(GTK_LABEL(wp.file_label), t);
			}
		g_strfreev(ids);
		g_strfreev(labels);
	} else if (file && *file) {
		g_autofree char *base = g_path_get_basename(file);
		gtk_label_set_text(GTK_LABEL(wp.file_label), base);
	} else {
		gtk_label_set_text(GTK_LABEL(wp.file_label), "The system's default picture");
	}
}

// The picture goes behind the hands: it doesn't replace them.
static gboolean shown_behind_hands(void) {
	g_autofree char *gen = settings_get_string(app.kf, "wallpaper", "generated");
	g_autofree char *behind = settings_get_string(app.kf, "wallpaper", "hands-background");
	return !g_strcmp0(gen, "hands") && !g_strcmp0(behind, "picture");
}

static void set_wallpaper_file(const char *path) {
	if (!shown_behind_hands()) {
		g_key_file_set_string(app.kf, "wallpaper", "generated", "none");
		if (generated_dd)
			gtk_drop_down_set_selected(GTK_DROP_DOWN(generated_dd), 0);
	}
	update_dependents();
	if (path)
		g_key_file_set_string(app.kf, "wallpaper", "file", path);
	else
		g_key_file_remove_key(app.kf, "wallpaper", "file", NULL);
	update_file_label();
	changed(settings_find("wallpaper", "style"));
	ensure_wallpaper();
}

// Wallpapers live in ~/.local/share/backgrounds, the folder other desktops use too. A picture
// chosen from elsewhere is copied there; the page shows what's in it.
#define THUMB_W 160
#define THUMB_H 90

static GtkWidget *gallery;
static void gallery_fill(void);

static char *wallpaper_dir(void) {
	char *dir = g_build_filename(g_get_user_data_dir(), "backgrounds", NULL);
	g_mkdir_with_parents(dir, 0755);
	return dir;
}

static gboolean same_contents(GFile *a, GFile *b) {
	g_autoptr(GFileInputStream) x = g_file_read(a, NULL, NULL), y = g_file_read(b, NULL, NULL);
	if (!x || !y)
		return FALSE;
	enum { CHUNK = 1 << 16 };
	g_autofree char *p = g_malloc(CHUNK), *q = g_malloc(CHUNK);
	for (;;) {
		gsize n, m;
		if (!g_input_stream_read_all(G_INPUT_STREAM(x), p, CHUNK, &n, NULL, NULL)
			|| !g_input_stream_read_all(G_INPUT_STREAM(y), q, CHUNK, &m, NULL, NULL) || n != m || memcmp(p, q, n))
			return FALSE;
		if (n < CHUNK)
			return TRUE;
	}
}

// In a thread: copies the picture into the folder under a free name; returns where it is.
static void add_wallpaper_thread(GTask *task, gpointer src, gpointer data, GCancellable *c) {
	g_autofree char *dir = wallpaper_dir();
	g_autoptr(GFile) folder = g_file_new_for_path(dir);
	GFile *file = data;
	if (g_file_has_prefix(file, folder)) {
		g_task_return_pointer(task, g_file_get_path(file), g_free);
		return;
	}
	g_autofree char *base = g_file_get_basename(file);
	char *dot = strrchr(base, '.');
	g_autofree char *ext = g_strdup(dot && dot != base ? dot : "");
	if (dot && dot != base)
		*dot = '\0';
	for (int n = 1;; n++) {
		g_autofree char *name = n == 1 ? g_strconcat(base, ext, NULL) : g_strdup_printf("%s (%d)%s", base, n, ext);
		g_autoptr(GFile) to = g_file_get_child(folder, name);
		GError *err = NULL;
		gboolean ok = g_file_copy(file, to, G_FILE_COPY_TARGET_DEFAULT_PERMS, NULL, NULL, NULL, &err);
		if (!ok && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_EXISTS)) {
			g_clear_error(&err);
			if (!same_contents(file, to))
				continue;
			ok = TRUE; // already added
		}
		if (ok)
			g_task_return_pointer(task, g_file_get_path(to), g_free);
		else
			g_task_return_error(task, err);
		return;
	}
}

static void on_wallpaper_added(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GError) err = NULL;
	g_autofree char *path = g_task_propagate_pointer(G_TASK(res), &err);
	if (!path) { // a full disk, say: use it from where it is
		g_autofree char *msg = g_strdup_printf("Couldn't copy the picture to the wallpaper folder: %s", err->message);
		show_banner(msg, FALSE);
		path = g_file_get_path(g_task_get_task_data(G_TASK(res)));
	}
	if (path)
		set_wallpaper_file(path);
	gallery_fill();
}

static void add_wallpaper(GFile *file) {
	GTask *task = g_task_new(NULL, NULL, on_wallpaper_added, NULL);
	g_task_set_task_data(task, g_object_ref(file), g_object_unref);
	g_task_run_in_thread(task, add_wallpaper_thread);
	g_object_unref(task);
}

static void thumb_thread(GTask *task, gpointer src, gpointer path, GCancellable *c) {
	GError *err = NULL;
	int w, h;
	if (!gdk_pixbuf_get_file_info(path, &w, &h) || w < 1 || h < 1) {
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	// Twice the size (for scaled screens), filling the box; what sticks out is cut off.
	double k = MAX(2.0 * THUMB_W / w, 2.0 * THUMB_H / h);
	w = MAX((int)(w * k + 0.5), 2 * THUMB_W), h = MAX((int)(h * k + 0.5), 2 * THUMB_H);
	g_autoptr(GdkPixbuf) pb = gdk_pixbuf_new_from_file_at_scale(path, w, h, FALSE, &err);
	if (!pb) {
		g_task_return_error(task, err);
		return;
	}
	g_autoptr(GdkPixbuf) part = gdk_pixbuf_new_subpixbuf(pb, (w - 2 * THUMB_W) / 2, (h - 2 * THUMB_H) / 2, 2 * THUMB_W, 2 * THUMB_H);
	g_task_return_pointer(task, gdk_pixbuf_copy(part), g_object_unref);
}

static void on_thumb(GObject *picture, GAsyncResult *res, gpointer _) {
	g_autoptr(GdkPixbuf) pb = g_task_propagate_pointer(G_TASK(res), NULL);
	if (!pb)
		return; // a video: just its name
	g_autoptr(GdkTexture) t = gdk_texture_new_for_pixbuf(pb);
	gtk_picture_set_paintable(GTK_PICTURE(picture), GDK_PAINTABLE(t));
}

static void on_gallery_pick(GtkFlowBox *box, GtkFlowBoxChild *child, gpointer _) {
	const char *path = g_object_get_data(G_OBJECT(child), "path");
	if (path)
		set_wallpaper_file(path);
}

static int by_name(gconstpointer a, gconstpointer b) {
	return g_utf8_collate(*(char *const *)a, *(char *const *)b);
}

static void gallery_fill(void) {
	if (!gallery)
		return;
	GtkWidget *old;
	while ((old = gtk_widget_get_first_child(gallery)))
		gtk_flow_box_remove(GTK_FLOW_BOX(gallery), old);
	g_autofree char *dir = wallpaper_dir();
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	const char *n;
	while (d && (n = g_dir_read_name(d))) {
		g_autofree char *type = g_content_type_guess(n, NULL, 0, NULL);
		g_autofree char *mime = g_content_type_get_mime_type(type);
		if (*n != '.' && mime && (g_str_has_prefix(mime, "image/") || g_str_has_prefix(mime, "video/")))
			g_ptr_array_add(names, g_strdup(n));
	}
	g_ptr_array_sort(names, by_name);
	for (guint i = 0; i < names->len; i++) {
		char *path = g_build_filename(dir, names->pdata[i], NULL);
		GtkWidget *pic = gtk_picture_new();
		gtk_picture_set_can_shrink(GTK_PICTURE(pic), TRUE);
		gtk_widget_set_size_request(pic, THUMB_W, THUMB_H);
		gtk_widget_set_halign(pic, GTK_ALIGN_CENTER);
		gtk_widget_set_overflow(pic, GTK_OVERFLOW_HIDDEN);
		gtk_widget_add_css_class(pic, "lnome-thumb");
		GtkWidget *label = gtk_label_new(names->pdata[i]);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
		gtk_label_set_max_width_chars(GTK_LABEL(label), 18);
		gtk_widget_add_css_class(label, "subtitle");
		GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
		gtk_box_append(GTK_BOX(v), pic);
		gtk_box_append(GTK_BOX(v), label);
		GtkWidget *child = gtk_flow_box_child_new();
		gtk_flow_box_child_set_child(GTK_FLOW_BOX_CHILD(child), v);
		gtk_widget_set_tooltip_text(child, names->pdata[i]);
		g_object_set_data_full(G_OBJECT(child), "path", path, g_free);
		gtk_flow_box_append(GTK_FLOW_BOX(gallery), child);
		GTask *task = g_task_new(pic, NULL, on_thumb, NULL);
		g_task_set_task_data(task, g_strdup(path), g_free);
		g_task_run_in_thread(task, thumb_thread);
		g_object_unref(task);
	}
	if (!names->len) {
		GtkWidget *none = gtk_label_new("No pictures yet: add one with \"Add a picture\" above");
		gtk_widget_add_css_class(none, "dim-label");
		gtk_flow_box_append(GTK_FLOW_BOX(gallery), none);
	}
}

static void on_gallery_map(GtkWidget *w, gpointer _) {
	gallery_fill(); // files may have come or gone
}

static void on_wallpaper_folder(GtkButton *b, gpointer _) {
	g_autofree char *dir = wallpaper_dir();
	const char *argv[] = {"xdg-open", dir, NULL};
	spawn_detached(argv);
}

static void on_wallpaper_chosen(GtkNativeDialog *d, int response, gpointer _) {
	if (response == GTK_RESPONSE_ACCEPT) {
		g_autoptr(GFile) f = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(d));
		add_wallpaper(f);
	}
	g_object_unref(d);
}

// GTK's own dialog, when the portal can't.
static void choose_wallpaper_gtk(void) {
	GtkFileChooserNative *d = gtk_file_chooser_native_new("Choose a Picture or Video", app.window,
		GTK_FILE_CHOOSER_ACTION_OPEN, "_Choose", "_Cancel");
	GtkFileFilter *f = gtk_file_filter_new();
	gtk_file_filter_set_name(f, "Pictures, animations and videos");
	gtk_file_filter_add_mime_type(f, "image/*");
	gtk_file_filter_add_mime_type(f, "video/*");
	gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(d), f);
	g_object_unref(f);
	g_signal_connect(d, "response", G_CALLBACK(on_wallpaper_chosen), NULL);
	gtk_native_dialog_show(GTK_NATIVE_DIALOG(d));
}

// The desktop portal asks for the file, with lnome's file manager (lnome-portal/chooser.c). GTK
// only goes there by itself inside a sandbox.
static guint choosing; // the subscription to the portal's answer, 0 = not asking

static void choosing_done(GDBusConnection *bus) {
	g_dbus_connection_signal_unsubscribe(bus, choosing);
	choosing = 0;
}

static void on_portal_file(GDBusConnection *bus, const char *sender, const char *path, const char *iface,
	const char *signal, GVariant *params, gpointer _) {
	guint32 response;
	g_autoptr(GVariant) results = NULL;
	g_variant_get(params, "(u@a{sv})", &response, &results);
	choosing_done(bus);
	g_autofree const char **uris = NULL;
	if (response == 0 && g_variant_lookup(results, "uris", "^a&s", &uris) && uris[0]) {
		g_autoptr(GFile) f = g_file_new_for_uri(uris[0]);
		add_wallpaper(f);
	} else if (response > 1) { // not cancelled: it couldn't
		choose_wallpaper_gtk();
	}
}

static void on_portal_called(GObject *bus, GAsyncResult *res, gpointer _) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(bus), res, &err);
	if (v || !choosing)
		return; // the answer comes as a signal
	g_warning("file chooser portal: %s", err->message);
	choosing_done(G_DBUS_CONNECTION(bus));
	choose_wallpaper_gtk();
}

static void on_choose_wallpaper(GtkButton *b, gpointer _) {
	if (choosing)
		return;
	GDBusConnection *bus = g_application_get_dbus_connection(g_application_get_default());
	if (!bus) {
		choose_wallpaper_gtk();
		return;
	}
	// The request's object path is known beforehand, so the answer can't be missed.
	static guint n;
	g_autofree char *token = g_strdup_printf("lnome%u", ++n);
	g_autofree char *me = g_strdup(g_dbus_connection_get_unique_name(bus) + 1);
	g_strdelimit(me, ".", '_');
	g_autofree char *path = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s", me, token);
	choosing = g_dbus_connection_signal_subscribe(bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request",
		"Response", path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_portal_file, NULL, NULL);
	GVariantBuilder o;
	g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&o, "{sv}", "handle_token", g_variant_new_string(token));
	g_variant_builder_add(&o, "{sv}", "filters",
		g_variant_new_parsed("[('Pictures and videos', [(uint32 1, 'image/*'), (1, 'video/*')]), ('All files', [(0, '*')])]"));
	g_dbus_connection_call(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
		"org.freedesktop.portal.FileChooser", "OpenFile", g_variant_new("(ssa{sv})", "", "Choose a Picture or Video", &o),
		G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_portal_called, NULL);
}

// "My palette": colour swatches saved as [wallpaper] custom-palette = #rrggbb;#rrggbb;…
static struct {
	GtkWidget *flow;
	GtkWidget *status;
} pe;

static void palette_save(void) {
	GString *s = g_string_new(NULL);
	for (GtkWidget *c = gtk_widget_get_first_child(pe.flow); c; c = gtk_widget_get_next_sibling(c)) {
		GtkWidget *btn = gtk_flow_box_child_get_child(GTK_FLOW_BOX_CHILD(c));
		GdkRGBA rgba;
		gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(btn), &rgba);
		g_string_append_printf(s, "%s#%02x%02x%02x", s->len ? ";" : "", (int)(rgba.red * 255 + 0.5),
			(int)(rgba.green * 255 + 0.5), (int)(rgba.blue * 255 + 0.5));
	}
	if (s->len)
		g_key_file_set_string(app.kf, "wallpaper", "custom-palette", s->str);
	else
		g_key_file_remove_key(app.kf, "wallpaper", "custom-palette", NULL);
	g_string_free(s, TRUE);
	set_palette_source("custom");
	changed(settings_find("wallpaper", "palette-source"));
}

static void on_swatch(GObject *b, GParamSpec *ps, gpointer _) {
	palette_save();
}

static void palette_add(const char *hex) {
	GdkRGBA c = parse_hex(hex);
	GtkWidget *b = gtk_color_button_new_with_rgba(&c);
	gtk_color_chooser_set_use_alpha(GTK_COLOR_CHOOSER(b), FALSE);
	g_signal_connect(b, "notify::rgba", G_CALLBACK(on_swatch), NULL);
	gtk_flow_box_append(GTK_FLOW_BOX(pe.flow), b);
}

static void palette_fill(const char *list) {
	GtkWidget *c;
	while ((c = gtk_widget_get_first_child(pe.flow)))
		gtk_flow_box_remove(GTK_FLOW_BOX(pe.flow), c);
	g_auto(GStrv) parts = g_strsplit_set(list ? list : "", ";, \n", -1);
	for (char **p = parts; *p; p++)
		if (strlen(*p) == 7 && (*p)[0] == '#')
			palette_add(*p);
}

static void on_palette_add(GtkButton *b, gpointer _) {
	GtkWidget *last = gtk_widget_get_last_child(pe.flow);
	g_autofree char *hex = g_strdup("#808080");
	if (last) { // a lighter take on the last colour, to edit from
		GdkRGBA c;
		gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(gtk_flow_box_child_get_child(GTK_FLOW_BOX_CHILD(last))), &c);
		g_free(hex);
		hex = g_strdup_printf("#%02x%02x%02x", (int)(c.red * 191 + 64), (int)(c.green * 191 + 64), (int)(c.blue * 191 + 64));
	}
	palette_add(hex);
	palette_save();
}

static void on_palette_remove(GtkButton *b, gpointer _) {
	GtkWidget *last = gtk_widget_get_last_child(pe.flow);
	if (last) {
		gtk_flow_box_remove(GTK_FLOW_BOX(pe.flow), last);
		palette_save();
	}
}

static void on_palette_from_auto(GtkButton *b, gpointer _) {
	// lnome-wallpaper writes the last palette it built from a picture here.
	g_autofree char *path = g_build_filename(g_get_user_state_dir(), "lnome", "wallpaper", "palette-auto.txt", NULL);
	g_autofree char *list = NULL;
	if (!g_file_get_contents(path, &list, NULL, NULL)) {
		gtk_label_set_text(GTK_LABEL(pe.status),
			"No automatic palette yet: pick \"The picture itself\" with Dithered style first.");
		return;
	}
	palette_fill(list);
	palette_save();
	gtk_label_set_text(GTK_LABEL(pe.status), "Copied. Click a colour to change it.");
}

static void palette_editor(GtkWidget *column) {
	GtkWidget *h = add_heading(column, "My palette");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	track_section(list, h);

	GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *from = gtk_button_new_with_label("Copy the automatic palette");
	g_signal_connect(from, "clicked", G_CALLBACK(on_palette_from_auto), NULL);
	GtkWidget *add = gtk_button_new_from_icon_name("list-add-symbolic");
	gtk_widget_set_tooltip_text(add, "Add a colour");
	g_signal_connect(add, "clicked", G_CALLBACK(on_palette_add), NULL);
	GtkWidget *rm = gtk_button_new_from_icon_name("list-remove-symbolic");
	gtk_widget_set_tooltip_text(rm, "Remove the last colour");
	g_signal_connect(rm, "clicked", G_CALLBACK(on_palette_remove), NULL);
	gtk_box_append(GTK_BOX(buttons), from);
	gtk_box_append(GTK_BOX(buttons), rm);
	gtk_box_append(GTK_BOX(buttons), add);
	pe.status = gtk_label_new(NULL);
	gtk_widget_add_css_class(pe.status, "dim-label");
	gtk_label_set_wrap(GTK_LABEL(pe.status), TRUE);
	gtk_label_set_xalign(GTK_LABEL(pe.status), 0);
	GtkWidget *row = make_row("Colours", "Editing these switches \"Colours from\" to My palette. Click a colour to change it", buttons);
	gtk_list_box_append(GTK_LIST_BOX(list), row);
	add_rule(row, "wallpaper.style=dither&wallpaper.palette-source=custom|wallpaper.style=ascii&wallpaper.ascii-color=palette&wallpaper.palette-source=custom");

	pe.flow = gtk_flow_box_new();
	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(pe.flow), GTK_SELECTION_NONE);
	gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(pe.flow), 16);
	gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(pe.flow), 4);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_set_margin_start(box, 12), gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_margin_top(box, 6), gtk_widget_set_margin_bottom(box, 6);
	gtk_box_append(GTK_BOX(box), pe.flow);
	gtk_box_append(GTK_BOX(box), pe.status);
	GtkWidget *frow = gtk_list_box_row_new();
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(frow), FALSE);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(frow), box);
	gtk_list_box_append(GTK_LIST_BOX(list), frow);
	add_rule(frow, "wallpaper.style=dither&wallpaper.palette-source=custom|wallpaper.style=ascii&wallpaper.ascii-color=palette&wallpaper.palette-source=custom");

	g_autofree char *cur = g_key_file_get_string(app.kf, "wallpaper", "custom-palette", NULL);
	palette_fill(cur);
	if (!cur)
		gtk_label_set_text(GTK_LABEL(pe.status), "Empty: start from the automatic palette, or add colours with +.");
}

// ---- day and night ---------------------------------------------------------------------------
// The theme and the wallpaper can be others while Night Light is on. lnome-nightlight leaves a file
// that says "1" at night, "0" by day; when it changes, so does the look (settings_look_set). In
// between, the Day and Night buttons show either.

static struct {
	GFileMonitor *monitor;
	char *path;
	GtkWidget *button[2][2]; // page; day, night
	gboolean syncing;
} look;

static void look_buttons(void) {
	gboolean night = !strcmp(settings_look(app.kf), "night");
	look.syncing = TRUE;
	for (int p = 0; p < 2; p++)
		if (look.button[p][0])
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(look.button[p][night]), TRUE);
	look.syncing = FALSE;
}

static gboolean theme_is_dark(void) {
	g_autofree char *id = current_theme_id();
	LnomeTheme t;
	lnome_theme_load(&t, id);
	gboolean dark = t.dark;
	lnome_theme_clear(&t);
	return dark;
}

// The window shows what the settings say now.
static void show_settings(void) {
	app.syncing = TRUE;
	for (size_t i = 0; i < settings_count(); i++)
		option_sync(settings_option(i));
	if (pe.flow) {
		g_autofree char *palette = g_key_file_get_string(app.kf, "wallpaper", "custom-palette", NULL);
		palette_fill(palette);
	}
	app.syncing = FALSE;
	update_file_label();
	picker_refresh();
	theme_to_widgets();
	update_dependents();
	look_buttons();
	shortcuts_show();
	keyboard_show();
	theme_applied();
}

static void look_go(const char *to) {
	gboolean dark = theme_is_dark();
	if (!settings_look_set(app.kf, to))
		return;
	show_settings();
	if (theme_is_dark() != dark)
		match_gnome_style(!dark);
	ensure_wallpaper();
}

static void look_follow(void) {
	gboolean wanted = settings_get_bool(app.kf, "nightlight", "enabled") && settings_get_bool(app.kf, "nightlight", "look");
	g_autofree char *text = NULL;
	if (wanted && !g_file_get_contents(look.path, &text, NULL, NULL))
		return; // lnome-nightlight hasn't said yet
	look_go(wanted && text[0] == '1' ? "night" : "day");
}

static void on_look_file(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent e, gpointer _) {
	if (e != G_FILE_MONITOR_EVENT_DELETED)
		look_follow();
}

// niri's title bar goes by some settings of GTK's (settings_generate_kdl).
static void on_title_bar_setting(GSettings *gs, const char *key, gpointer _) {
	settings_write_kdl(app.kf, NULL);
}

static void title_bar_follow(const char *schema, const char *key) {
	if (!gsettings_has(schema, key))
		return;
	GSettings *gs = g_settings_new(schema); // as long as the app
	g_autofree char *signal = g_strconcat("changed::", key, NULL);
	g_free(g_settings_get_string(gs, key)); // it only says "changed" of keys that were read
	g_signal_connect(gs, signal, G_CALLBACK(on_title_bar_setting), NULL);
}

// Also without a window. `login`: the first time.
static void look_start(gboolean login) {
	static gboolean started;
	if (started)
		return;
	started = TRUE;
	if (!th.iface)
		th.iface = g_settings_new("org.gnome.desktop.interface"); // lives as long as the app
	title_bar_follow("org.gnome.desktop.wm.preferences", "button-layout");
	title_bar_follow("org.gnome.desktop.interface", "font-name");
	const char *display = g_getenv("WAYLAND_DISPLAY");
	g_autofree char *base = g_path_get_basename(display && *display ? display : "wayland-0");
	g_autofree char *name = g_strdup_printf("lnome-night-%s", base);
	look.path = g_build_filename(g_get_user_runtime_dir(), name, NULL);
	if (login) { // the files match the theme in use (they could be from before an update)
		sync_apps();
		settings_write_kdl(app.kf, NULL);
	}
	g_autoptr(GFile) file = g_file_new_for_path(look.path);
	look.monitor = g_file_monitor_file(file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
	if (look.monitor)
		g_signal_connect(look.monitor, "changed", G_CALLBACK(on_look_file), NULL);
	look_follow();
}

static void on_look_button(GtkToggleButton *b, gpointer to) {
	if (!look.syncing && gtk_toggle_button_get_active(b))
		look_go(to);
}

// At the top of the Appearance (0) and Wallpaper (1) pages.
static void look_bar(GtkWidget *column, int page) {
	GtkWidget *list = new_list();
	gtk_widget_set_margin_top(list, 12);
	gtk_box_append(GTK_BOX(column), list);
	track_section(list, NULL);
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(h, "linked");
	for (int i = 0; i < 2; i++) {
		look.button[page][i] = gtk_toggle_button_new_with_label(i ? "Night" : "Day");
		if (i)
			gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(look.button[page][1]), GTK_TOGGLE_BUTTON(look.button[page][0]));
		gtk_box_append(GTK_BOX(h), look.button[page][i]);
	}
	look_buttons();
	for (int i = 0; i < 2; i++)
		g_signal_connect(look.button[page][i], "toggled", G_CALLBACK(on_look_button), i ? "night" : "day");
	GtkWidget *row = make_row("Theme and wallpaper for", "Changes count for this one; Night Light switches by itself", h);
	gtk_list_box_append(GTK_LIST_BOX(list), row);
	add_rule(row, "nightlight.enabled=true&nightlight.look=true");
}

static GtkWidget *wallpaper_page(void) {
	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);

	look_bar(column, 1);
	add_heading(column, "Picture");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *choose = gtk_button_new_with_label("Add…");
	g_signal_connect(choose, "clicked", G_CALLBACK(on_choose_wallpaper), NULL);
	GtkWidget *folder = gtk_button_new_with_label("Open Folder");
	g_signal_connect(folder, "clicked", G_CALLBACK(on_wallpaper_folder), NULL);
	gtk_box_append(GTK_BOX(buttons), folder);
	gtk_box_append(GTK_BOX(buttons), choose);
	GtkWidget *row = make_row("Add a picture, animation or video",
		"PNG, JPEG, WebP, GIF, MP4, WebM, MKV… Copied to your wallpaper folder", buttons);
	gtk_list_box_append(GTK_LIST_BOX(list), row);
	wp.file_label = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(wp.file_label), 0);
	gtk_label_set_ellipsize(GTK_LABEL(wp.file_label), PANGO_ELLIPSIZE_MIDDLE);
	gtk_widget_add_css_class(wp.file_label, "dim-label");
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Now showing", NULL, wp.file_label));
	update_file_label();
	gallery = gtk_flow_box_new();
	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(gallery), GTK_SELECTION_NONE);
	gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(gallery), 2);
	gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(gallery), 3);
	gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(gallery), TRUE);
	g_signal_connect(gallery, "child-activated", G_CALLBACK(on_gallery_pick), NULL);
	g_signal_connect(gallery, "map", G_CALLBACK(on_gallery_map), NULL);
	GtkWidget *grow = gtk_list_box_row_new();
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(grow), FALSE);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(grow), gallery);
	gtk_list_box_append(GTK_LIST_BOX(list), grow);

	options_into(column, "wallpaper");
	palette_editor(column);

	wallpaper_cost(column);
	return scroll;
}

static void on_text_scale(GtkSpinButton *spin, gpointer data) {
	g_settings_set_double(data, "text-scaling-factor", gtk_spin_button_get_value(spin));
}

static GtkWidget *appearance_page(void) {
	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);
	if (!th.iface)
		th.iface = g_settings_new("org.gnome.desktop.interface"); // lives as long as the app
	GSettings *iface = th.iface;

	look_bar(column, 0);
	add_heading(column, "Theme");
	GtkWidget *tlist = new_list();
	gtk_box_append(GTK_BOX(column), tlist);
	GtkWidget *dd = th.picker = gtk_drop_down_new(NULL, NULL);
	gtk_widget_set_valign(dd, GTK_ALIGN_CENTER);
	picker_refresh();
	g_signal_connect(dd, "notify::selected", G_CALLBACK(on_theme), NULL);
	gtk_list_box_append(GTK_LIST_BOX(tlist), make_row("Theme",
		"Colours of the top bar, dock, pop-ups, lnome's windows and the focus ring. Same files as FHI", dd));
	g_autofree char *fhi_dir = g_build_filename(g_get_user_config_dir(), "fhi", NULL);
	g_autofree char *fhi_bin = g_find_program_in_path("FHI");
	if (fhi_bin || g_file_test(fhi_dir, G_FILE_TEST_IS_DIR)) {
		GtkWidget *fhi = gtk_switch_new();
		gtk_widget_set_valign(fhi, GTK_ALIGN_CENTER);
		gtk_switch_set_active(GTK_SWITCH(fhi), fhi_follows());
		g_signal_connect(fhi, "notify::active", G_CALLBACK(on_fhi_follow), NULL);
		gtk_list_box_append(GTK_LIST_BOX(tlist), make_row("Use in FHI too",
			"FHI windows opened after a change use this theme", fhi));
	}
	GtkWidget *apps_sw = gtk_switch_new();
	gtk_widget_set_valign(apps_sw, GTK_ALIGN_CENTER);
	gtk_switch_set_active(GTK_SWITCH(apps_sw), apps_follow());
	g_signal_connect(apps_sw, "notify::active", G_CALLBACK(on_apps_follow), NULL);
	gtk_list_box_append(GTK_LIST_BOX(tlist), make_row("Use in other apps",
		"GTK 3 apps and Chromium browsers set to GTK (their Appearance settings) change at once; GTK 4 apps when opened again",
		apps_sw));
	GtkWidget *folder = gtk_button_new_with_label("Open Folder");
	gtk_widget_set_valign(folder, GTK_ALIGN_CENTER);
	g_signal_connect(folder, "clicked", G_CALLBACK(on_themes_folder), NULL);
	gtk_list_box_append(GTK_LIST_BOX(tlist), make_row("Your themes",
		"Put .ini theme files in ~/.config/lnome/themes; FHI's from ~/.config/fhi/themes show up too", folder));

	// The theme builder.
	add_heading(column, "Colours");
	th.copy_note = gtk_label_new("Changing a preset saves your version as a new theme (\"My …\"); the preset stays as it is.");
	gtk_label_set_wrap(GTK_LABEL(th.copy_note), TRUE);
	gtk_label_set_xalign(GTK_LABEL(th.copy_note), 0);
	gtk_widget_add_css_class(th.copy_note, "dim-label");
	gtk_widget_set_margin_start(th.copy_note, 4);
	gtk_widget_set_margin_bottom(th.copy_note, 8);
	gtk_box_append(GTK_BOX(column), th.copy_note);
	GtkWidget *blist = new_list();
	gtk_box_append(GTK_BOX(column), blist);
	th.name = gtk_entry_new();
	gtk_widget_set_valign(th.name, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(th.name, 220, -1);
	g_signal_connect(th.name, "changed", G_CALLBACK(on_builder_name), NULL);
	gtk_list_box_append(GTK_LIST_BOX(blist), make_row("Name", NULL, th.name));
	static const char *const labels[TB_COLORS][2] = {
		{"Top bar pills and dock", "The pills' and the dock's background"},
		{"Pop-ups and windows", "Quick settings, notifications, menus, the app grid's folders, lnome's windows"},
		{"Text and icons", NULL},
		{"Accent", "Switches, sliders, selection, default buttons, the focus ring"},
		{"Alerts", "Destructive buttons and errors"},
	};
	for (int i = 0; i < TB_COLORS; i++) {
		GdkRGBA black = {0, 0, 0, 1};
		th.color[i] = gtk_color_button_new_with_rgba(&black);
		gtk_widget_set_valign(th.color[i], GTK_ALIGN_CENTER);
		g_signal_connect(th.color[i], "notify::rgba", G_CALLBACK(on_builder_color), NULL);
		gtk_list_box_append(GTK_LIST_BOX(blist), make_row(labels[i][0], labels[i][1], th.color[i]));
	}
	th.opacity = gtk_spin_button_new_with_range(20, 100, 5);
	gtk_widget_set_valign(th.opacity, GTK_ALIGN_CENTER);
	g_signal_connect(th.opacity, "value-changed", G_CALLBACK(on_builder_spin), NULL);
	gtk_list_box_append(GTK_LIST_BOX(blist), make_row("Opacity",
		"Percent; below 100 the pills, dock and pop-ups (and FHI's windows) let the wallpaper through", th.opacity));
	th.radius = gtk_spin_button_new_with_range(0, 24, 1);
	gtk_widget_set_valign(th.radius, GTK_ALIGN_CENTER);
	g_signal_connect(th.radius, "value-changed", G_CALLBACK(on_builder_spin), NULL);
	gtk_list_box_append(GTK_LIST_BOX(blist), make_row("Corners",
		"Rounding (px) of lists, buttons and fields in lnome's windows and in FHI", th.radius));
	const char *const schemes[] = {"Dark", "Light", NULL};
	th.scheme = gtk_drop_down_new_from_strings(schemes);
	gtk_widget_set_valign(th.scheme, GTK_ALIGN_CENTER);
	g_signal_connect(th.scheme, "notify::selected", G_CALLBACK(on_builder_color), NULL);
	gtk_list_box_append(GTK_LIST_BOX(blist), make_row("Style",
		"Whether apps are dark or light with it", th.scheme));
	GtkWidget *del = gtk_button_new_with_label("Delete Theme");
	gtk_widget_add_css_class(del, "destructive-action");
	gtk_widget_set_valign(del, GTK_ALIGN_CENTER);
	g_signal_connect(del, "clicked", G_CALLBACK(on_theme_delete), NULL);
	th.delete_row = make_row("Delete this theme", "Removes its file; the default theme is used again", del);
	gtk_list_box_append(GTK_LIST_BOX(blist), th.delete_row);
	theme_to_widgets();

	add_heading(column, "Style");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	GtkWidget *dark = th.dark = gtk_switch_new();
	g_autofree char *scheme = g_settings_get_string(iface, "color-scheme");
	gtk_switch_set_active(GTK_SWITCH(dark), !g_strcmp0(scheme, "prefer-dark"));
	g_signal_connect(dark, "notify::active", G_CALLBACK(on_dark), iface);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Dark style", "Apps that can be dark or light use dark", dark));

	GtkWidget *scale = gtk_spin_button_new_with_range(0.5, 3.0, 0.05);
	gtk_spin_button_set_digits(GTK_SPIN_BUTTON(scale), 2);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(scale), g_settings_get_double(iface, "text-scaling-factor"));
	g_signal_connect(scale, "value-changed", G_CALLBACK(on_text_scale), iface);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Text size", "Scales the text in apps; 1 = normal", scale));

	return scroll;
}

// ---- More Settings: GNOME Settings' panels -------------------------------------------------------------------

static void on_open_panel(GtkButton *b, gpointer panel) {
	(void)b;
	const char *argv[] = {"gnome-control-center", panel, NULL};
	spawn_detached(argv);
}

static GtkWidget *more_page(void) {
	static const char *const panels[][3] = {
		{"Connections", "network", "VPN"},
		{"Devices", "printers", "Printers"},
		{"Devices", "color", "Colour profiles"},
		{"System", "sharing", "Sharing"},
		{"System", "online-accounts", "Online accounts"},
	};
	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);
	GtkWidget *note = gtk_label_new("These open in a window of their own.");
	gtk_label_set_wrap(GTK_LABEL(note), TRUE);
	gtk_label_set_xalign(GTK_LABEL(note), 0);
	gtk_widget_add_css_class(note, "dim-label");
	gtk_box_append(GTK_BOX(column), note);
	const char *section = NULL;
	GtkWidget *list = NULL;
	for (size_t i = 0; i < G_N_ELEMENTS(panels); i++) {
		if (!section || strcmp(section, panels[i][0])) {
			section = panels[i][0];
			add_heading(column, section);
			list = new_list();
			gtk_box_append(GTK_BOX(column), list);
		}
		GtkWidget *open = gtk_button_new_from_icon_name("adw-external-link-symbolic");
		gtk_widget_set_tooltip_text(open, "Open");
		g_signal_connect(open, "clicked", G_CALLBACK(on_open_panel), (gpointer)panels[i][1]);
		gtk_list_box_append(GTK_LIST_BOX(list), make_row(panels[i][2], NULL, open));
	}
	return scroll;
}

// ---- window ---------------------------------------------------------------------------------

static const char CSS[] =
	".lnome-page { padding: 12px 24px 32px 24px; }"
	".lnome-heading { font-weight: bold; margin: 18px 4px 8px 4px; }"
	".lnome-list { border-radius: 12px; border: 1px solid alpha(currentColor, 0.12);"
	"  background-color: alpha(currentColor, 0.04); }"
	".lnome-list > row { padding: 10px 14px; min-height: 34px;"
	"  border-bottom: 1px solid alpha(currentColor, 0.08); }"
	".lnome-list > row:last-child { border-bottom: none; }"
	".lnome-list > row:first-child { border-top-left-radius: 12px; border-top-right-radius: 12px; }"
	".lnome-list > row:last-child { border-bottom-left-radius: 12px; border-bottom-right-radius: 12px; }"
	"button.suggested-action:disabled { opacity: 0.45; }"
	".lnome-form { padding: 22px; }"
	".lnome-code { font-size: 2.2em; font-weight: bold; letter-spacing: 4px; margin: 6px; }"
	".lnome-big { font-size: 1.5em; font-weight: bold; }"
	".subtitle { font-size: smaller; opacity: 0.65; }"
	".lnome-banner { padding: 8px 16px; background-color: alpha(#e5a50a, 0.25); }"
	".lnome-sidebar > entry { margin: 12px 12px 6px 12px; }"
	".lnome-sidebar row { padding: 5px 10px; min-height: 22px; margin: 1px 8px; border-radius: 8px; }"
	".lnome-group { font-weight: bold; }"
	".lnome-subgroup > box > label { opacity: 0.75; }"
	".lnome-here > box { color: @accent_color; }"
	".lnome-list > row { transition: background-color 400ms; }"
	".lnome-list > row.lnome-found { background-color: alpha(@accent_bg_color, 0.35); }"
	".lnome-thumb { border-radius: 8px; background-color: alpha(currentColor, 0.1); }"
	".lnome-applybar { padding: 10px 16px; border-top: 1px solid alpha(currentColor, 0.12); }";

// The sidebar: what's where.
static const SidebarPage SIDEBAR[] = { // "System/Time & Language": a group in a group
	{"Aesthetics", "appearance", "preferences-desktop-appearance-symbolic", "theme colours dark light font look"},
	{"Aesthetics", "wallpaper", "preferences-desktop-wallpaper-symbolic", "background picture video"},
	{"Aesthetics", "style", "applications-graphics-symbolic", "pill shape material glass"},
	{"Aesthetics", "cursor", "input-mouse-symbolic", "pointer mouse"},
	{"Aesthetics", "animations", "media-playback-start-symbolic", "motion speed"},
	{"Desktop", "windows", "focus-windows-symbolic", "focus ring border gaps"},
	{"Desktop", "multitasking", "view-grid-symbolic", "workspaces hot corner alt tab overview tiling"},
	{"Desktop", "dock", "view-app-grid-symbolic", "launcher"},
	{"Desktop", "topbar", "preferences-system-time-symbolic", "panel clock status notifications"},
	{"Desktop", "nowplaying", "audio-x-generic-symbolic", "music song player media spotify visualizer visualiser pill cover"},
	{"Desktop", "widgets", "view-app-grid-symbolic", "desktop gadgets clock music now playing grid add"},
	{"Desktop", "popups", "preferences-system-notifications-symbolic",
		"osd volume brightness caps lock usb eject not responding keyring notification overlay"},
	{"Desktop", "notifications", "preferences-system-notifications-symbolic", "do not disturb alerts sound lock screen"},
	{"Apps", "apps", "application-x-executable-symbolic", "permissions flatpak storage installed"},
	{"Apps", "default-apps", "starred-symbolic", "browser mail music video photos open with"},
	{"Apps", "startup", "system-run-symbolic", "autostart login"},
	{"Connections", "wifi", "network-wireless-symbolic", "wireless internet network password hidden hotspot ssid"},
	{"Connections", "network", "network-wired-symbolic", "ethernet cable proxy ip dns airplane"},
	{"Connections", "bluetooth", "bluetooth-active-symbolic", "pair headphones mouse keyboard phone device"},
	{"Devices", "sound", "audio-speakers-symbolic", "volume speakers headphones microphone input output audio balance mute"},
	{"Devices/Typing & Pointing", "mouse", "input-mouse-symbolic", "pointer speed acceleration scroll wheel buttons"},
	{"Devices/Typing & Pointing", "touchpad", "input-touchpad-symbolic", "trackpad tap click scroll gestures"},
	{"Devices/Typing & Pointing", "keyboard", "input-keyboard-symbolic", "layout language input source typing shortcuts repeat caps compose"},
	{"Devices/Typing & Pointing", "shortcuts", "preferences-desktop-keyboard-shortcuts-symbolic", "keys hotkeys binds custom command"},
	{"System/Screen & Power", "displays", "video-display-symbolic", "monitor screen resolution refresh rate scale orientation brightness night light warm blue"},
	{"System/Screen & Power", "power", "battery-symbolic", "battery charging saver performance suspend sleep dim power button low"},
	{"System/Screen & Power", "idle", "system-lock-screen-symbolic", "screen off idle"},
	{"System/Screen & Power", "recording", "media-record-symbolic", "video capture"},
	{"System/People & Privacy", "users", "system-users-symbolic", "account password picture administrator"},
	{"System/People & Privacy", "privacy", "security-high-symbolic", "camera microphone permissions screenshots background"},
	{"System/People & Privacy", "accessibility", "preferences-desktop-accessibility-symbolic", "large text contrast screen reader orca cursor"},
	{"System/Time & Language", "datetime", "x-office-calendar-symbolic", "clock time zone automatic"},
	{"System/Time & Language", "region", "preferences-desktop-locale-symbolic", "language locale formats currency"},
	{"System", "about", "help-about-symbolic", "hostname computer name version hardware memory processor disk storage space"},
	{"System", "more", "preferences-system-symbolic", "vpn printers colour sharing"},
};

// --service: started at login, without a window: GTK and the theme are ready, so opening lnome
// Settings is one page to make instead of a cold start. Closed, the window is kept for a while, to come
// back at once; then the service starts itself anew, without one (rest_now).
static gboolean service_mode, again; // again: not at login, but after a rest
static gint64 t0;

// LNOME_SETTINGS_TRACE=1: startup timings on stderr.
static void trace(const char *what) {
	if (g_getenv("LNOME_SETTINGS_TRACE"))
		g_printerr("lnome-settings: %6.1f ms (wall %lld ms) %s\n", (g_get_monotonic_time() - t0) / 1000.0,
			(long long)(g_get_real_time() / 1000), what);
}

// ---- pages made when they're needed ---------------------------------------------------------
// Each is an empty box in the stack until it's first shown. The rest are made one at a time once the
// window is there, or all at once when something is searched for.

typedef struct {
	GtkWidget *box;
	GtkWidget *(*make)(void);
	const char *group; // or: the page of these options
} Later;

static GArray *later; // Later

static void fill_page(guint i) {
	Later l = g_array_index(later, Later, i);
	g_array_remove_index(later, i);
	GtkWidget *page = l.make ? l.make() : options_page(l.group);
	gtk_widget_set_hexpand(page, TRUE);
	gtk_widget_set_vexpand(page, TRUE);
	gtk_box_append(GTK_BOX(l.box), page);
}

static void on_page_shown(GtkStack *stack, GParamSpec *ps, gpointer _) {
	GtkWidget *shown = gtk_stack_get_visible_child(stack);
	for (guint i = 0; i < later->len; i++)
		if (g_array_index(later, Later, i).box == shown) {
			fill_page(i);
			update_dependents();
			return;
		}
}

void pages_make_all(void) {
	if (!later || !later->len)
		return;
	while (later->len)
		fill_page(0);
	update_dependents();
}

static gboolean fill_next(gpointer _) {
	// A few at once: after each time the window lays itself out again.
	gint64 from = g_get_monotonic_time();
	while (later->len && g_get_monotonic_time() - from < 12000)
		fill_page(0);
	if (later->len)
		return G_SOURCE_CONTINUE;
	update_dependents();
	trace("every page built");
	return G_SOURCE_REMOVE;
}

static gboolean fill_rest(gpointer _) {
	g_idle_add_full(G_PRIORITY_LOW, fill_next, NULL, NULL);
	return G_SOURCE_REMOVE;
}

static GtkWidget *add_later(GtkWidget *(*make)(void), const char *group, const char *name, const char *title) {
	if (!later)
		later = g_array_new(FALSE, FALSE, sizeof(Later));
	Later l = {gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), make, group};
	g_array_append_val(later, l);
	gtk_stack_add_titled(app.stack, l.box, name, title);
	return l.box;
}

GtkWidget *page_later(GtkWidget *(*make)(void), const char *name, const char *title) {
	return add_later(make, NULL, name, title);
}

static guint rest_id; // closed: waiting for rest_now

static void on_painted(GdkFrameClock *clock, gpointer _) {
	trace("frame painted");
	g_signal_handlers_disconnect_by_func(clock, on_painted, NULL);
}

static void on_map(GtkWidget *w, gpointer _) {
	g_clear_handle_id(&rest_id, g_source_remove);
	trace("window mapped");
	GdkFrameClock *clock = gtk_widget_get_frame_clock(w);
	if (clock && g_getenv("LNOME_SETTINGS_TRACE"))
		g_signal_connect(clock, "after-paint", G_CALLBACK(on_painted), NULL);
}

static void packages_changed(void) {
	settings_fill(app.kf);
	save_soon();
}

static void new_window(GtkApplication *gapp);

static void load_style(void) {
	static gboolean loaded;
	if (loaded)
		return;
	loaded = TRUE;
	GtkCssProvider *css = gtk_css_provider_new();
	gtk_css_provider_load_from_data(css, CSS, -1);
	gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
		LNOME_CSS_PRIORITY + 1);
	g_object_unref(css);
	apply_theme();
}

// `page`: the one to start on (NULL: the first).
static void build_window(GtkApplication *gapp, const char *page) {
	trace("building window");
	load_style();

	new_window(gapp);
	GtkWidget *win = GTK_WIDGET(app.window);

	GtkWidget *stack = gtk_stack_new();
	app.stack = GTK_STACK(stack);
	// No fade between pages: each of its frames is the whole window drawn again, which a slow or
	// power-saving processor feels; the page is there at once instead.
	gtk_stack_set_transition_type(GTK_STACK(stack), GTK_STACK_TRANSITION_TYPE_NONE);
	gtk_widget_set_hexpand(stack, TRUE);

	page_later(appearance_page, "appearance", "Appearance");
	page_later(wallpaper_page, "wallpaper", "Wallpaper");
	for (size_t i = 0; i < N_PAGES; i++)
		add_later(NULL, PAGES[i].group, PAGES[i].group, PAGES[i].title);
	page_later(widgets_page, "widgets", "Widgets");
	page_later(wifi_page, "wifi", "Wi-Fi");
	page_later(bluetooth_page, "bluetooth", "Bluetooth");
	page_later(sound_page, "sound", "Sound");
	page_later(keyboard_page, "keyboard", "Keyboard");
	page_later(displays_page, "displays", "Displays");
	page_later(power_page, "power", "Power");
	page_later(apps_page, "apps", "Apps");
	page_later(default_apps_page, "default-apps", "Default Apps");
	page_later(startup_page, "startup", "Startup Apps");
	page_later(notifications_page, "notifications", "Notifications");
	page_later(shortcuts_page, "shortcuts", "Keyboard Shortcuts");
	page_later(network_page, "network", "Network");
	page_later(privacy_page, "privacy", "Privacy");
	page_later(access_page, "accessibility", "Accessibility");
	page_later(users_page, "users", "Users");
	page_later(region_page, "region", "Region & Language");
	page_later(datetime_page, "datetime", "Date & Time");
	page_later(about_page, "about", "About");
	page_later(more_page, "more", "More Settings");
	if (page)
		show_page(page); // now, so only that one is made

	GtkWidget *sidebar = sidebar_new(GTK_WINDOW(win), GTK_STACK(stack), SIDEBAR, G_N_ELEMENTS(SIDEBAR));
	pages_into(GTK_STACK(stack));
	if (page)
		show_page(page); // a package's
	on_page_shown(GTK_STACK(stack), NULL, NULL);
	g_signal_connect(stack, "notify::visible-child", G_CALLBACK(on_page_shown), NULL);
	g_timeout_add(700, fill_rest, NULL);

	// Banner for problems (generated settings rejected, include missing).
	app.banner = gtk_revealer_new();
	GtkWidget *bbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_add_css_class(bbox, "lnome-banner");
	app.banner_label = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(app.banner_label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(app.banner_label), 0);
	gtk_widget_set_hexpand(app.banner_label, TRUE);
	app.banner_button = gtk_button_new_with_label("Add it");
	g_signal_connect(app.banner_button, "clicked", G_CALLBACK(on_add_include), NULL);
	gtk_box_append(GTK_BOX(bbox), app.banner_label);
	gtk_box_append(GTK_BOX(bbox), app.banner_button);
	gtk_revealer_set_child(GTK_REVEALER(app.banner), bbox);

	GtkWidget *right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(right), app.banner);
	gtk_widget_set_vexpand(stack, TRUE);
	gtk_box_append(GTK_BOX(right), stack);

	GtkWidget *body = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_box_append(GTK_BOX(body), sidebar);
	gtk_box_append(GTK_BOX(body), gtk_separator_new(GTK_ORIENTATION_VERTICAL));
	gtk_box_append(GTK_BOX(body), right);
	gtk_window_set_child(GTK_WINDOW(win), body);

	if (app.problem) // from before there was a window
		show_banner(app.problem, app.problem_fix);
	else
		check_include();
	trace("window built");
}

static GtkWidget *kept; // what was in the window, while it's closed (--service)

#define REST_SECS 300
// Closed for a while: the service starts anew, in the same process, which is the one sure way to get all
// of the window's memory back.
static gboolean rest_now(gpointer _) {
	rest_id = 0;
	GListModel *windows = gtk_window_get_toplevels();
	for (guint i = 0; i < g_list_model_get_n_items(windows); i++) {
		g_autoptr(GtkWidget) w = g_list_model_get_item(windows, i);
		if (gtk_widget_get_visible(w))
			return G_SOURCE_REMOVE; // closing it starts the wait again
	}
	if (app.save_id || tried.running || th.fhi_id) {
		rest_id = g_timeout_add_seconds(5, rest_now, NULL);
		return G_SOURCE_REMOVE;
	}
	g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
	if (exe && g_str_has_suffix(exe, " (deleted)")) // updated since: the new one
		exe[strlen(exe) - strlen(" (deleted)")] = '\0';
	if (exe && g_file_test(exe, G_FILE_TEST_IS_EXECUTABLE)) {
		trace("starting anew");
		execl(exe, "lnome-settings", "--service", "--again", NULL);
	}
	return G_SOURCE_REMOVE; // it can't: everything stays as it is
}

static void on_unmap(GtkWidget *w, gpointer _) {
	if (!service_mode)
		return;
	const char *secs = g_getenv("LNOME_SETTINGS_REST"); // tests
	g_clear_handle_id(&rest_id, g_source_remove);
	rest_id = g_timeout_add_seconds(secs ? (guint)atoi(secs) : REST_SECS, rest_now, NULL);
}

// Closed, in the service: the window goes, what's in it stays for the next one. (A hidden window
// drawn by the GPU doesn't come back reliably; one made anew does, about as fast.)
static gboolean on_close(GtkWindow *win, gpointer _) {
	kept = g_object_ref(gtk_window_get_child(win));
	gtk_window_set_child(win, NULL);
	GtkApplication *gapp = gtk_window_get_application(win);
	g_application_hold(G_APPLICATION(gapp));
	app.window = NULL;
	gtk_window_destroy(win);
	g_application_release(G_APPLICATION(gapp));
	return TRUE;
}

static void new_window(GtkApplication *gapp) {
	GtkWidget *win = gtk_application_window_new(gapp);
	app.window = GTK_WINDOW(win);
	gtk_window_set_title(GTK_WINDOW(win), "lnome Settings");
	gtk_window_set_default_size(GTK_WINDOW(win), 940, 680);
	gtk_window_set_icon_name(GTK_WINDOW(win), "preferences-system");
	g_signal_connect(win, "map", G_CALLBACK(on_map), NULL);
	g_signal_connect(win, "unmap", G_CALLBACK(on_unmap), NULL);
	// Closed in the service: hidden, ready to come back at once. Drawn by the GPU it's made anew
	// instead (on_close).
	if (service_mode && !g_strcmp0(g_getenv("GSK_RENDERER"), "gl"))
		g_signal_connect(win, "close-request", G_CALLBACK(on_close), NULL);
	else if (service_mode)
		gtk_window_set_hide_on_close(GTK_WINDOW(win), TRUE);
	if (kept) {
		gtk_window_set_child(GTK_WINDOW(win), kept);
		g_clear_object(&kept);
		sidebar_set_window(GTK_WINDOW(win));
	}
}

// The window, made if it isn't there.
static void ensure_window(GtkApplication *gapp, const char *page) {
	if (app.window)
		return;
	if (kept) {
		new_window(gapp);
		return;
	}
	build_window(gapp, page);
	look_start(TRUE);
}

static void activate(GtkApplication *gapp, gpointer _) {
	if (service_mode)
		t0 = g_get_monotonic_time();
	trace("activate");
	ensure_window(gapp, g_getenv("LNOME_SETTINGS_PAGE")); // tests
	gtk_window_present(app.window);
}

static void on_page(GSimpleAction *a, GVariant *page, gpointer gapp) {
	const char *name = g_variant_get_string(page, NULL);
	ensure_window(gapp, name);
	show_page(name);
	gtk_window_present(app.window);
}

// "group.key=value" of an option, from another program (quick settings).
static const Option *set_option(GKeyFile *kf, const char *text) {
	g_autofree char *key = g_strdup(text);
	char *dot = strchr(key, '.'), *eq = dot ? strchr(dot, '=') : NULL;
	if (!eq)
		return NULL;
	*dot = *eq = 0;
	const Option *o = settings_find(key, dot + 1);
	if (o)
		g_key_file_set_value(kf, o->group, o->key, eq + 1);
	settings_fill(kf); // a value it can't have: the default
	return o;
}

static void on_set(GSimpleAction *a, GVariant *text, gpointer _) {
	const Option *o = set_option(app.kf, g_variant_get_string(text, NULL));
	if (!o)
		return;
	app.syncing = TRUE;
	option_sync(o);
	app.syncing = FALSE;
	update_dependents();
	changed(o);
}

static void on_wallpaper(GSimpleAction *a, GVariant *file, gpointer _) {
	set_wallpaper_file(g_variant_get_string(file, NULL));
	gallery_fill();
}

static void startup(GtkApplication *gapp, gpointer _) {
	trace("startup");
	static const GActionEntry actions[] = {{.name = "page", .activate = on_page, .parameter_type = "s"},
		{.name = "set", .activate = on_set, .parameter_type = "s"},
		{.name = "wallpaper", .activate = on_wallpaper, .parameter_type = "s"}};
	g_action_map_add_action_entries(G_ACTION_MAP(gapp), actions, G_N_ELEMENTS(actions), gapp);
	pages_watch(packages_changed);
	if (service_mode) {
		g_application_hold(G_APPLICATION(gapp));
		load_style();
		look_start(!again);
		if (!again)
			access_start();
		malloc_trim(0);
	}
}

int main(int argc, char **argv) {
	pages_load();
	if (argc > 1 && !strcmp(argv[1], "--apply")) {
		g_autoptr(GKeyFile) kf = settings_load();
		GError *err = NULL;
		if (!settings_save(kf, &err)) {
			g_printerr("lnome-settings: %s\n", err->message);
			return 1;
		}
		g_autofree char *theme = g_key_file_get_string(kf, "appearance", "theme", NULL);
		GError *e = NULL;
		gboolean apps = g_key_file_get_boolean(kf, "appearance", "apps", &e);
		if (!apps_theme_sync(theme && *theme ? theme : LNOME_THEME_DEFAULT, apps || e, &err)) {
			g_printerr("lnome-settings: other apps' theme: %s\n", err->message);
			return 1;
		}
		g_clear_error(&e);
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "--print-kdl")) {
		g_autoptr(GKeyFile) kf = settings_load();
		g_autofree char *kdl = settings_generate_kdl(kf);
		fputs(kdl, stdout);
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "--run-idle")) {
		return idle_run();
	}
	if (argc > 1 && !strcmp(argv[1], "--print-idle")) {
		g_autoptr(GKeyFile) kf = settings_load();
		g_auto(GStrv) args = idle_argv(kf);
		for (char **a = args; *a; a++)
			puts(*a);
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "--dim")) {
		idle_dim();
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "--undim")) {
		idle_undim();
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "--idle-suspend")) {
		idle_suspend();
		return 0;
	}

	t0 = g_get_monotonic_time();
	// Drawn by the processor. The GPU would cost a third as much, but on NVIDIA (GTK 4.8) a window
	// it drew doesn't always come back when opened again. LNOME_SETTINGS_RENDERER=gl to try it.
	const char *renderer = g_getenv("LNOME_SETTINGS_RENDERER");
	g_setenv("GSK_RENDERER", renderer && *renderer ? renderer : "cairo", FALSE);
	GApplicationFlags flags = G_APPLICATION_DEFAULT_FLAGS;
	if (argc > 1 && !strcmp(argv[1], "--service")) {
		service_mode = TRUE;
		again = argc > 2 && !strcmp(argv[2], "--again");
		flags |= G_APPLICATION_IS_SERVICE;
		argc = 1; // nothing else for GApplication to parse
	}
	if (g_getenv("LNOME_SETTINGS_NON_UNIQUE")) // tests: don't hand over to a running instance
		flags |= G_APPLICATION_NON_UNIQUE;

	app.kf = settings_load();
	tried.good = settings_data(app.kf);
	app.dependents = g_ptr_array_new_with_free_func(g_free);
	app.sections = g_ptr_array_new();
	const char *id = g_getenv("LNOME_SETTINGS_APP_ID"); // tests: run beside the real one
	GtkApplication *gapp = gtk_application_new(id ? id : APP_ID, flags);
	g_signal_connect(gapp, "startup", G_CALLBACK(startup), NULL);
	g_signal_connect(gapp, "activate", G_CALLBACK(activate), NULL);
	gboolean wallpaper = argc > 2 && !strcmp(argv[1], "--wallpaper");
	if (wallpaper || (argc > 2 && !strcmp(argv[1], "--set"))) {
		// The running one keeps the settings: it has to do it.
		if (g_application_register(G_APPLICATION(gapp), NULL, NULL) && g_application_get_is_remote(G_APPLICATION(gapp))) {
			g_action_group_activate_action(G_ACTION_GROUP(gapp), wallpaper ? "wallpaper" : "set", g_variant_new_string(argv[2]));
			g_dbus_connection_flush_sync(g_application_get_dbus_connection(G_APPLICATION(gapp)), NULL, NULL);
			return 0;
		}
		if (wallpaper) {
			g_key_file_set_string(app.kf, "wallpaper", "file", argv[2]);
			if (!shown_behind_hands())
				g_key_file_set_string(app.kf, "wallpaper", "generated", "none");
			gboolean ok = settings_save(app.kf, NULL);
			ensure_wallpaper();
			return ok ? 0 : 1;
		}
		return set_option(app.kf, argv[2]) && settings_save(app.kf, NULL) ? 0 : 1;
	}
	if (argc > 2 && !strcmp(argv[1], "--page")) {
		GError *err = NULL;
		if (!g_application_register(G_APPLICATION(gapp), NULL, &err)) {
			g_printerr("lnome-settings: %s\n", err->message);
			return 1;
		}
		// In the running one if there's one (this process then has nothing more to do).
		g_action_group_activate_action(G_ACTION_GROUP(gapp), "page", g_variant_new_string(argv[2]));
		if (g_application_get_is_remote(G_APPLICATION(gapp))) {
			g_dbus_connection_flush_sync(g_application_get_dbus_connection(G_APPLICATION(gapp)), NULL, NULL);
			return 0;
		}
		argc = 1;
	}
	int status = g_application_run(G_APPLICATION(gapp), argc, argv);
	if (app.save_id) { // flush a pending change
		g_source_remove(app.save_id);
		settings_save(app.kf, NULL);
	}
	g_object_unref(gapp);
	return status;
}
