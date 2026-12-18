// Desktop widgets as files: what lnome-widgets (which shows them) and lnome Settings (which adds and
// sets them up) both read. Settings never loads a widget's code, only its .widget file.
//
// A kind of widget is two files in one of lnome_widget_dirs():
//   clock.so       the code (lnome-widgets/widget.h)
//   clock.widget   what it's called, its sizes and options:
//
//     [Widget]
//     Name=Clock
//     Description=The time, and the date
//     Icon=preferences-system-time-symbolic
//     Sizes=small:2x2:Small;wide:4x2:Wide      id:columns x rows:label, the first is the default
//     Options=style;seconds                    in this order
//
//     [Option style]
//     Title=Style
//     Subtitle=…                               may be left out
//     Choices=digital:Digital;analogue:Hands   the first is the default, unless Default= says
//     [Option seconds]
//     Title=Seconds                            no Choices: a switch, off unless Default=true
//     Default=false
//     Only=style=digital                       shown only while that option is one of those (a,b)
//
// Those on the desktop are the groups of ~/.config/lnome/widgets.ini, [clock-1]: type=clock, size=,
// x= and y= (in cells of the grid; missing: wherever there's room) and the options.
#pragma once

#include <gio/gio.h>
#include <stdio.h>
#include <string.h>

typedef struct {
	char *id, *label;
	int cols, rows;
} LnomeWidgetSize;

typedef struct {
	char *key, *title, *subtitle, *def;
	char **ids, **labels; // NULL: a switch ("true", "false")
	char *only_key;       // NULL: always shown
	char **only_values;
} LnomeWidgetOption;

typedef struct {
	char *type;    // the files' name
	char *library; // the .so
	char *name, *description, *icon;
	GPtrArray *sizes;   // LnomeWidgetSize*, at least one
	GPtrArray *options; // LnomeWidgetOption*
} LnomeWidgetKind;

// Where they are; a kind found twice is the first one's (g_strfreev).
static inline char **lnome_widget_dirs(void) {
	GStrvBuilder *b = g_strv_builder_new();
	const char *test = g_getenv("LNOME_WIDGETS_DIR");
	if (test) {
		g_strv_builder_add(b, test);
	} else {
		g_autofree char *mine = g_build_filename(g_get_user_data_dir(), "lnome", "widgets", NULL);
		g_strv_builder_add(b, mine);
		g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
		if (exe) {
			g_autofree char *bin = g_path_get_dirname(exe);
			g_autofree char *prefix = g_path_get_dirname(bin);
			g_autofree char *own = g_build_filename(prefix, "lib/lnome/widgets", NULL);
			if (strcmp(prefix, "/usr") && strcmp(prefix, "/usr/local"))
				g_strv_builder_add(b, own);
		}
		g_strv_builder_add(b, "/usr/local/lib/lnome/widgets");
		g_strv_builder_add(b, "/usr/lib/lnome/widgets");
	}
	char **out = g_strv_builder_end(b);
	g_strv_builder_unref(b);
	return out;
}

static inline void lnome_widget_size_free(gpointer p) {
	LnomeWidgetSize *s = p;
	g_free(s->id);
	g_free(s->label);
	g_free(s);
}

static inline void lnome_widget_option_free(gpointer p) {
	LnomeWidgetOption *o = p;
	g_free(o->key);
	g_free(o->title);
	g_free(o->subtitle);
	g_free(o->def);
	g_strfreev(o->ids);
	g_strfreev(o->labels);
	g_free(o->only_key);
	g_strfreev(o->only_values);
	g_free(o);
}

static inline void lnome_widget_kind_free(gpointer p) {
	LnomeWidgetKind *k = p;
	if (!k)
		return;
	g_free(k->type);
	g_free(k->library);
	g_free(k->name);
	g_free(k->description);
	g_free(k->icon);
	if (k->sizes)
		g_ptr_array_unref(k->sizes);
	if (k->options)
		g_ptr_array_unref(k->options);
	g_free(k);
}

// The kind in `dir`, or NULL: not there, or wrong.
static inline LnomeWidgetKind *lnome_widget_kind_in(const char *dir, const char *type) {
	g_autofree char *file = g_strconcat(type, ".widget", NULL);
	g_autofree char *path = g_build_filename(dir, file, NULL);
	g_autoptr(GKeyFile) kf = g_key_file_new();
	if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL))
		return NULL;
	LnomeWidgetKind *k = g_new0(LnomeWidgetKind, 1);
	g_autofree char *so = g_strconcat(type, ".so", NULL);
	k->type = g_strdup(type);
	k->library = g_build_filename(dir, so, NULL);
	k->name = g_key_file_get_string(kf, "Widget", "Name", NULL);
	k->description = g_key_file_get_string(kf, "Widget", "Description", NULL);
	k->icon = g_key_file_get_string(kf, "Widget", "Icon", NULL);
	k->sizes = g_ptr_array_new_with_free_func(lnome_widget_size_free);
	k->options = g_ptr_array_new_with_free_func(lnome_widget_option_free);
	g_auto(GStrv) sizes = g_key_file_get_string_list(kf, "Widget", "Sizes", NULL, NULL);
	for (char **s = sizes; s && *s; s++) {
		g_auto(GStrv) f = g_strsplit(*s, ":", 3);
		int c, r;
		if (g_strv_length(f) != 3 || sscanf(f[1], "%dx%d", &c, &r) != 2 || c < 1 || r < 1 || c > 24 || r > 16)
			continue;
		LnomeWidgetSize *z = g_new0(LnomeWidgetSize, 1);
		z->id = g_strdup(f[0]), z->label = g_strdup(f[2]), z->cols = c, z->rows = r;
		g_ptr_array_add(k->sizes, z);
	}
	g_auto(GStrv) options = g_key_file_get_string_list(kf, "Widget", "Options", NULL, NULL);
	for (char **key = options; key && *key; key++) {
		g_autofree char *group = g_strconcat("Option ", *key, NULL);
		if (!g_key_file_has_group(kf, group))
			continue;
		LnomeWidgetOption *o = g_new0(LnomeWidgetOption, 1);
		o->key = g_strdup(*key);
		o->title = g_key_file_get_string(kf, group, "Title", NULL);
		if (!o->title)
			o->title = g_strdup(*key);
		o->subtitle = g_key_file_get_string(kf, group, "Subtitle", NULL);
		o->def = g_key_file_get_string(kf, group, "Default", NULL);
		g_auto(GStrv) choices = g_key_file_get_string_list(kf, group, "Choices", NULL, NULL);
		if (choices && *choices) {
			guint n = g_strv_length(choices);
			o->ids = g_new0(char *, n + 1);
			o->labels = g_new0(char *, n + 1);
			for (guint i = 0; i < n; i++) {
				char *colon = strchr(choices[i], ':');
				o->ids[i] = colon ? g_strndup(choices[i], (gsize)(colon - choices[i])) : g_strdup(choices[i]);
				o->labels[i] = g_strdup(colon ? colon + 1 : choices[i]);
			}
		}
		if (!o->def)
			o->def = g_strdup(o->ids ? o->ids[0] : "false");
		g_autofree char *only = g_key_file_get_string(kf, group, "Only", NULL);
		char *eq = only ? strchr(only, '=') : NULL;
		if (eq) {
			*eq = 0;
			o->only_key = g_strdup(only);
			o->only_values = g_strsplit(eq + 1, ",", -1);
		}
		g_ptr_array_add(k->options, o);
	}
	if (!k->name || !k->sizes->len || !g_file_test(k->library, G_FILE_TEST_EXISTS)) {
		lnome_widget_kind_free(k);
		return NULL;
	}
	return k;
}

static inline LnomeWidgetKind *lnome_widget_kind(const char *type) {
	if (!type || !*type || strchr(type, '/'))
		return NULL;
	g_auto(GStrv) dirs = lnome_widget_dirs();
	for (char **d = dirs; *d; d++) {
		LnomeWidgetKind *k = lnome_widget_kind_in(*d, type);
		if (k)
			return k;
	}
	return NULL;
}

static inline int lnome_widget_by_name(gconstpointer a, gconstpointer b) {
	const LnomeWidgetKind *x = *(LnomeWidgetKind *const *)a, *y = *(LnomeWidgetKind *const *)b;
	return g_utf8_collate(x->name, y->name);
}

// Every kind installed, by name.
static inline GPtrArray *lnome_widget_kinds(void) {
	GPtrArray *out = g_ptr_array_new_with_free_func(lnome_widget_kind_free);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_auto(GStrv) dirs = lnome_widget_dirs();
	for (char **d = dirs; *d; d++) {
		g_autoptr(GDir) dir = g_dir_open(*d, 0, NULL);
		const char *f;
		while (dir && (f = g_dir_read_name(dir))) {
			if (!g_str_has_suffix(f, ".widget"))
				continue;
			g_autofree char *type = g_strndup(f, strlen(f) - strlen(".widget"));
			LnomeWidgetKind *k = g_hash_table_contains(seen, type) ? NULL : lnome_widget_kind_in(*d, type);
			if (!k)
				continue;
			g_hash_table_add(seen, g_strdup(type));
			g_ptr_array_add(out, k);
		}
	}
	g_ptr_array_sort(out, lnome_widget_by_name);
	return out;
}

static inline const LnomeWidgetSize *lnome_widget_size_of(const LnomeWidgetKind *k, const char *id) {
	for (guint i = 0; id && i < k->sizes->len; i++) {
		const LnomeWidgetSize *s = g_ptr_array_index(k->sizes, i);
		if (!strcmp(s->id, id))
			return s;
	}
	return g_ptr_array_index(k->sizes, 0);
}

// An option of the widget in group `name` (g_free it): what's set, or the default.
static inline char *lnome_widget_value(GKeyFile *kf, const char *name, const LnomeWidgetOption *o) {
	g_autofree char *v = g_key_file_get_string(kf, name, o->key, NULL);
	if (v && (o->ids ? g_strv_contains((const char *const *)o->ids, v) : !strcmp(v, "true") || !strcmp(v, "false")))
		return g_steal_pointer(&v);
	return g_strdup(o->def);
}

// ---- widgets.ini ------------------------------------------------------------------------------

static inline char *lnome_widgets_ini(void) {
	return g_build_filename(g_get_user_config_dir(), "lnome", "widgets.ini", NULL);
}

static inline GKeyFile *lnome_widgets_load(void) {
	GKeyFile *kf = g_key_file_new();
	g_autofree char *path = lnome_widgets_ini();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	return kf;
}

// Both programs change it: load it, change it and save it in one go, never from an older copy.
static inline gboolean lnome_widgets_save(GKeyFile *kf) {
	g_autofree char *path = lnome_widgets_ini();
	g_autofree char *dir = g_path_get_dirname(path);
	g_mkdir_with_parents(dir, 0700);
	g_autoptr(GError) err = NULL;
	if (g_key_file_save_to_file(kf, path, &err))
		return TRUE;
	g_warning("%s: %s", path, err->message);
	return FALSE;
}
