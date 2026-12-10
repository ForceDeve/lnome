// The FileChooser portal. Opening files: FHI (`FHI --pick`), lnome's file manager. Saving, picking
// folders, dialogs with extra options from the app, and anything without FHI: GTK's file chooser in
// lnome's theme. Opens where the app says, else in the folder last used from that app
// (~/.local/state/lnome/portal-folders.ini), else in Downloads or home.
#include "portal.h"

#include <signal.h>
#include <string.h>

typedef struct {
	char *app_id;
	char **names;     // SaveFiles: the files' names
	GVariant *choices; // a(ssa(ss)s)
	gboolean open;    // OpenFile
	gboolean save;    // SaveFile
	gboolean multiple;
	GVariant *params;   // the call, for another try with GTK's chooser
	GSubprocess *fhi;   // while FHI is asking
} Chooser;

static void gtk_chooser(Request *r);

static void chooser_free(gpointer p) {
	Chooser *c = p;
	g_free(c->app_id);
	g_strfreev(c->names);
	g_clear_pointer(&c->choices, g_variant_unref);
	g_clear_pointer(&c->params, g_variant_unref);
	g_clear_object(&c->fhi);
	g_free(c);
}

// ---- last folders -------------------------------------------------------------------------------

static char *folders_path(void) {
	return g_build_filename(g_get_user_state_dir(), "lnome", "portal-folders.ini", NULL);
}

static char *last_folder(const char *app_id) {
	g_autofree char *path = folders_path();
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_autofree char *dir = NULL;
	if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL))
		dir = g_key_file_get_string(kf, "folders", *app_id ? app_id : "unknown", NULL);
	return dir && g_file_test(dir, G_FILE_TEST_IS_DIR) ? g_steal_pointer(&dir) : NULL;
}

static void remember_folder(const char *app_id, const char *dir) {
	g_autofree char *path = folders_path();
	g_autofree char *parent = g_path_get_dirname(path);
	g_mkdir_with_parents(parent, 0700);
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	g_key_file_set_string(kf, "folders", *app_id ? app_id : "unknown", dir);
	g_key_file_save_to_file(kf, path, NULL);
}

// ---- the answer ---------------------------------------------------------------------------------

// `name` in `dir`, or "name (1).ext" and so on if it's taken (SaveFiles asks no questions).
static GFile *free_child(GFile *dir, const char *name) {
	g_autofree char *base = g_path_get_basename(name); // never out of the chosen folder
	GFile *f = g_file_get_child(dir, base);
	const char *dot = strrchr(base, '.');
	int stem = dot && dot != base ? (int)(dot - base) : (int)strlen(base);
	for (int i = 1; i < 1000 && g_file_query_exists(f, NULL); i++) {
		g_object_unref(f);
		g_autofree char *other = g_strdup_printf("%.*s (%d)%s", stem, base, i, base + stem);
		f = g_file_get_child(dir, other);
	}
	return f;
}

static GVariant *chooser_results(GtkFileChooser *fc, Chooser *c) {
	GVariantBuilder uris, choices, out;
	g_variant_builder_init(&uris, G_VARIANT_TYPE("as"));
	g_autoptr(GListModel) files = gtk_file_chooser_get_files(fc);
	for (guint i = 0; i < g_list_model_get_n_items(files); i++) {
		g_autoptr(GFile) f = g_list_model_get_item(files, i);
		if (!c->names) {
			g_autofree char *uri = g_file_get_uri(f);
			g_variant_builder_add(&uris, "s", uri);
		}
		for (char **n = c->names; n && *n; n++) {
			g_autoptr(GFile) child = free_child(f, *n);
			g_autofree char *uri = g_file_get_uri(child);
			g_variant_builder_add(&uris, "s", uri);
		}
	}

	g_variant_builder_init(&choices, G_VARIANT_TYPE("a(ss)"));
	for (gsize i = 0; c->choices && i < g_variant_n_children(c->choices); i++) {
		const char *id;
		g_variant_get_child(c->choices, i, "(&s&s@a(ss)&s)", &id, NULL, NULL, NULL);
		const char *value = gtk_file_chooser_get_choice(fc, id);
		g_variant_builder_add(&choices, "(ss)", id, value ? value : "");
	}

	g_variant_builder_init(&out, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&out, "{sv}", "uris", g_variant_builder_end(&uris));
	g_variant_builder_add(&out, "{sv}", "choices", g_variant_builder_end(&choices));
	GtkFileFilter *filter = gtk_file_chooser_get_filter(fc);
	GVariant *fv = filter ? g_object_get_data(G_OBJECT(filter), "portal-filter") : NULL;
	if (fv)
		g_variant_builder_add(&out, "{sv}", "current_filter", fv);
	if (c->open)
		g_variant_builder_add(&out, "{sv}", "writable", g_variant_new_boolean(TRUE));
	return g_variant_builder_end(&out);
}

static void on_response(GtkDialog *d, int response, gpointer data) {
	Request *r = data;
	Chooser *c = r->data;
	if (response != GTK_RESPONSE_ACCEPT) {
		request_finish(r, RESPONSE_CANCELLED, NULL);
		return;
	}
	g_autoptr(GFile) dir = gtk_file_chooser_get_current_folder(GTK_FILE_CHOOSER(d));
	if (dir && g_file_peek_path(dir))
		remember_folder(c->app_id, g_file_peek_path(dir));
	request_finish(r, RESPONSE_OK, chooser_results(GTK_FILE_CHOOSER(d), c));
}

// ---- the window ---------------------------------------------------------------------------------

static void add_filter(GtkFileChooser *fc, GVariant *v, GVariant *current) {
	g_autoptr(GtkFileFilter) f = g_object_ref_sink(gtk_file_filter_new_from_gvariant(v));
	g_object_set_data_full(G_OBJECT(f), "portal-filter", g_variant_ref(v), (GDestroyNotify)g_variant_unref);
	gtk_file_chooser_add_filter(fc, f);
	if (current && g_variant_equal(v, current))
		gtk_file_chooser_set_filter(fc, f);
}

static void add_choice(GtkFileChooser *fc, GVariant *choice) {
	const char *id, *label, *initial;
	g_autoptr(GVariant) options = NULL;
	g_variant_get(choice, "(&s&s@a(ss)&s)", &id, &label, &options, &initial);
	gsize n = g_variant_n_children(options);
	g_autofree const char **ids = g_new0(const char *, n + 1), **names = g_new0(const char *, n + 1);
	gsize sel = 0;
	for (gsize i = 0; i < n; i++) {
		g_variant_get_child(options, i, "(&s&s)", &ids[i], &names[i]);
		if (!strcmp(ids[i], initial))
			sel = i;
	}
	// GTK 4.8 doesn't preselect an option (gtk_file_chooser_set_choice does nothing for drop-downs):
	// the one the app wants selected goes first.
	for (; sel > 0; sel--) {
		const char *id0 = ids[sel], *name0 = names[sel];
		ids[sel] = ids[sel - 1], names[sel] = names[sel - 1];
		ids[sel - 1] = id0, names[sel - 1] = name0;
	}
	gtk_file_chooser_add_choice(fc, id, label, n ? ids : NULL, n ? names : NULL);
	gtk_file_chooser_set_choice(fc, id, n ? ids[0] : *initial ? initial : "false");
}

static char *start_folder(GVariant *opts, const char *app_id, gboolean save) {
	const char *asked = NULL;
	g_autofree char *dir = NULL;
	if (g_variant_lookup(opts, "current_folder", "^&ay", &asked) && g_file_test(asked, G_FILE_TEST_IS_DIR))
		dir = g_strdup(asked);
	if (!dir)
		dir = last_folder(app_id);
	if (!dir && save)
		dir = g_strdup(g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD));
	if (!dir || !g_file_test(dir, G_FILE_TEST_IS_DIR)) {
		g_free(dir);
		dir = g_strdup(g_get_home_dir());
	}
	return g_steal_pointer(&dir);
}

// ---- FHI ----------------------------------------------------------------------------------------

static void on_fhi_exit(GObject *p, GAsyncResult *res, gpointer data) {
	Request *r = data;
	g_subprocess_wait_finish(G_SUBPROCESS(p), res, NULL);
	if (!r->done) {
		// 1: closed without a file. Anything else (a crash, an FHI from before --pick): ask again.
		if (g_subprocess_get_if_exited(G_SUBPROCESS(p)) && g_subprocess_get_exit_status(G_SUBPROCESS(p)) <= 1) {
			request_finish(r, RESPONSE_CANCELLED, NULL);
		} else {
			g_warning("FHI couldn't ask for a file: using GTK's file chooser");
			gtk_chooser(r);
		}
	}
	request_unref(r);
}

// All it said: the files' paths, one per line. (It may stay around a little, finishing a copy.)
static void on_fhi_said(GObject *out, GAsyncResult *res, gpointer data) {
	Request *r = data;
	Chooser *c = r->data;
	g_output_stream_splice_finish(G_OUTPUT_STREAM(out), res, NULL);
	if (r->done) { // the app has given up
		request_unref(r);
		return;
	}
	g_autoptr(GBytes) bytes = g_memory_output_stream_steal_as_bytes(G_MEMORY_OUTPUT_STREAM(out));
	gsize size = 0;
	const char *text = g_bytes_get_data(bytes, &size);
	g_autofree char *copy = g_strndup(text ? text : "", size);
	g_auto(GStrv) lines = g_strsplit(copy, "\n", -1);

	GVariantBuilder uris;
	g_variant_builder_init(&uris, G_VARIANT_TYPE("as"));
	guint n = 0;
	for (char **l = lines; *l && (n == 0 || c->multiple); l++) {
		if (**l != '/' || !g_file_test(*l, G_FILE_TEST_EXISTS))
			continue;
		if (n++ == 0) {
			g_autofree char *dir = g_path_get_dirname(*l);
			remember_folder(c->app_id, dir);
		}
		g_autofree char *uri = g_filename_to_uri(*l, NULL, NULL);
		g_variant_builder_add(&uris, "s", uri);
	}
	if (n == 0) {
		g_variant_builder_clear(&uris);
		g_subprocess_wait_async(c->fhi, NULL, on_fhi_exit, r);
		return;
	}
	GVariantBuilder results;
	g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&results, "{sv}", "uris", g_variant_builder_end(&uris));
	g_variant_builder_add(&results, "{sv}", "writable", g_variant_new_boolean(TRUE));
	request_finish(r, RESPONSE_OK, g_variant_builder_end(&results));
	request_unref(r);
}

// The request ended; if that's because the app gave up, FHI needn't go on asking.
static void stop_fhi(Request *r) {
	Chooser *c = r->data;
	if (c->fhi)
		g_subprocess_send_signal(c->fhi, SIGTERM);
}

static gboolean fhi_chooser(Request *r, GVariant *opts) {
	Chooser *c = r->data;
	g_autofree char *fhi = g_find_program_in_path("FHI");
	if (!fhi)
		return FALSE;
	g_autofree char *dir = start_folder(opts, c->app_id, FALSE);
	const char *argv[6] = {fhi, "--pick"};
	int n = 2;
	if (c->multiple)
		argv[n++] = "--multiple";
	argv[n++] = "--";
	argv[n++] = dir;
	g_autoptr(GError) err = NULL;
	g_autoptr(GSubprocessLauncher) l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE);
	g_subprocess_launcher_unsetenv(l, "GSK_RENDERER"); // main() sets these for our own windows
	g_subprocess_launcher_unsetenv(l, "GTK_USE_PORTAL");
	c->fhi = g_subprocess_launcher_spawnv(l, argv, &err);
	if (!c->fhi) {
		g_warning("%s", err->message);
		return FALSE;
	}
	r->cancel = stop_fhi;
	g_autoptr(GOutputStream) out = g_memory_output_stream_new_resizable();
	g_output_stream_splice_async(out, g_subprocess_get_stdout_pipe(c->fhi),
		G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE | G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET, G_PRIORITY_DEFAULT, NULL, on_fhi_said,
		request_ref(r));
	return TRUE;
}

// ---- starting -----------------------------------------------------------------------------------

void chooser_call(const char *method, GVariant *params, GDBusMethodInvocation *inv) {
	const char *handle, *app_id;
	g_autoptr(GVariant) opts = NULL;
	g_variant_get(params, "(&o&s&s&s@a{sv})", &handle, &app_id, NULL, NULL, &opts);
	Request *r = request_new(inv, handle);
	Chooser *c = g_new0(Chooser, 1);
	c->app_id = g_strdup(app_id);
	c->params = g_variant_ref(params);
	c->open = !strcmp(method, "OpenFile");
	c->save = !strcmp(method, "SaveFile");
	g_variant_lookup(opts, "multiple", "b", &c->multiple);
	r->data = c;
	r->free_data = chooser_free;

	gboolean directory = FALSE;
	g_variant_lookup(opts, "directory", "b", &directory);
	g_autoptr(GVariant) choices = g_variant_lookup_value(opts, "choices", G_VARIANT_TYPE("a(ssa(ss)s)"));
	gboolean plain = c->open && !directory && !(choices && g_variant_n_children(choices));
	if (!plain || !fhi_chooser(r, opts))
		gtk_chooser(r);
}

static void gtk_chooser(Request *r) {
	Chooser *c = r->data;
	const char *app_id, *parent, *title;
	g_autoptr(GVariant) opts = NULL;
	g_variant_get(c->params, "(&o&s&s&s@a{sv})", NULL, &app_id, &parent, &title, &opts);
	if (!ui_ready()) {
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}

	gboolean multiple = c->multiple, directory = FALSE, modal = TRUE;
	g_variant_lookup(opts, "directory", "b", &directory);
	g_variant_lookup(opts, "modal", "b", &modal);

	gboolean save_one = c->save, folder = directory || (!c->open && !save_one);

	GtkFileChooserAction action = save_one ? GTK_FILE_CHOOSER_ACTION_SAVE
		: folder ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN;
	if (!*title)
		title = save_one ? "Save File" : folder ? "Select Folder" : multiple ? "Open Files" : "Open File";
	const char *accept = NULL;
	if (!g_variant_lookup(opts, "accept_label", "&s", &accept) || !*accept)
		accept = save_one ? "_Save" : folder ? "_Select" : "_Open";

	GtkWidget *d = g_object_new(GTK_TYPE_FILE_CHOOSER_DIALOG, "title", title, "action", action,
		"use-header-bar", 1, "modal", modal, NULL);
	GtkFileChooser *fc = GTK_FILE_CHOOSER(d);
	gtk_dialog_add_button(GTK_DIALOG(d), "_Cancel", GTK_RESPONSE_CANCEL);
	GtkWidget *ok = gtk_dialog_add_button(GTK_DIALOG(d), accept, GTK_RESPONSE_ACCEPT);
	gtk_widget_add_css_class(ok, "suggested-action");
	gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_ACCEPT);
	gtk_file_chooser_set_select_multiple(fc, multiple && c->open);
	gtk_file_chooser_set_create_folders(fc, TRUE);

	g_autoptr(GVariant) filters = g_variant_lookup_value(opts, "filters", G_VARIANT_TYPE("a(sa(us))"));
	g_autoptr(GVariant) current = g_variant_lookup_value(opts, "current_filter", G_VARIANT_TYPE("(sa(us))"));
	if (filters && g_variant_n_children(filters)) {
		for (gsize i = 0; i < g_variant_n_children(filters); i++) {
			g_autoptr(GVariant) v = g_variant_get_child_value(filters, i);
			add_filter(fc, v, current);
		}
	} else if (current) {
		add_filter(fc, current, current);
	}
	c->choices = g_variant_lookup_value(opts, "choices", G_VARIANT_TYPE("a(ssa(ss)s)"));
	for (gsize i = 0; c->choices && i < g_variant_n_children(c->choices); i++) {
		g_autoptr(GVariant) v = g_variant_get_child_value(c->choices, i);
		add_choice(fc, v);
	}

	g_autofree char *dir = start_folder(opts, app_id, save_one);
	g_autoptr(GFile) start = g_file_new_for_path(dir);
	gtk_file_chooser_set_current_folder(fc, start, NULL);
	const char *file = NULL, *name = NULL;
	if (save_one) {
		if (g_variant_lookup(opts, "current_file", "^&ay", &file) && *file) {
			g_autoptr(GFile) f = g_file_new_for_path(file);
			gtk_file_chooser_set_file(fc, f, NULL);
		}
		if (g_variant_lookup(opts, "current_name", "&s", &name) && *name)
			gtk_file_chooser_set_current_name(fc, name);
	} else if (!c->open) {
		g_autoptr(GVariant) files = g_variant_lookup_value(opts, "files", G_VARIANT_TYPE("aay"));
		c->names = files ? g_variant_dup_bytestring_array(files, NULL) : NULL;
		if (!c->names)
			c->names = g_new0(char *, 1);
	}

	g_signal_connect(d, "response", G_CALLBACK(on_response), r);
	// GTK's dialog remembers the size it last had; the first time it would be tiny.
	gtk_widget_realize(d);
	int w, h;
	gtk_window_get_default_size(GTK_WINDOW(d), &w, &h);
	if (w < 600 || h < 400)
		gtk_window_set_default_size(GTK_WINDOW(d), 940, 600);
	ui_present(r, d, parent, "dev.lnome.FileChooser");
}
