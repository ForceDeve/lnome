// Looks that come with packages: plain files, no code that runs in lnome's programs.
//
//   <where>/scenes/<id>/scene.ini        a generated wallpaper (with scene.glsl)
//   <where>/effects/<id>/effect.ini      windows opening, closing, minimizing (open/close/minimize.glsl)
//   <where>/shapes/<id>/shape.ini        the top bar pills' and the dock's outline
//   <where>/materials/<id>/material.ini  what they're made of
//
// <where>: the user's ~/.config/lnome, lnome's own ~/.local/lnome/share, /usr/share/lnome; the first
// that has an id wins. lnome-packages/README.md says what goes in them.
#pragma once

#include <gio/gio.h>
#include <string.h>

typedef struct {
	char *id, *name, *dir;
	GKeyFile *kf;
} LnomeExtra;

static inline void lnome_extra_free(gpointer p) {
	LnomeExtra *e = p;
	if (!e)
		return;
	g_free(e->id);
	g_free(e->name);
	g_free(e->dir);
	g_clear_pointer(&e->kf, g_key_file_unref);
	g_free(e);
}

// Ids are folder names; niri and the shell check them the same way.
static inline gboolean lnome_extra_id_ok(const char *id) {
	size_t n = strlen(id);
	return n && n <= 40 && strspn(id, "abcdefghijklmnopqrstuvwxyz0123456789-") == n;
}

static inline char **lnome_extra_dirs(const char *kind) {
	char **d = g_new0(char *, 4);
	d[0] = g_build_filename(g_get_user_config_dir(), "lnome", kind, NULL);
	d[1] = g_build_filename(g_get_home_dir(), ".local", "lnome", "share", kind, NULL);
	d[2] = g_build_filename("/usr/share/lnome", kind, NULL);
	return d;
}

static inline LnomeExtra *lnome_extra_open(const char *kind, const char *parent, const char *id) {
	if (!lnome_extra_id_ok(id))
		return NULL;
	g_autofree char *file = g_strdup_printf("%.*s.ini", (int)strlen(kind) - 1, kind); // scenes: scene.ini
	g_autofree char *dir = g_build_filename(parent, id, NULL);
	g_autofree char *path = g_build_filename(dir, file, NULL);
	g_autoptr(GKeyFile) kf = g_key_file_new();
	if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL))
		return NULL;
	g_autofree char *group = g_strndup(kind, strlen(kind) - 1);
	LnomeExtra *e = g_new0(LnomeExtra, 1);
	e->id = g_strdup(id);
	e->name = g_key_file_get_locale_string(kf, group, "name", NULL, NULL);
	if (!e->name || !*g_strstrip(e->name)) {
		g_free(e->name);
		e->name = g_strdup(id);
	}
	g_strdelimit(e->name, "|=%\n", ' '); // they mean something in Settings' lists
	e->dir = g_steal_pointer(&dir);
	e->kf = g_steal_pointer(&kf);
	return e;
}

static inline LnomeExtra *lnome_extra_find(const char *kind, const char *id) {
	g_auto(GStrv) dirs = lnome_extra_dirs(kind);
	LnomeExtra *e = NULL;
	for (char **d = dirs; *d && !e; d++)
		e = lnome_extra_open(kind, *d, id);
	return e;
}

static inline int lnome_extra_by_name(gconstpointer a, gconstpointer b) {
	return g_utf8_collate((*(LnomeExtra *const *)a)->name, (*(LnomeExtra *const *)b)->name);
}

// Every one there is, by name.
static inline GPtrArray *lnome_extra_list(const char *kind) {
	GPtrArray *out = g_ptr_array_new_with_free_func(lnome_extra_free);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_auto(GStrv) dirs = lnome_extra_dirs(kind);
	for (char **d = dirs; *d; d++) {
		g_autoptr(GDir) dir = g_dir_open(*d, 0, NULL);
		const char *id;
		while (dir && (id = g_dir_read_name(dir))) {
			LnomeExtra *e = g_hash_table_contains(seen, id) ? NULL : lnome_extra_open(kind, *d, id);
			if (!e)
				continue;
			g_hash_table_add(seen, g_strdup(id));
			g_ptr_array_add(out, e);
		}
	}
	g_ptr_array_sort(out, lnome_extra_by_name);
	return out;
}

// A text file of the folder; NULL: not there, or larger than `most` bytes.
static inline char *lnome_extra_text(const LnomeExtra *e, const char *file, gsize most) {
	g_autofree char *path = g_build_filename(e->dir, file, NULL);
	g_autofree char *text = NULL;
	gsize len = 0;
	if (!g_file_get_contents(path, &text, &len, NULL) || !len || len > most || strlen(text) != len ||
		!g_utf8_validate(text, -1, NULL))
		return NULL;
	return g_steal_pointer(&text);
}

// ---- scenes: their own settings ----------------------------------------------------------------
//
// [option <key>] groups of scene.ini, in their order: up to LNOME_SCENE_PARAMS numbers (param1,
// param2, … in the shader) and one colour (scene_color()). Their values are in settings.ini's
// [wallpaper] as scene-<id>-<key>.
#define LNOME_SCENE_PARAMS 6

typedef struct {
	char *key, *group; // `group`: of scene.ini
	gboolean color;
	double def, min, max; // numbers
} LnomeSceneOption;

static inline void lnome_scene_option_free(gpointer p) {
	LnomeSceneOption *o = p;
	g_free(o->key);
	g_free(o->group);
	g_free(o);
}

static inline GPtrArray *lnome_scene_options(const LnomeExtra *scene) {
	GPtrArray *out = g_ptr_array_new_with_free_func(lnome_scene_option_free);
	g_auto(GStrv) groups = g_key_file_get_groups(scene->kf, NULL);
	int numbers = 0, colors = 0;
	for (char **g = groups; *g; g++) {
		if (!g_str_has_prefix(*g, "option ") || !lnome_extra_id_ok(*g + 7))
			continue;
		g_autofree char *type = g_key_file_get_string(scene->kf, *g, "type", NULL);
		gboolean color = !g_strcmp0(type, "color");
		if (color ? colors++ >= 1 : numbers++ >= LNOME_SCENE_PARAMS)
			continue;
		LnomeSceneOption *o = g_new0(LnomeSceneOption, 1);
		o->key = g_strdup_printf("scene-%s-%s", scene->id, *g + 7);
		o->group = g_strdup(*g);
		o->color = color;
		if (!color) {
			// They travel as whole thousandths in 24 bits: 0 to 16000.
			o->min = CLAMP(g_key_file_get_double(scene->kf, *g, "min", NULL), 0, 16000);
			o->max = CLAMP(g_key_file_get_double(scene->kf, *g, "max", NULL), 0, 16000);
			if (!(o->max > o->min))
				o->max = o->min + 1;
			o->def = CLAMP(g_key_file_get_double(scene->kf, *g, "default", NULL), o->min, o->max);
		}
		g_ptr_array_add(out, o);
	}
	return out;
}
