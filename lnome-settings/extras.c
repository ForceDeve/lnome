// lnome-settings: wallpapers, window effects, bar shapes and materials from packages
// (lnome-common/extras.h): they join the lists of lnome's own, and a scene's settings the table.
#include "settings.h"
#include "../lnome-common/extras.h"

#include <string.h>

static const struct {
	const char *group, *key, *kind;
} LISTS[] = {
	{"wallpaper", "generated", "scenes"},
	{"animations", "effect", "effects"},
	{"style", "shape", "shapes"},
	{"style", "material", "materials"},
};

// The option's choices with the packages' after them; NULL: it isn't one of those lists.
char *extras_choices(const Option *o) {
	for (size_t i = 0; i < G_N_ELEMENTS(LISTS); i++) {
		if (strcmp(o->group, LISTS[i].group) || strcmp(o->key, LISTS[i].key))
			continue;
		GString *s = g_string_new(o->choices);
		g_autoptr(GPtrArray) all = lnome_extra_list(LISTS[i].kind);
		for (guint k = 0; k < all->len; k++) {
			const LnomeExtra *e = g_ptr_array_index(all, k);
			g_autofree char *first = g_strconcat(e->id, "=", NULL), *later = g_strconcat("|", first, NULL);
			if (!g_str_has_prefix(o->choices, first) && !strstr(o->choices, later)) // lnome's own go first
				g_string_append_printf(s, "|%s=%s", e->id, e->name);
		}
		return g_string_free(s, FALSE);
	}
	return NULL;
}

static char *text_of(GKeyFile *kf, const char *group, const char *key) {
	char *v = g_key_file_get_locale_string(kf, group, key, NULL, NULL);
	if (v && !*g_strstrip(v))
		g_clear_pointer(&v, g_free);
	return v;
}

// The settings of the scenes there are. (An Option lives as long as the program.)
void extras_load(void) {
	g_autoptr(GPtrArray) all = lnome_extra_list("scenes");
	for (guint i = 0; i < all->len; i++) {
		const LnomeExtra *e = g_ptr_array_index(all, i);
		g_autoptr(GPtrArray) options = lnome_scene_options(e);
		for (guint k = 0; k < options->len; k++) {
			const LnomeSceneOption *from = g_ptr_array_index(options, k);
			if (settings_find("wallpaper", from->key))
				continue;
			char *label = text_of(e->kf, from->group, "label"), num[G_ASCII_DTOSTR_BUF_SIZE];
			double step = g_key_file_get_double(e->kf, from->group, "step", NULL);
			gboolean whole = from->min == (int)from->min && from->max == (int)from->max && step == (int)step;
			Option o = {
				.group = "wallpaper",
				.key = g_strdup(from->key),
				.type = from->color ? OPT_COLOR : whole ? OPT_INT : OPT_DOUBLE,
				.min = from->min,
				.max = from->max,
				.step = step > 0 ? step : (from->max - from->min) / 20,
				.label = label ? label : g_strdup(from->group + strlen("option ")),
				.subtitle = text_of(e->kf, from->group, "subtitle"),
				.unit = text_of(e->kf, from->group, "unit"),
				.section = "Generated",
				.depends = g_strconcat("wallpaper.generated=", e->id, NULL),
			};
			if (from->color) {
				g_autofree char *def = text_of(e->kf, from->group, "default");
				o.def = def && g_regex_match_simple("^#[0-9a-fA-F]{6}$", def, 0, 0) ? g_steal_pointer(&def) : g_strdup("#ffffff");
			} else {
				o.def = g_strdup(g_ascii_dtostr(num, sizeof num, from->def));
			}
			settings_add_option(g_memdup2(&o, sizeof o));
		}
	}
}

// The chosen window effect, for niri's animations section.
void extras_effect_kdl(GKeyFile *kf, GString *s) {
	static const char *const parts[] = {"open", "close", "minimize"};
	g_autofree char *id = settings_get_string(kf, "animations", "effect");
	LnomeExtra *e = id && strcmp(id, "none") ? lnome_extra_find("effects", id) : NULL;
	gboolean minimize = settings_get_bool(kf, "animations", "minimize");
	for (size_t i = 0; i < G_N_ELEMENTS(parts); i++) {
		gboolean mini = !strcmp(parts[i], "minimize");
		if (mini && !minimize) {
			g_string_append(s, "    window-minimize {\n        off\n    }\n");
			continue;
		}
		g_autofree char *file = g_strconcat(parts[i], ".glsl", NULL);
		g_autofree char *glsl = e ? lnome_extra_text(e, file, 64 * 1024) : NULL;
		if (!glsl)
			continue;
		if (strstr(glsl, "\"#")) { // would end the string it goes in
			g_warning("window effect %s: %s has \"# in it", e->id, file);
			continue;
		}
		g_autofree char *ms = g_strconcat(parts[i], "-ms", NULL), *curve = g_strconcat(parts[i], "-curve", NULL);
		int d = g_key_file_get_integer(e->kf, "effect", ms, NULL);
		g_autofree char *c = g_key_file_get_string(e->kf, "effect", curve, NULL);
		static const char *const curves[] = {"linear", "ease-out-quad", "ease-out-cubic", "ease-out-expo", NULL};
		g_string_append_printf(s, "    window-%s {\n        duration-ms %d\n        curve \"%s\"\n        custom-shader r##\"%s\"##\n    }\n",
			parts[i], d ? CLAMP(d, 50, 1000) : 250, c && g_strv_contains(curves, c) ? c : "ease-out-quad", glsl);
	}
	lnome_extra_free(e);
}
