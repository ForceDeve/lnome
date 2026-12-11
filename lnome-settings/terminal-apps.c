// lnome-settings: terminal programs and scripts as default apps, in FHI.
//
// FHI (>= 0.1.9) has them in small files: ~/.config/fhi/apps/<id>.ini over <share>/fhi/apps/<id>.ini,
// and starts one with `FHI --run <id> <files>`. `FHI --app-default` would change other desktops'
// defaults too, so the desktop file (the one FHI would write) is made here, and the choice goes in
// lnome's own list (apps.c).
#include "apps.h"

#include <glib/gstdio.h>
#include <string.h>

#define GROUP "App"

static const char *const WHERE[] = {"tab", "window", "background"};

static struct {
	GtkWidget *box, *list;
} ta;

// ---- FHI's files -----------------------------------------------------------------------------

static char *own_path(const char *id) {
	g_autofree char *file = g_strconcat(id, ".ini", NULL);
	return g_build_filename(g_get_user_config_dir(), "fhi", "apps", file, NULL);
}

static char *shipped_dir(void) {
	for (const char *const *d = g_get_system_data_dirs(); *d; d++) {
		char *p = g_build_filename(*d, "fhi", "apps", NULL);
		if (g_file_test(p, G_FILE_TEST_IS_DIR))
			return p;
		g_free(p);
	}
	return NULL;
}

static char *shipped_path(const char *id) {
	g_autofree char *dir = shipped_dir(), *file = g_strconcat(id, ".ini", NULL);
	return dir ? g_build_filename(dir, file, NULL) : NULL;
}

gboolean term_apps_there(void) {
	g_autofree char *fhi = g_find_program_in_path("FHI"), *dir = shipped_dir();
	return fhi && dir;
}

// The same ones FHI allows.
static gboolean good_id(const char *id) {
	return *id && strlen(id) <= 64 && strspn(id, "abcdefghijklmnopqrstuvwxyz0123456789-_") == strlen(id);
}

static void term_app_free(gpointer p) {
	TermApp *t = p;
	g_free(t->id), g_free(t->name), g_free(t->command), g_free(t->types), g_free(t->where);
	g_free(t);
}

static TermApp *load(const char *id) {
	if (!good_id(id))
		return NULL;
	g_autofree char *own = own_path(id), *shipped = shipped_path(id);
	g_autoptr(GKeyFile) a = g_key_file_new(), b = g_key_file_new();
	TermApp *t = g_new0(TermApp, 1);
	t->own = g_key_file_load_from_file(a, own, G_KEY_FILE_NONE, NULL);
	t->shipped = shipped && g_key_file_load_from_file(b, shipped, G_KEY_FILE_NONE, NULL);
	if (!t->own && !t->shipped) {
		g_free(t);
		return NULL;
	}
	t->id = g_strdup(id);
	g_autofree char *hold = NULL;
	struct {
		const char *key;
		char **to;
	} keys[] = {{"Name", &t->name}, {"Command", &t->command}, {"Types", &t->types}, {"Where", &t->where}, {"Hold", &hold}};
	for (guint i = 0; i < G_N_ELEMENTS(keys); i++) {
		char *v = g_key_file_get_value(a, GROUP, keys[i].key, NULL); // as it is: backslashes are the command's
		*keys[i].to = g_strstrip(v ? v : (v = g_key_file_get_value(b, GROUP, keys[i].key, NULL)) ? v : g_strdup(""));
	}
	if (!*t->name) {
		g_free(t->name);
		t->name = g_strdup(id);
	}
	t->hold = !strcmp(hold, "true");
	return t;
}

static int by_name(gconstpointer a, gconstpointer b) {
	return g_utf8_collate((*(TermApp *const *)a)->name, (*(TermApp *const *)b)->name);
}

GPtrArray *term_apps(void) {
	GPtrArray *out = g_ptr_array_new_with_free_func(term_app_free);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autofree char *own = g_build_filename(g_get_user_config_dir(), "fhi", "apps", NULL), *shipped = shipped_dir();
	const char *dirs[] = {own, shipped};
	for (guint i = 0; i < G_N_ELEMENTS(dirs); i++) {
		g_autoptr(GDir) d = dirs[i] ? g_dir_open(dirs[i], 0, NULL) : NULL;
		const char *file;
		while (d && (file = g_dir_read_name(d))) {
			if (!g_str_has_suffix(file, ".ini"))
				continue;
			char *id = g_strndup(file, strlen(file) - 4);
			if (!g_hash_table_add(seen, id)) // frees it if it was there
				continue;
			TermApp *t = load(id);
			if (t)
				g_ptr_array_add(out, t);
		}
	}
	g_ptr_array_sort(out, by_name);
	return out;
}

static char *program_of(const TermApp *t) {
	g_auto(GStrv) argv = NULL;
	return g_shell_parse_argv(t->command, NULL, &argv, NULL) ? g_strdup(argv[0]) : NULL;
}

static gboolean runs_file(const char *path) {
	return g_file_test(path, G_FILE_TEST_IS_EXECUTABLE) && !g_file_test(path, G_FILE_TEST_IS_DIR);
}

// Looks where FHI does.
gboolean term_app_installed(const TermApp *t) {
	g_autofree char *p = program_of(t);
	if (!p)
		return FALSE;
	const char *home = g_get_home_dir();
	if (g_str_has_prefix(p, "~/")) {
		g_autofree char *path = g_build_filename(home, p + 2, NULL);
		return runs_file(path);
	}
	g_autofree char *found = g_find_program_in_path(p);
	const char *dirs[] = {".local/bin", "bin", ".cargo/bin", "go/bin"};
	for (guint i = 0; i < G_N_ELEMENTS(dirs) && !found && !strchr(p, '/'); i++) {
		g_autofree char *path = g_build_filename(home, dirs[i], p, NULL);
		if (runs_file(path))
			return TRUE;
	}
	return found != NULL;
}

gboolean term_app_runs(const TermApp *t, const char *program) {
	g_autofree char *p = program_of(t);
	g_autofree char *a = p ? g_path_get_basename(p) : NULL, *b = g_path_get_basename(program);
	return !g_strcmp0(a, b);
}

char *term_app_label(const TermApp *t) {
	g_autofree char *p = program_of(t), *program = p ? g_path_get_basename(p) : NULL;
	return g_strdup_printf("%s (FHI)", t->shipped && program ? program : t->name);
}

gboolean is_plain_text(const char *type) {
	static const char *const no[] = {"text/html", "text/calendar", "text/x-vcalendar", "text/vcard", "text/x-vcard",
		"text/directory", "text/rtf", "text/richtext", "text/csv", "text/tab-separated-values", "text/spreadsheet",
		"text/x-opml", "text/x-opml+xml", "text/x-uri", "text/uri-list", NULL};
	static const char *const yes[] = {"application/json", "application/xml", "application/x-shellscript",
		"application/x-yaml", "application/yaml", "application/toml", "application/javascript", "application/x-perl",
		"application/x-ruby", "application/x-php", "application/sql", "application/x-zerosize", "application/x-python",
		"application/x-awk", "application/x-lua", "application/typescript", "application/x-tcl", "application/x-cue", NULL};
	return !g_strv_contains(no, type) && (g_strv_contains(yes, type) || g_str_has_prefix(type, "text/"));
}

static gboolean matches(const char *pattern, const char *type) {
	return !strcmp(pattern, "@text") ? is_plain_text(type) : g_pattern_match_simple(pattern, type);
}

static char **type_words(const TermApp *t) {
	return g_strsplit_set(t->types, " ;,\t", -1);
}

gboolean term_app_takes(const TermApp *t, const char *type) {
	g_auto(GStrv) words = type_words(t);
	gboolean yes = FALSE;
	for (char **w = words; *w; w++) {
		if (**w == '!' && matches(*w + 1, type))
			return FALSE;
		yes |= **w && **w != '!' && matches(*w, type);
	}
	return yes;
}

// ---- for the desktop -------------------------------------------------------------------------

char *term_app_desktop_id(const char *id) { // FHI's name for it
	return g_strdup_printf("fhi-%s.desktop", id);
}

static char *desktop_path(const char *id) {
	g_autofree char *file = term_app_desktop_id(id);
	return g_build_filename(g_get_user_data_dir(), "applications", file, NULL);
}

static void update_database(void) {
	g_autofree char *dir = g_build_filename(g_get_user_data_dir(), "applications", NULL);
	const char *argv[] = {"update-desktop-database", dir, NULL};
	g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		NULL, NULL, NULL, NULL);
}

GAppInfo *term_app_desktop(const char *id) {
	TermApp *t = load(id);
	g_autofree char *fhi = g_find_program_in_path("FHI");
	if (!t || !fhi)
		return NULL;
	// Every type there is that it takes, and the ones written out in full.
	g_autoptr(GString) types = g_string_new(NULL);
	gboolean links = FALSE;
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	GList *all = g_content_types_get_registered();
	g_auto(GStrv) words = type_words(t);
	for (char **w = words; *w; w++)
		if (strchr(*w, '/') && **w != '!' && !strpbrk(*w, "*?"))
			all = g_list_prepend(all, g_strdup(*w));
	all = g_list_prepend(all, g_strdup("text/plain"));
	for (GList *l = all; l; l = l->next) {
		if (!term_app_takes(t, l->data) || !g_hash_table_add(seen, l->data))
			continue;
		g_string_append_printf(types, "%s;", (char *)l->data);
		links |= g_str_has_prefix(l->data, "x-scheme-handler/");
	}
	g_hash_table_remove_all(seen);
	g_list_free_full(all, g_free);

	g_autoptr(GKeyFile) kf = g_key_file_new();
	const char *g = G_KEY_FILE_DESKTOP_GROUP;
	g_autofree char *exec = g_strdup_printf("\"%s\" --run %s %s", fhi, t->id, links ? "%U" : "%F");
	g_autofree char *name = g_strdup_printf("%s (FHI)", t->name);
	g_key_file_set_string(kf, g, "Type", "Application");
	g_key_file_set_string(kf, g, "Name", name);
	g_key_file_set_string(kf, g, "Exec", exec);
	g_key_file_set_string(kf, g, "Icon", "fhi");
	g_key_file_set_string(kf, g, "Terminal", "false");
	g_key_file_set_value(kf, g, "MimeType", types->str);
	g_autofree char *path = desktop_path(id), *dir = g_path_get_dirname(path);
	g_mkdir_with_parents(dir, 0700);
	term_app_free(t);
	g_autoptr(GError) err = NULL;
	if (!g_key_file_save_to_file(kf, path, &err)) {
		tell("That app couldn't be added", err->message);
		return NULL;
	}
	update_database();
	return G_APP_INFO(g_desktop_app_info_new_from_filename(path));
}

static gboolean save(const char *id, const char *name, const char *command, const char *types, const char *where, gboolean hold) {
	g_autofree char *path = own_path(id), *dir = g_path_get_dirname(path);
	g_mkdir_with_parents(dir, 0700);
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	g_key_file_set_value(kf, GROUP, "Name", name);
	g_key_file_set_value(kf, GROUP, "Command", command);
	g_key_file_set_value(kf, GROUP, "Types", types);
	g_key_file_set_value(kf, GROUP, "Where", where);
	g_key_file_set_value(kf, GROUP, "Hold", hold ? "true" : "false");
	g_autoptr(GError) err = NULL;
	if (g_key_file_save_to_file(kf, path, &err))
		return TRUE;
	tell("That app couldn't be saved", err->message);
	return FALSE;
}

// "My Notes!" -> "my-notes"
static char *id_for(const char *name) {
	g_autofree char *ascii = g_str_to_ascii(name, NULL);
	GString *s = g_string_new(NULL);
	for (const char *c = ascii; *c && s->len < 40; c++)
		if (g_ascii_isalnum(*c))
			g_string_append_c(s, g_ascii_tolower(*c));
		else if (s->len && s->str[s->len - 1] != '-')
			g_string_append_c(s, '-');
	while (s->len && s->str[s->len - 1] == '-')
		g_string_truncate(s, s->len - 1);
	if (!s->len)
		g_string_append(s, "app");
	return g_string_free(s, FALSE);
}

static gboolean taken(const char *id) {
	TermApp *t = load(id);
	if (t)
		term_app_free(t);
	return t != NULL;
}

char *term_app_from(GAppInfo *a) {
	const char *file = g_app_info_get_id(a), *line = g_app_info_get_commandline(a);
	if (!file || !line)
		return NULL;
	g_autofree char *base = g_strndup(file, strlen(file) - (g_str_has_suffix(file, ".desktop") ? 8 : 0));
	char *id = id_for(base);
	if (taken(id)) // it was picked before
		return id;
	g_auto(GStrv) words = g_strsplit(line, " ", -1);
	g_autoptr(GString) command = g_string_new(NULL);
	for (char **w = words; *w; w++)
		if (**w && strcmp(*w, "%i") && strcmp(*w, "%c") && strcmp(*w, "%k"))
			g_string_append_printf(command, "%s%s", command->len ? " " : "", *w);
	const char **t = g_app_info_get_supported_types(a);
	g_autofree char *types = t ? g_strjoinv(" ", (char **)t) : g_strdup("");
	if (!save(id, g_app_info_get_name(a), command->str, types, "tab", FALSE))
		g_clear_pointer(&id, g_free);
	return id;
}

// ---- adding and changing one -----------------------------------------------------------------

static struct {
	GtkWidget *window, *name, *command, *kind, *types, *types_line, *where, *hold, *use, *note, *ok;
	char *id; // NULL: a new one
} ed;

static char *kind_types(guint kind) {
	return kind == APP_KIND_TEXT ? g_strdup("@text") : g_strjoinv(" ", (char **)APP_KINDS[kind].types);
}

static char *entry_text(GtkWidget *e) {
	return g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(e))));
}

static void on_edit_check(GObject *o, GParamSpec *ps, gpointer _) {
	gboolean other = gtk_drop_down_get_selected(GTK_DROP_DOWN(ed.kind)) >= N_APP_KINDS;
	gtk_widget_set_visible(ed.types_line, other);
	g_autofree char *name = entry_text(ed.name), *command = entry_text(ed.command), *types = entry_text(ed.types);
	g_autoptr(GError) err = NULL;
	gboolean parses = !*command || g_shell_parse_argv(command, NULL, NULL, &err);
	gtk_label_set_text(GTK_LABEL(ed.note), parses ? "The files go at the end of the command, or where %F is; %d is their folder."
		: "The command isn't right: is a quote missing?");
	gtk_widget_set_sensitive(ed.ok, *name && *command && parses && (!other || strchr(types, '/') || strstr(types, "@text")));
	// Without a terminal there is nothing to keep open.
	gtk_widget_set_sensitive(ed.hold, gtk_drop_down_get_selected(GTK_DROP_DOWN(ed.where)) < 2);
}

static void on_edit_changed(GtkEditable *e, gpointer _) {
	on_edit_check(NULL, NULL, NULL);
}

static void on_edit_save(GtkButton *b, gpointer _) {
	g_autofree char *name = entry_text(ed.name), *command = entry_text(ed.command);
	guint kind = gtk_drop_down_get_selected(GTK_DROP_DOWN(ed.kind));
	gboolean other = kind >= N_APP_KINDS, use = gtk_switch_get_active(GTK_SWITCH(ed.use));
	g_autofree char *types = other ? entry_text(ed.types) : kind_types(kind);
	g_autofree char *id = g_strdup(ed.id);
	if (!id) {
		g_autofree char *base = id_for(name);
		id = g_strdup(base);
		for (int i = 2; taken(id); i++) {
			g_free(id);
			id = g_strdup_printf("%s-%d", base, i);
		}
	}
	if (!save(id, name, command, types, WHERE[MIN(gtk_drop_down_get_selected(GTK_DROP_DOWN(ed.where)), 2)],
			gtk_switch_get_active(GTK_SWITCH(ed.hold))))
		return;
	gtk_window_close(GTK_WINDOW(ed.window));
	g_autoptr(GAppInfo) app = term_app_desktop(id);
	if (app && use) {
		g_autofree char *desktop = term_app_desktop_id(id);
		default_set(other ? -1 : (int)kind, app, desktop);
	}
	default_refresh();
}

static void edit(const char *id) {
	TermApp *t = id ? load(id) : NULL;
	g_free(ed.id);
	ed.id = t ? g_strdup(id) : NULL;
	Dialog d = dialog_new(t ? t->name : "Terminal app or script", NULL);
	ed.window = d.window;
	ed.name = gtk_entry_new();
	dialog_field(&d, "Name", ed.name);
	ed.command = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(ed.command), "hx, or ~/bin/view.sh %F");
	dialog_field(&d, "Command", ed.command);

	GtkStringList *kinds = gtk_string_list_new(NULL);
	for (guint i = 0; i < N_APP_KINDS; i++)
		gtk_string_list_append(kinds, APP_KINDS[i].title);
	gtk_string_list_append(kinds, "Other…");
	ed.kind = gtk_drop_down_new(G_LIST_MODEL(kinds), NULL);
	dialog_field(&d, "It opens", ed.kind);
	ed.types = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(ed.types), "image/png audio/*");
	ed.types_line = dialog_field(&d, "MIME types", ed.types);
	ed.where = gtk_drop_down_new_from_strings((const char *[]){"A tab", "A window of its own", "The background", NULL});
	dialog_field(&d, "Runs in", ed.where);
	ed.hold = gtk_switch_new();
	gtk_widget_set_halign(ed.hold, GTK_ALIGN_START);
	dialog_field(&d, "Stays when done", ed.hold);
	ed.use = gtk_switch_new();
	gtk_widget_set_halign(ed.use, GTK_ALIGN_START);
	gtk_switch_set_active(GTK_SWITCH(ed.use), !t);
	dialog_field(&d, "Make default", ed.use);
	ed.note = add_note(d.column, "");
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	ed.ok = dialog_button(&d, t ? "Save" : "Add", "suggested-action", G_CALLBACK(on_edit_save), NULL);
	gtk_window_set_default_widget(GTK_WINDOW(d.window), ed.ok);

	guint kind = APP_KIND_TEXT;
	if (t) {
		gtk_editable_set_text(GTK_EDITABLE(ed.name), t->name);
		gtk_editable_set_text(GTK_EDITABLE(ed.command), t->command);
		gtk_editable_set_text(GTK_EDITABLE(ed.types), t->types);
		for (kind = 0; kind < N_APP_KINDS; kind++) {
			g_autofree char *types = kind_types(kind);
			if (!strcmp(types, t->types))
				break;
		}
		gtk_drop_down_set_selected(GTK_DROP_DOWN(ed.where), !strcmp(t->where, "window") ? 1 : !strcmp(t->where, "background") ? 2 : 0);
		gtk_switch_set_active(GTK_SWITCH(ed.hold), t->hold);
		term_app_free(t);
	}
	gtk_drop_down_set_selected(GTK_DROP_DOWN(ed.kind), kind);
	GtkWidget *entries[] = {ed.name, ed.command, ed.types}, *choices[] = {ed.kind, ed.where};
	for (guint i = 0; i < G_N_ELEMENTS(entries); i++) {
		g_signal_connect(entries[i], "changed", G_CALLBACK(on_edit_changed), NULL);
		gtk_entry_set_activates_default(GTK_ENTRY(entries[i]), TRUE);
	}
	for (guint i = 0; i < G_N_ELEMENTS(choices); i++)
		g_signal_connect(choices[i], "notify::selected", G_CALLBACK(on_edit_check), NULL);
	on_edit_check(NULL, NULL, NULL);
	gtk_window_present(GTK_WINDOW(d.window));
}

static void on_add(GtkButton *b, gpointer _) {
	edit(NULL);
}

static void on_edit(GtkButton *b, gpointer id) {
	edit(id);
}

static void on_remove(GtkButton *b, gpointer data) {
	g_autofree char *id = g_strdup(data); // the row goes
	g_autofree char *own = own_path(id), *desktop = desktop_path(id), *file = term_app_desktop_id(id);
	g_autofree char *ini = g_strconcat(id, ".ini", NULL);
	g_unlink(own);
	if (!taken(id)) { // else FHI's own is back
		default_forget(file);
		// Made the default with FHI's command: FHI puts back what was there before.
		g_autofree char *before = g_build_filename(g_get_user_data_dir(), "fhi", "before", ini, NULL);
		if (g_file_test(before, G_FILE_TEST_EXISTS)) {
			const char *argv[] = {"FHI", "--app-reset", id, NULL};
			g_autofree char *out = command_output(argv);
		}
		g_unlink(desktop);
		update_database();
	} else if (g_file_test(desktop, G_FILE_TEST_EXISTS)) {
		g_autoptr(GAppInfo) again = term_app_desktop(id);
	}
	default_refresh();
}

// ---- the section on Default Apps -------------------------------------------------------------

void term_apps_fill(void) {
	if (!ta.box)
		return;
	gtk_widget_set_visible(ta.box, term_apps_there());
	clear_list(ta.list);
	g_autoptr(GPtrArray) all = term_apps();
	for (guint i = 0; i < all->len; i++) {
		TermApp *t = all->pdata[i];
		char *id = g_strdup(t->id);
		LiveRow r = live_row("utilities-terminal-symbolic");
		g_autofree char *missing = term_app_installed(t) ? NULL : g_strdup_printf("%s (not installed)", t->command);
		live_row_text(&r, t->name, missing ? missing : t->command);
		g_object_set_data_full(G_OBJECT(r.row), "id", id, g_free);
		GtkWidget *change = live_row_add(&r, gtk_button_new_from_icon_name("document-edit-symbolic"));
		gtk_widget_add_css_class(change, "flat");
		gtk_widget_set_tooltip_text(change, "Change");
		g_signal_connect(change, "clicked", G_CALLBACK(on_edit), id);
		if (t->own) {
			GtkWidget *del = live_row_add(&r, gtk_button_new_from_icon_name(t->shipped ? "edit-undo-symbolic" : "user-trash-symbolic"));
			gtk_widget_add_css_class(del, "flat");
			gtk_widget_set_tooltip_text(del, t->shipped ? "As it was" : "Remove");
			g_signal_connect(del, "clicked", G_CALLBACK(on_remove), id);
		}
		gtk_list_box_append(GTK_LIST_BOX(ta.list), r.row);
	}
	gtk_widget_set_visible(ta.list, all->len > 0);
}

void term_apps_section(GtkWidget *column) {
	ta.box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(column), ta.box);
	add_heading(ta.box, "Terminal apps and scripts");
	ta.list = new_list();
	gtk_box_append(GTK_BOX(ta.box), ta.list);
	GtkWidget *add = gtk_button_new_with_label("Add a Terminal App or Script…");
	gtk_widget_set_halign(add, GTK_ALIGN_START);
	gtk_widget_set_margin_top(add, 8);
	g_signal_connect(add, "clicked", G_CALLBACK(on_add), NULL);
	gtk_box_append(GTK_BOX(ta.box), add);
	add_note(ta.box, "They open in FHI, and can be picked above.");
}
