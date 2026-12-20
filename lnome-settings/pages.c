// lnome-settings: pages that come with packages (page.h): loading them, and showing or hiding
// them while Settings runs, as packages are installed and removed.
#include "page.h"

#include <string.h>

typedef struct {
	char *path;
	const LnomeSettingsPage *page;
	gboolean there; // its file is (a loaded library can't be let go of, only hidden)
	GtkWidget *widget;
} Package;

static GPtrArray *packages; // Package*
static GPtrArray *monitors;
static struct {
	GtkStack *stack; // NULL: there's no window
	void (*changed)(void);
	guint rescan_id;
} pg;

// Where packages put them; a page found twice is the first one's.
static GStrv dirs(void) {
	const char *test = g_getenv("LNOME_SETTINGS_PAGES");
	GStrvBuilder *b = g_strv_builder_new();
	if (test) {
		g_strv_builder_add(b, test);
	} else {
		g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
		if (exe) {
			g_autofree char *bin = g_path_get_dirname(exe);
			g_autofree char *prefix = g_path_get_dirname(bin);
			g_autofree char *own = g_build_filename(prefix, "lib/lnome/settings", NULL);
			if (strcmp(prefix, "/usr") && strcmp(prefix, "/usr/local"))
				g_strv_builder_add(b, own);
		}
		g_strv_builder_add(b, "/usr/local/lib/lnome/settings");
		g_strv_builder_add(b, "/usr/lib/lnome/settings");
	}
	GStrv out = g_strv_builder_end(b);
	g_strv_builder_unref(b);
	return out;
}

static Package *by_path(const char *path) {
	for (guint i = 0; i < packages->len; i++) {
		Package *p = g_ptr_array_index(packages, i);
		if (!strcmp(p->path, path))
			return p;
	}
	return NULL;
}

static gboolean name_taken(const char *name) {
	for (guint i = 0; i < packages->len; i++) {
		Package *p = g_ptr_array_index(packages, i);
		if (!strcmp(p->page->sidebar.page, name))
			return TRUE;
	}
	return FALSE;
}

static void load(const char *path) {
	GModule *m = g_module_open(path, G_MODULE_BIND_LOCAL);
	gpointer symbol = NULL;
	if (!m) {
		g_warning("settings package %s: %s", path, g_module_error());
		return;
	}
	const LnomeSettingsPage *page = g_module_symbol(m, LNOME_SETTINGS_PAGE_SYMBOL, &symbol) ? symbol : NULL;
	const char *wrong = !page				 ? "isn't a settings page"
		: page->abi != LNOME_SETTINGS_ABI	 ? "was built for another version of lnome Settings"
		: !page->title || !page->page || !page->sidebar.page || !page->sidebar.category || !page->sidebar.icon ||
			!page->sidebar.keywords			 ? "is incomplete"
		: !g_regex_match_simple("^[a-z0-9-]+$", page->sidebar.page, 0, 0) ? "has an odd name"
		: name_taken(page->sidebar.page)	 ? "has the name of a page there is already"
											 : NULL;
	if (wrong) {
		g_warning("settings package %s %s", path, wrong);
		g_module_close(m);
		return;
	}
	g_module_make_resident(m);
	for (size_t i = 0; i < page->n_options; i++)
		settings_add_option(&page->options[i]);
	Package *p = g_new0(Package, 1);
	p->path = g_strdup(path);
	p->page = page;
	p->there = TRUE;
	g_ptr_array_add(packages, p);
}

static int by_text(gconstpointer a, gconstpointer b) {
	return strcmp(*(char *const *)a, *(char *const *)b);
}

void pages_load(void) {
	extras_load();
	if (!packages)
		packages = g_ptr_array_new();
	for (guint i = 0; i < packages->len; i++)
		((Package *)g_ptr_array_index(packages, i))->there = FALSE;
	g_auto(GStrv) all = dirs();
	for (char **d = all; *d; d++) {
		g_autoptr(GDir) dir = g_dir_open(*d, 0, NULL);
		if (!dir)
			continue;
		g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
		const char *name;
		while ((name = g_dir_read_name(dir)))
			if (g_str_has_suffix(name, ".so"))
				g_ptr_array_add(names, g_build_filename(*d, name, NULL));
		g_ptr_array_sort(names, by_text);
		for (guint i = 0; i < names->len; i++) {
			const char *path = g_ptr_array_index(names, i);
			Package *p = by_path(path);
			if (p)
				p->there = TRUE;
			else
				load(path);
		}
	}
}

void pages_kdl(GKeyFile *kf, void (*each)(const char *name, const char *kdl, gpointer data), gpointer data) {
	for (guint i = 0; packages && i < packages->len; i++) {
		Package *p = g_ptr_array_index(packages, i);
		if (!p->there || !p->page->kdl)
			continue;
		GString *s = g_string_new(NULL);
		p->page->kdl(s, kf);
		each(p->page->sidebar.page, s->str, data);
		g_string_free(s, TRUE);
	}
}

// ---- in the window --------------------------------------------------------------------------

static void show_all(void) {
	if (!pg.stack)
		return;
	for (guint i = 0; i < packages->len; i++) {
		Package *p = g_ptr_array_index(packages, i);
		const char *name = p->page->sidebar.page;
		if (p->there && !p->widget) {
			if (gtk_stack_get_child_by_name(pg.stack, name)) {
				g_warning("settings package %s has the name of one of lnome Settings' own pages", p->path);
				continue;
			}
			p->widget = page_later(p->page->page, name, p->page->title);
			sidebar_add(&p->page->sidebar);
		} else if (p->widget) {
			if (!p->there && gtk_stack_get_visible_child(pg.stack) == p->widget)
				gtk_stack_set_visible_child(pg.stack, gtk_widget_get_first_child(GTK_WIDGET(pg.stack)));
			gtk_widget_set_visible(p->widget, p->there);
			sidebar_show(name, p->there);
		}
	}
}

static void watch(void);

static gboolean rescan(gpointer _) {
	pg.rescan_id = 0;
	watch(); // one of the folders may have come or gone
	pages_load();
	pg.changed(); // the new ones' options get their defaults before their rows are made
	show_all();
	return G_SOURCE_REMOVE;
}

static void on_dir(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent e, gpointer dir) {
	// Next to or above the folder (it isn't there yet): only what leads to it matters.
	if (!g_file_has_prefix(f, dir) && !g_file_equal(f, dir) && !g_file_has_prefix(dir, f))
		return;
	if (pg.rescan_id)
		g_source_remove(pg.rescan_id);
	pg.rescan_id = g_timeout_add(700, rescan, NULL); // once the package manager is done with it
}

// Each folder, or the nearest one above it that exists: one that doesn't would be looked for every
// few seconds for as long as Settings runs.
static void watch(void) {
	if (monitors)
		g_ptr_array_unref(monitors);
	monitors = g_ptr_array_new_with_free_func(g_object_unref);
	g_auto(GStrv) all = dirs();
	for (char **d = all; *d; d++) {
		GFile *dir = g_file_new_for_path(*d);
		g_autoptr(GFile) at = g_object_ref(dir);
		while (!g_file_query_exists(at, NULL)) {
			GFile *up = g_file_get_parent(at);
			if (!up)
				break;
			g_object_unref(at);
			at = up;
		}
		GFileMonitor *m = g_file_monitor_directory(at, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
		if (!m) {
			g_object_unref(dir);
			continue;
		}
		g_signal_connect_data(m, "changed", G_CALLBACK(on_dir), dir, (GClosureNotify)(void (*)(void))g_object_unref, 0);
		g_ptr_array_add(monitors, m);
	}
}

void pages_watch(void (*changed)(void)) {
	pg.changed = changed;
	watch();
}

void pages_into(GtkStack *stack) {
	pg.stack = stack;
	show_all();
}
