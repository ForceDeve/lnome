// lnome-settings: the Apps, Default Apps and Startup Apps pages.
//
// Defaults go to ~/.config/lnome-mimeapps.list, which only counts in lnome: other desktops keep
// theirs. Startup apps are XDG autostart files; switching one off puts a copy with
// "NotShowIn=lnome" in ~/.config/autostart, so that counts only in lnome too.
// What Flatpak apps may use: `flatpak override --user` (other apps can use everything).
#include "apps.h"

#include <glib/gstdio.h>
#include <string.h>

// ---- default apps ----------------------------------------------------------------------------

const AppKind APP_KINDS[] = {
	{"Web", NULL, {"x-scheme-handler/https", "x-scheme-handler/http", "text/html", "application/xhtml+xml"}},
	{"Mail", NULL, {"x-scheme-handler/mailto"}},
	{"Calendar", NULL, {"text/calendar", "x-scheme-handler/webcal"}},
	{"Music", NULL, {"audio/mpeg", "audio/flac", "audio/ogg", "audio/mp4", "audio/x-wav", "audio/x-vorbis+ogg", "audio/x-opus+ogg", "audio/aac"}},
	{"Video", NULL, {"video/mp4", "video/x-matroska", "video/webm", "video/ogg", "video/quicktime", "video/x-msvideo", "video/mpeg"}},
	{"Photos", NULL, {"image/jpeg", "image/png", "image/gif", "image/webp", "image/tiff", "image/bmp", "image/svg+xml", "image/heif", "image/avif"}},
	{"Documents", "PDF files", {"application/pdf"}},
	{"Text files", "And source code, if the app takes it", {"text/plain"}},
	{"Folders", NULL, {"inode/directory"}},
	{"Archives", "Zip and tar files", {"application/zip", "application/x-tar", "application/x-compressed-tar", "application/x-7z-compressed", "application/vnd.rar"}},
	{"Torrents", NULL, {"application/x-bittorrent", "x-scheme-handler/magnet"}},
};

const guint N_APP_KINDS = G_N_ELEMENTS(APP_KINDS);
#define GROUP "Default Applications"

static char *mime_path(void) {
	return g_build_filename(g_get_user_config_dir(), "lnome-mimeapps.list", NULL);
}

static GKeyFile *mime_load(void) {
	g_autofree char *path = mime_path();
	GKeyFile *kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	return kf;
}

static void mime_save(GKeyFile *kf) {
	g_autofree char *path = mime_path();
	g_autoptr(GError) err = NULL;
	if (!g_key_file_save_to_file(kf, path, &err))
		tell("The default app couldn't be saved", err->message);
}

static gboolean kind_has(int kind, const char *type) {
	return kind < 0 || g_strv_contains(APP_KINDS[kind].types, type) || (kind == APP_KIND_TEXT && is_plain_text(type));
}

// Takes `id` out of kind `kind` (-1: out of everything).
static void mime_remove(GKeyFile *kf, int kind, const char *id) {
	g_auto(GStrv) types = g_key_file_get_keys(kf, GROUP, NULL, NULL);
	for (char **t = types; t && *t; t++) {
		g_auto(GStrv) apps = g_key_file_get_string_list(kf, GROUP, *t, NULL, NULL);
		if (kind_has(kind, *t) && apps && !g_strcmp0(apps[0], id))
			g_key_file_remove_key(kf, GROUP, *t, NULL);
	}
}

// The one lnome uses: its own list first, then the system's.
static char *default_id(const char *type) {
	g_autoptr(GKeyFile) kf = mime_load();
	g_auto(GStrv) own = g_key_file_get_string_list(kf, GROUP, type, NULL, NULL);
	if (own && own[0])
		return g_strdup(own[0]);
	g_autoptr(GAppInfo) a = g_app_info_get_default_for_type(type, FALSE);
	return a ? g_strdup(g_app_info_get_id(a)) : NULL;
}

void default_set(int kind, GAppInfo *app, const char *id) {
	g_autoptr(GKeyFile) kf = mime_load();
	if (kind >= 0) {
		g_autofree char *before = default_id(APP_KINDS[kind].types[0]);
		if (before)
			mime_remove(kf, kind, before); // the types only that one takes
		g_key_file_set_string(kf, GROUP, APP_KINDS[kind].types[0], id);
	}
	const char **types = g_app_info_get_supported_types(app);
	for (; types && *types; types++)
		if (kind_has(kind, *types))
			g_key_file_set_string(kf, GROUP, *types, id);
	mime_save(kf);
}

void default_forget(const char *id) {
	g_autoptr(GKeyFile) kf = mime_load();
	mime_remove(kf, -1, id);
	mime_save(kf);
}

// Something that can be picked.
typedef struct {
	GAppInfo *app;      // an installed app; NULL: one of FHI's
	gboolean in_terminal; // `app` has to run in FHI
	char *id;           // FHI's app
} Choice;

static void choice_free(gpointer p) {
	Choice *c = p;
	g_clear_object(&c->app);
	g_free(c->id);
	g_free(c);
}

static gboolean refresh_later(gpointer _) {
	default_refresh();
	return G_SOURCE_REMOVE;
}

static void on_default(GObject *dd, GParamSpec *ps, gpointer i) {
	GPtrArray *choices = g_object_get_data(dd, "choices");
	guint at = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (at >= choices->len)
		return;
	const Choice *c = choices->pdata[at];
	if (c->app && !c->in_terminal) {
		default_set(GPOINTER_TO_INT(i), c->app, g_app_info_get_id(c->app));
		return;
	}
	g_autofree char *id = c->app ? term_app_from(c->app) : g_strdup(c->id);
	g_autoptr(GAppInfo) app = id ? term_app_desktop(id) : NULL;
	if (app) {
		g_autofree char *desktop = term_app_desktop_id(id);
		default_set(GPOINTER_TO_INT(i), app, desktop);
	}
	g_timeout_add(400, refresh_later, NULL); // once the list has closed
}

static GtkWidget *holders[G_N_ELEMENTS(APP_KINDS)];

static guint choose(GPtrArray *choices, GtkStringList *names, GAppInfo *app, gboolean in_terminal, const char *id, const char *name) {
	Choice *c = g_new0(Choice, 1);
	c->app = app ? g_object_ref(app) : NULL;
	c->in_terminal = in_terminal;
	c->id = g_strdup(id);
	g_ptr_array_add(choices, c);
	gtk_string_list_append(names, name);
	return choices->len - 1;
}

static GtkWidget *default_dropdown(int kind) {
	const char *type = APP_KINDS[kind].types[0];
	g_autofree char *now = default_id(type);
	gboolean fhi = term_apps_there();
	g_autoptr(GPtrArray) terms = fhi ? term_apps() : g_ptr_array_new();
	GPtrArray *choices = g_ptr_array_new_with_free_func(choice_free);
	GtkStringList *names = gtk_string_list_new(NULL);
	guint selected = GTK_INVALID_LIST_POSITION;
	for (guint i = 0; i < terms->len; i++) {
		const TermApp *t = terms->pdata[i];
		g_autofree char *id = term_app_desktop_id(t->id), *label = term_app_label(t);
		gboolean is = !g_strcmp0(id, now);
		if (!is && (!term_app_takes(t, type) || !term_app_installed(t)))
			continue;
		guint at = choose(choices, names, NULL, TRUE, t->id, label);
		if (is)
			selected = at;
	}
	GList *all = g_app_info_get_all_for_type(type);
	for (GList *l = all; l; l = l->next) {
		const char *id = g_app_info_get_id(l->data);
		if (!id || (fhi && g_str_has_prefix(id, "fhi-")))
			continue;
		gboolean is = !g_strcmp0(id, now);
		gboolean term = fhi && !is && G_IS_DESKTOP_APP_INFO(l->data) && g_desktop_app_info_get_boolean(l->data, "Terminal");
		gboolean twice = FALSE;
		for (guint i = 0; term && i < terms->len; i++)
			twice |= term_app_takes(terms->pdata[i], type) && term_app_runs(terms->pdata[i], g_app_info_get_executable(l->data));
		if (twice)
			continue;
		g_autofree char *label = term ? g_strdup_printf("%s (FHI)", g_app_info_get_name(l->data)) : g_strdup(g_app_info_get_name(l->data));
		guint at = choose(choices, names, l->data, term, NULL, label);
		if (is)
			selected = at;
	}
	g_list_free_full(all, g_object_unref);
	if (now && selected == GTK_INVALID_LIST_POSITION) { // the default, though it doesn't say it takes these
		g_autoptr(GDesktopAppInfo) a = g_desktop_app_info_new(now);
		if (a)
			selected = choose(choices, names, G_APP_INFO(a), FALSE, NULL, g_app_info_get_name(G_APP_INFO(a)));
	}
	if (!choices->len) { // nothing can open it
		g_ptr_array_unref(choices);
		g_object_unref(names);
		return NULL;
	}
	GtkWidget *dd = gtk_drop_down_new(G_LIST_MODEL(names), NULL);
	gtk_drop_down_set_selected(GTK_DROP_DOWN(dd), selected);
	g_object_set_data_full(G_OBJECT(dd), "choices", choices, (GDestroyNotify)g_ptr_array_unref);
	g_signal_connect(dd, "notify::selected", G_CALLBACK(on_default), GINT_TO_POINTER(kind));
	return dd;
}

void default_refresh(void) {
	for (guint i = 0; i < N_APP_KINDS; i++) {
		if (!holders[i])
			return;
		GtkWidget *old = gtk_widget_get_first_child(holders[i]), *dd = default_dropdown((int)i);
		if (old)
			gtk_box_remove(GTK_BOX(holders[i]), old);
		if (dd)
			gtk_box_append(GTK_BOX(holders[i]), dd);
		gtk_widget_set_visible(gtk_widget_get_ancestor(holders[i], GTK_TYPE_LIST_BOX_ROW), dd != NULL);
	}
	term_apps_fill();
}

GtkWidget *default_apps_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	add_heading(column, "Open these with");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	for (guint i = 0; i < N_APP_KINDS; i++) {
		holders[i] = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
		gtk_widget_set_valign(holders[i], GTK_ALIGN_CENTER);
		gtk_list_box_append(GTK_LIST_BOX(list), make_row(APP_KINDS[i].title, APP_KINDS[i].subtitle, holders[i]));
	}
	add_note(column, "Only in lnome: other desktops keep their own.");
	term_apps_section(column);
	add_heading(column, "USB sticks and memory cards");
	list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("When one is plugged in", "What's shown, and whether it opens by itself",
		link_button("Pop-ups", "popups")));
	default_refresh();
	g_signal_connect(scroll, "map", G_CALLBACK(default_refresh), NULL); // apps come and go
	return scroll;
}

// ---- startup apps ----------------------------------------------------------------------------

static struct {
	GtkWidget *list, *none;
} su;

#define DESKTOP G_KEY_FILE_DESKTOP_GROUP
#define OFF_COPY "X-lnome-Copy" // the file is a copy of the system's, made to switch it off
#define ADDED "X-lnome-Added"   // made by this page

static char *autostart_path(const char *id) {
	return g_build_filename(g_get_user_config_dir(), "autostart", id, NULL);
}

static char *system_autostart(const char *id) {
	for (const char *const *d = g_get_system_config_dirs(); *d; d++) {
		char *p = g_build_filename(*d, "autostart", id, NULL);
		if (g_file_test(p, G_FILE_TEST_EXISTS))
			return p;
		g_free(p);
	}
	return NULL;
}

static gboolean lists(GKeyFile *kf, const char *key, const char *desktop) {
	g_auto(GStrv) l = g_key_file_get_string_list(kf, DESKTOP, key, NULL, NULL);
	return l && g_strv_contains((const char *const *)l, desktop);
}

static GKeyFile *autostart_load(const char *id) {
	g_autofree char *own = autostart_path(id), *sys = system_autostart(id);
	GKeyFile *kf = g_key_file_new();
	if (g_key_file_load_from_file(kf, own, G_KEY_FILE_KEEP_TRANSLATIONS, NULL) ||
		(sys && g_key_file_load_from_file(kf, sys, G_KEY_FILE_KEEP_TRANSLATIONS, NULL)))
		return kf;
	g_key_file_unref(kf);
	return NULL;
}

static gboolean autostart_save(GKeyFile *kf, const char *id) {
	g_autofree char *path = autostart_path(id), *dir = g_path_get_dirname(path);
	g_mkdir_with_parents(dir, 0700);
	g_autoptr(GError) err = NULL;
	if (g_key_file_save_to_file(kf, path, &err))
		return TRUE;
	tell("That couldn't be saved", err->message);
	return FALSE;
}

static void on_startup(GObject *sw, GParamSpec *ps, gpointer id) {
	gboolean on = gtk_switch_get_active(GTK_SWITCH(sw));
	g_autoptr(GKeyFile) kf = autostart_load(id);
	if (!kf)
		return;
	g_autofree char *sys = system_autostart(id), *own = autostart_path(id);
	if (on && sys && g_key_file_get_boolean(kf, DESKTOP, OFF_COPY, NULL)) {
		g_unlink(own); // the system's counts again
		return;
	}
	g_auto(GStrv) l = g_key_file_get_string_list(kf, DESKTOP, "NotShowIn", NULL, NULL);
	g_autoptr(GPtrArray) out = g_ptr_array_new();
	for (char **x = l; x && *x; x++)
		if (strcmp(*x, "lnome"))
			g_ptr_array_add(out, *x);
	if (on) {
		g_key_file_remove_key(kf, DESKTOP, "Hidden", NULL);
	} else {
		g_ptr_array_add(out, (gpointer) "lnome");
		if (sys && !g_file_test(own, G_FILE_TEST_EXISTS))
			g_key_file_set_boolean(kf, DESKTOP, OFF_COPY, TRUE);
	}
	if (out->len)
		g_key_file_set_string_list(kf, DESKTOP, "NotShowIn", (const char *const *)out->pdata, out->len);
	else
		g_key_file_remove_key(kf, DESKTOP, "NotShowIn", NULL);
	autostart_save(kf, id);
}

static void startup_fill(void);

static void on_startup_remove(GtkButton *b, gpointer id) {
	g_autofree char *path = autostart_path(id);
	g_unlink(path);
	startup_fill();
}

static int by_text(const void *a, const void *b) {
	return g_utf8_collate(*(char *const *)a, *(char *const *)b);
}

static void startup_fill(void) {
	clear_list(su.list);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) dirs = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(dirs, g_build_filename(g_get_user_config_dir(), "autostart", NULL));
	for (const char *const *d = g_get_system_config_dirs(); *d; d++)
		g_ptr_array_add(dirs, g_build_filename(*d, "autostart", NULL));
	for (guint i = 0; i < dirs->len; i++) {
		g_autoptr(GDir) dir = g_dir_open(dirs->pdata[i], 0, NULL);
		for (const char *f; dir && (f = g_dir_read_name(dir));)
			if (g_str_has_suffix(f, ".desktop") && g_hash_table_add(seen, g_strdup(f)))
				g_ptr_array_add(ids, g_strdup(f));
	}
	qsort(ids->pdata, ids->len, sizeof(gpointer), by_text);
	guint shown = 0;
	for (guint i = 0; i < ids->len; i++) {
		const char *id = ids->pdata[i];
		g_autoptr(GKeyFile) kf = autostart_load(id);
		if (!kf || g_key_file_get_boolean(kf, DESKTOP, "NoDisplay", NULL))
			continue; // parts of the system
		if (g_key_file_has_key(kf, DESKTOP, "OnlyShowIn", NULL) && !lists(kf, "OnlyShowIn", "lnome") && !lists(kf, "OnlyShowIn", "GNOME"))
			continue; // another desktop's
		g_autofree char *try = g_key_file_get_string(kf, DESKTOP, "TryExec", NULL);
		g_autofree char *found = try ? g_find_program_in_path(try) : NULL;
		g_autofree char *exec = g_key_file_get_string(kf, DESKTOP, "Exec", NULL);
		if ((try && !found) || !exec)
			continue;
		g_autofree char *name = g_key_file_get_locale_string(kf, DESKTOP, "Name", NULL, NULL);
		g_autofree char *comment = g_key_file_get_locale_string(kf, DESKTOP, "Comment", NULL, NULL);
		g_autofree char *icon = g_key_file_get_string(kf, DESKTOP, "Icon", NULL);
		LiveRow r = live_row("application-x-executable");
		if (icon && g_path_is_absolute(icon))
			gtk_image_set_from_file(GTK_IMAGE(r.icon), icon);
		else if (icon)
			gtk_image_set_from_icon_name(GTK_IMAGE(r.icon), icon);
		gtk_image_set_pixel_size(GTK_IMAGE(r.icon), 32);
		live_row_text(&r, name ? name : id, comment && *comment ? comment : exec);
		gtk_label_set_ellipsize(GTK_LABEL(r.subtitle), PANGO_ELLIPSIZE_END);
		gtk_label_set_wrap(GTK_LABEL(r.subtitle), FALSE);
		char *keep = g_strdup(id);
		g_object_set_data_full(G_OBJECT(r.row), "id", keep, g_free);
		if (g_key_file_get_boolean(kf, DESKTOP, ADDED, NULL)) {
			GtkWidget *del = live_row_add(&r, gtk_button_new_from_icon_name("user-trash-symbolic"));
			gtk_widget_add_css_class(del, "flat");
			gtk_widget_set_tooltip_text(del, "Remove");
			g_signal_connect(del, "clicked", G_CALLBACK(on_startup_remove), keep);
		}
		GtkWidget *sw = live_row_add(&r, gtk_switch_new());
		gtk_switch_set_active(GTK_SWITCH(sw), !g_key_file_get_boolean(kf, DESKTOP, "Hidden", NULL) && !lists(kf, "NotShowIn", "lnome"));
		g_signal_connect(sw, "notify::active", G_CALLBACK(on_startup), keep);
		gtk_list_box_append(GTK_LIST_BOX(su.list), r.row);
		shown++;
	}
	gtk_widget_set_visible(su.list, shown > 0);
	gtk_widget_set_visible(su.none, shown == 0);
}

static void startup_add(GAppInfo *a) {
	const char *id = g_app_info_get_id(a);
	const char *file = G_IS_DESKTOP_APP_INFO(a) ? g_desktop_app_info_get_filename(G_DESKTOP_APP_INFO(a)) : NULL;
	g_autoptr(GKeyFile) kf = g_key_file_new();
	if (!id || !file || !g_key_file_load_from_file(kf, file, G_KEY_FILE_KEEP_TRANSLATIONS, NULL))
		return;
	g_autofree char *own = autostart_path(id);
	if (g_file_test(own, G_FILE_TEST_EXISTS))
		return; // it's in the list: its switch does it
	g_key_file_set_string_list(kf, DESKTOP, "OnlyShowIn", (const char *const[]){"lnome"}, 1);
	g_key_file_remove_key(kf, DESKTOP, "NotShowIn", NULL);
	g_key_file_remove_key(kf, DESKTOP, "NoDisplay", NULL);
	g_key_file_set_boolean(kf, DESKTOP, ADDED, TRUE);
	autostart_save(kf, id);
}

// ---- picking an app --------------------------------------------------------------------------

static int by_app_name(gconstpointer a, gconstpointer b) {
	g_autofree char *x = g_utf8_casefold(g_app_info_get_name((GAppInfo *)a), -1), *y = g_utf8_casefold(g_app_info_get_name((GAppInfo *)b), -1);
	return g_utf8_collate(x, y);
}

static GList *all_apps(void) {
	GList *out = NULL, *all = g_app_info_get_all();
	for (GList *l = all; l; l = l->next)
		if (g_app_info_should_show(l->data) && g_app_info_get_id(l->data))
			out = g_list_prepend(out, g_object_ref(l->data));
	g_list_free_full(all, g_object_unref);
	return g_list_sort(out, by_app_name);
}

static gboolean row_matches(GtkListBoxRow *row, gpointer search) {
	const char *text = g_object_get_data(G_OBJECT(row), "text");
	g_autofree char *want = g_utf8_casefold(gtk_editable_get_text(GTK_EDITABLE(search)), -1);
	return !text || strstr(text, want);
}

static void on_search(GtkEditable *e, gpointer list) {
	gtk_list_box_invalidate_filter(GTK_LIST_BOX(list));
}

static LiveRow app_row(GAppInfo *a, const char *subtitle) {
	LiveRow r = live_row("application-x-executable");
	if (g_app_info_get_icon(a))
		gtk_image_set_from_gicon(GTK_IMAGE(r.icon), g_app_info_get_icon(a));
	gtk_image_set_pixel_size(GTK_IMAGE(r.icon), 32);
	live_row_text(&r, g_app_info_get_name(a), subtitle);
	g_object_set_data_full(G_OBJECT(r.row), "app", g_object_ref(a), g_object_unref);
	g_object_set_data_full(G_OBJECT(r.row), "text", g_utf8_casefold(g_app_info_get_name(a), -1), g_free);
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(r.row), TRUE);
	return r;
}

static void on_pick(GtkListBox *box, GtkListBoxRow *row, gpointer window) {
	startup_add(g_object_get_data(G_OBJECT(row), "app"));
	gtk_window_close(window);
	startup_fill();
}

static void on_startup_add(GtkButton *b, gpointer _) {
	Dialog d = dialog_new("Start an app with lnome", NULL);
	GtkWidget *search = gtk_search_entry_new();
	gtk_box_append(GTK_BOX(d.column), search);
	GtkWidget *scroll = gtk_scrolled_window_new();
	gtk_widget_set_size_request(scroll, 420, 400);
	GtkWidget *list = new_list();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
	gtk_box_append(GTK_BOX(d.column), scroll);
	GList *apps = all_apps();
	for (GList *l = apps; l; l = l->next)
		gtk_list_box_append(GTK_LIST_BOX(list), app_row(l->data, NULL).row);
	g_list_free_full(apps, g_object_unref);
	gtk_list_box_set_filter_func(GTK_LIST_BOX(list), row_matches, search, NULL);
	g_signal_connect(search, "search-changed", G_CALLBACK(on_search), list);
	g_signal_connect(list, "row-activated", G_CALLBACK(on_pick), d.window);
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	gtk_window_present(GTK_WINDOW(d.window));
}

static void on_startup_map(GtkWidget *w, gpointer _) {
	startup_fill();
}

GtkWidget *startup_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	add_heading(column, "Started when you log in");
	su.none = add_note(column, "Nothing yet.");
	su.list = new_list();
	gtk_box_append(GTK_BOX(column), su.list);
	GtkWidget *add = gtk_button_new_with_label("Add an App…");
	gtk_widget_set_halign(add, GTK_ALIGN_START);
	gtk_widget_set_margin_top(add, 12);
	g_signal_connect(add, "clicked", G_CALLBACK(on_startup_add), NULL);
	gtk_box_append(GTK_BOX(column), add);
	add_note(column, "Only in lnome: other desktops keep their own.");
	g_signal_connect(scroll, "map", G_CALLBACK(on_startup_map), NULL);
	return scroll;
}

// ---- apps ------------------------------------------------------------------------------------

static struct {
	GtkWidget *list, *search;
} ap;

// What a Flatpak may use: the list and value in its [Context], and how `flatpak override` calls it.
static const struct {
	const char *title, *subtitle, *list, *value, *on, *off;
} USES[] = {
	{"Internet", NULL, "shared", "network", "--share=network", "--unshare=network"},
	{"Your files", "Everything in your home folder. Off: only what you open in it", "filesystems", "home", "--filesystem=home", "--nofilesystem=home"},
	{"Sound and microphone", NULL, "sockets", "pulseaudio", "--socket=pulseaudio", "--nosocket=pulseaudio"},
	{"Webcam and other devices", "Game controllers too", "devices", "all", "--device=all", "--nodevice=all"},
	{"Graphics card", NULL, "devices", "dri", "--device=dri", "--nodevice=dri"},
	{"Bluetooth", NULL, "features", "bluetooth", "--allow=bluetooth", "--disallow=bluetooth"},
};

// 1 yes, 0 no, -1 not said.
static int says(GKeyFile *kf, const char *list, const char *value) {
	g_auto(GStrv) l = g_key_file_get_string_list(kf, "Context", list, NULL, NULL);
	int said = -1;
	for (char **x = l; x && *x; x++) {
		gboolean no = **x == '!';
		g_auto(GStrv) w = g_strsplit(*x + no, ":", 2); // "home:ro"
		if (!strcmp(w[0], value) || (!strcmp(value, "home") && !strcmp(w[0], "host") && !no))
			said = !no;
	}
	return said;
}

static GKeyFile *key_file_of(char *text) {
	GKeyFile *kf = g_key_file_new();
	if (text)
		g_key_file_load_from_data(kf, text, -1, G_KEY_FILE_NONE, NULL);
	g_free(text);
	return kf;
}

static void on_use(GObject *sw, GParamSpec *ps, gpointer i) {
	int n = GPOINTER_TO_INT(i);
	gboolean on = gtk_switch_get_active(GTK_SWITCH(sw));
	const char *id = g_object_get_data(sw, "id");
	// "host" counts as all files too.
	const char *host = !on && !strcmp(USES[n].value, "home") ? "--nofilesystem=host" : NULL;
	const char *argv[] = {"flatpak", "override", "--user", on ? USES[n].on : USES[n].off, host ? host : id, host ? id : NULL, NULL};
	spawn_detached(argv);
}

static void on_reset(GtkButton *b, gpointer id) {
	const char *argv[] = {"flatpak", "override", "--user", "--reset", id, NULL};
	g_free(command_output(argv));
	gtk_window_close(GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(b))));
}

static void on_size(GObject *src, GAsyncResult *res, gpointer label) {
	g_autofree char *out = NULL;
	if (g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, &out, NULL, NULL) && out && *out) {
		g_autofree char *size = g_format_size(g_ascii_strtoull(out, NULL, 10));
		gtk_label_set_text(label, size);
	}
	g_object_unref(label);
}

static void on_open_app(GtkButton *b, gpointer a) {
	g_app_info_launch(a, NULL, NULL, NULL);
}

static void on_app(GtkListBox *box, GtkListBoxRow *row, gpointer _) {
	GAppInfo *a = g_object_get_data(G_OBJECT(row), "app");
	g_autofree char *flatpak = G_IS_DESKTOP_APP_INFO(a) ? g_desktop_app_info_get_string(G_DESKTOP_APP_INFO(a), "X-Flatpak") : NULL;
	Dialog d = dialog_new(g_app_info_get_name(a), g_app_info_get_description(a));
	GtkWidget *list = new_list();
	if (flatpak) {
		GtkWidget *h = add_heading(d.column, "What it may use, from its next start");
		gtk_widget_set_margin_top(h, 4);
		gtk_box_append(GTK_BOX(d.column), list);
		g_autoptr(GKeyFile) asks = key_file_of(command_output((const char *const[]){"flatpak", "info", "-M", flatpak, NULL}));
		g_autoptr(GKeyFile) mine = key_file_of(command_output((const char *const[]){"flatpak", "override", "--user", "--show", flatpak, NULL}));
		for (size_t i = 0; i < G_N_ELEMENTS(USES); i++) {
			int said = says(mine, USES[i].list, USES[i].value);
			GtkWidget *sw = gtk_switch_new();
			gtk_switch_set_active(GTK_SWITCH(sw), (said >= 0 ? said : says(asks, USES[i].list, USES[i].value)) == 1);
			g_object_set_data_full(G_OBJECT(sw), "id", g_strdup(flatpak), g_free);
			g_signal_connect(sw, "notify::active", G_CALLBACK(on_use), GINT_TO_POINTER((int)i));
			GtkWidget *r = make_row(USES[i].title, USES[i].subtitle, sw);
			sidebar_forget_row(r);
			gtk_list_box_append(GTK_LIST_BOX(list), r);
		}
		list = new_list();
		gtk_box_append(GTK_BOX(d.column), list);
		gtk_widget_set_margin_top(list, 6);
		GtkWidget *size = gtk_label_new("…");
		g_autofree char *data = g_build_filename(g_get_home_dir(), ".var/app", flatpak, NULL);
		GSubprocess *du = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL, "du", "-sxb", data, NULL);
		if (du)
			g_subprocess_communicate_utf8_async(du, NULL, NULL, on_size, g_object_ref(size));
		g_clear_object(&du);
		GtkWidget *r = make_row("Its data", "Settings and files it keeps", size);
		sidebar_forget_row(r);
		gtk_list_box_append(GTK_LIST_BOX(list), r);
		char *id = g_strdup(flatpak);
		g_object_set_data_full(G_OBJECT(d.window), "flatpak", id, g_free);
		dialog_button(&d, "As It Asks For", NULL, G_CALLBACK(on_reset), id);
	} else {
		GtkWidget *l = add_note(d.column, "Part of the system, not in a sandbox: it can use everything you can.");
		gtk_label_set_max_width_chars(GTK_LABEL(l), 48);
		g_object_ref_sink(list);
		g_object_unref(list);
	}
	GtkWidget *open = dialog_button(&d, "Open", NULL, G_CALLBACK(on_open_app), a);
	g_object_set_data_full(G_OBJECT(open), "app", g_object_ref(a), g_object_unref);
	dialog_button(&d, "Done", "suggested-action", NULL, NULL);
	gtk_window_present(GTK_WINDOW(d.window));
}

static void on_apps_map(GtkWidget *w, gpointer _) {
	clear_list(ap.list);
	GList *apps = all_apps();
	for (GList *l = apps; l; l = l->next) {
		g_autofree char *flatpak = G_IS_DESKTOP_APP_INFO(l->data) ? g_desktop_app_info_get_string(l->data, "X-Flatpak") : NULL;
		LiveRow r = app_row(l->data, flatpak ? "Flatpak" : NULL);
		live_row_add(&r, gtk_image_new_from_icon_name("go-next-symbolic"));
		gtk_list_box_append(GTK_LIST_BOX(ap.list), r.row);
	}
	g_list_free_full(apps, g_object_unref);
}

GtkWidget *apps_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	ap.search = gtk_search_entry_new();
	gtk_widget_set_margin_top(ap.search, 12);
	gtk_widget_set_margin_bottom(ap.search, 12);
	gtk_box_append(GTK_BOX(column), ap.search);
	ap.list = new_list();
	gtk_box_append(GTK_BOX(column), ap.list);
	gtk_list_box_set_filter_func(GTK_LIST_BOX(ap.list), row_matches, ap.search, NULL);
	g_signal_connect(ap.search, "search-changed", G_CALLBACK(on_search), ap.list);
	g_signal_connect(ap.list, "row-activated", G_CALLBACK(on_app), NULL);
	g_signal_connect(scroll, "map", G_CALLBACK(on_apps_map), NULL);
	return scroll;
}
