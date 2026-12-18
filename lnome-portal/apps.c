// Questions about apps and you: "Open with" (AppChooser), putting a web page or program in the menu
// (DynamicLauncher), your name and picture (Account), and a new wallpaper (Wallpaper).
#include "portal.h"

#include <string.h>

static GVariant *one(const char *key, GVariant *value) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", key, value);
	return g_variant_builder_end(&b);
}

// ---- Open with ----------------------------------------------------------------------------------

typedef struct {
	char *handle;
	GtkWidget *list, *search, *ok;
} Choose;

static GHashTable *choosers; // handle -> Request, the open ones

static void choose_free(gpointer p) {
	Choose *c = p;
	g_hash_table_remove(choosers, c->handle);
	g_free(c->handle);
	g_free(c);
}

static void on_app_picked(Request *r, gboolean ok) {
	Choose *c = r->data;
	GtkListBoxRow *row = gtk_list_box_get_selected_row(GTK_LIST_BOX(c->list));
	const char *id = row ? g_object_get_data(G_OBJECT(row), "id") : NULL;
	if (id)
		request_finish(r, RESPONSE_OK, one("choice", g_variant_new_string(id)));
}

static void on_app_row(GtkListBox *list, GtkListBoxRow *row, gpointer r) {
	on_app_picked(r, TRUE);
}

static void on_app_selected(GtkListBox *list, GtkListBoxRow *row, gpointer ok) {
	gtk_widget_set_sensitive(ok, row != NULL);
}

static gboolean app_matches(GtkListBoxRow *row, gpointer search) {
	g_autofree char *want = g_utf8_casefold(gtk_editable_get_text(GTK_EDITABLE(search)), -1);
	return strstr(g_object_get_data(G_OBJECT(row), "name"), want) != NULL;
}

static void on_app_search(GtkSearchEntry *e, gpointer list) {
	gtk_list_box_invalidate_filter(list);
	for (GtkWidget *w = gtk_widget_get_first_child(list); w; w = gtk_widget_get_next_sibling(w))
		if (gtk_widget_get_child_visible(w)) {
			gtk_list_box_select_row(list, GTK_LIST_BOX_ROW(w));
			break;
		}
}

static gboolean has_app(GtkWidget *list, const char *id) {
	for (GtkWidget *w = gtk_widget_get_first_child(list); w; w = gtk_widget_get_next_sibling(w))
		if (!g_strcmp0(g_object_get_data(G_OBJECT(w), "id"), id))
			return TRUE;
	return FALSE;
}

static void add_app(GtkWidget *list, GAppInfo *info, const char *detail) {
	// As the portal writes them: without ".desktop".
	g_autofree char *id = g_strdup(g_app_info_get_id(info));
	if (!id)
		return;
	if (g_str_has_suffix(id, ".desktop"))
		id[strlen(id) - 8] = 0;
	if (has_app(list, id))
		return;
	const char *name = g_app_info_get_display_name(info);
	GtkWidget *row = ui_list_row(list, g_app_info_get_icon(info), "application-x-executable", name, detail);
	g_object_set_data_full(G_OBJECT(row), "name", g_utf8_casefold(name, -1), g_free);
	g_object_set_data_full(G_OBJECT(row), "id", g_steal_pointer(&id), g_free);
}

static void add_choices(GtkWidget *list, char **choices) {
	for (char **c = choices; *c; c++) {
		g_autoptr(GDesktopAppInfo) info = ui_app_info(*c);
		if (info)
			add_app(list, G_APP_INFO(info), "Made for this");
	}
}

static int by_name(gconstpointer a, gconstpointer b) {
	return g_utf8_collate(g_app_info_get_display_name((GAppInfo *)a), g_app_info_get_display_name((GAppInfo *)b));
}

void appchooser_call(const char *method, GVariant *params, GDBusMethodInvocation *inv) {
	if (!choosers)
		choosers = g_hash_table_new(g_str_hash, g_str_equal);
	const char *handle, *app_id, *parent, *what = NULL, *last = NULL;
	g_auto(GStrv) choices = NULL;
	if (!strcmp(method, "UpdateChoices")) {
		g_variant_get(params, "(&o^as)", &handle, &choices);
		Request *r = g_hash_table_lookup(choosers, handle);
		if (r)
			add_choices(((Choose *)r->data)->list, choices);
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}
	g_autoptr(GVariant) opts = NULL;
	g_variant_get(params, "(&o&s&s^as@a{sv})", &handle, &app_id, &parent, &choices, &opts);
	Request *r = request_new(inv, handle);
	if (!ui_ready()) {
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	Choose *c = g_new0(Choose, 1);
	c->handle = g_strdup(handle);
	r->data = c;
	r->free_data = choose_free;
	g_hash_table_insert(choosers, c->handle, r);

	g_autofree char *body = NULL;
	if (g_variant_lookup(opts, "filename", "&s", &what))
		body = g_strdup_printf("“%s”", what);
	else if (g_variant_lookup(opts, "uri", "&s", &what))
		body = g_strdup(what);
	else if (g_variant_lookup(opts, "content_type", "&s", &what))
		body = g_content_type_get_description(what);
	GtkWidget *box = ui_dialog(r, NULL, "Open with", body, "_Open", on_app_picked, &c->ok);
	c->search = gtk_search_entry_new();
	gtk_box_append(GTK_BOX(box), c->search);
	c->list = ui_list(box, 340);
	add_choices(c->list, choices);
	GList *all = g_list_sort(g_app_info_get_all(), by_name);
	for (GList *l = all; l; l = l->next)
		if (g_app_info_should_show(l->data))
			add_app(c->list, l->data, NULL);
	g_list_free_full(all, g_object_unref);
	gtk_list_box_set_filter_func(GTK_LIST_BOX(c->list), app_matches, c->search, NULL);
	g_signal_connect(c->search, "search-changed", G_CALLBACK(on_app_search), c->list);
	g_signal_connect_swapped(c->search, "activate", G_CALLBACK(gtk_widget_activate), c->ok);
	g_signal_connect(c->list, "row-activated", G_CALLBACK(on_app_row), r);
	g_signal_connect(c->list, "row-selected", G_CALLBACK(on_app_selected), c->ok);

	g_variant_lookup(opts, "last_choice", "&s", &last);
	GtkListBoxRow *pick = NULL;
	for (GtkWidget *w = gtk_widget_get_first_child(c->list); w; w = gtk_widget_get_next_sibling(w))
		if (!pick || !g_strcmp0(g_object_get_data(G_OBJECT(w), "id"), last))
			pick = GTK_LIST_BOX_ROW(w);
	gtk_list_box_select_row(GTK_LIST_BOX(c->list), pick);
	gtk_widget_set_sensitive(c->ok, pick != NULL);
	gtk_window_set_focus(r->window, c->search);
	ui_dialog_show(r, parent);
}

// ---- into the menu ------------------------------------------------------------------------------

typedef struct {
	GtkWidget *entry; // NULL: the name can't be changed
	char *name;
	GVariant *icon;
} Launcher;

static void launcher_free(gpointer p) {
	Launcher *l = p;
	g_free(l->name);
	g_variant_unref(l->icon);
	g_free(l);
}

static void on_launcher(Request *r, gboolean ok) {
	Launcher *l = r->data;
	g_autofree char *name = g_strstrip(g_strdup(l->entry ? gtk_editable_get_text(GTK_EDITABLE(l->entry)) : l->name));
	if (!*name)
		return;
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", "name", g_variant_new_string(name));
	g_variant_builder_add(&b, "{sv}", "icon", l->icon);
	request_finish(r, RESPONSE_OK, g_variant_builder_end(&b));
}

void launcher_call(const char *method, GVariant *params, GDBusMethodInvocation *inv) {
	if (!strcmp(method, "RequestInstallToken")) {
		// Nobody may do it without asking you.
		g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", RESPONSE_FAILED));
		return;
	}
	const char *handle, *app_id, *parent, *name, *target = NULL;
	g_autoptr(GVariant) icon = NULL, opts = NULL;
	g_variant_get(params, "(&o&s&s&sv@a{sv})", &handle, &app_id, &parent, &name, &icon, &opts);
	Request *r = request_new(inv, handle);
	if (!ui_ready()) {
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	guint type = 1;
	gboolean editable = TRUE;
	g_variant_lookup(opts, "launcher_type", "u", &type);
	g_variant_lookup(opts, "target", "&s", &target);
	g_variant_lookup(opts, "editable_name", "b", &editable);
	Launcher *l = g_new0(Launcher, 1);
	l->name = g_strdup(name);
	l->icon = g_variant_ref(icon);
	r->data = l;
	r->free_data = launcher_free;

	g_autofree char *app = ui_app_name(app_id);
	g_autofree char *body = type == 2 && target ? g_strdup_printf("%s wants to add the web page %s.", app, target)
	                                            : g_strdup_printf("%s wants to add this to your apps.", app);
	GtkWidget *box = ui_dialog(r, NULL, type == 2 ? "Add a web app?" : "Add an app?", body, "_Add", on_launcher, NULL);
	g_autoptr(GIcon) gicon = g_icon_deserialize(icon);
	GtkWidget *image = gicon ? gtk_image_new_from_gicon(gicon) : gtk_image_new_from_icon_name("application-x-executable");
	gtk_image_set_pixel_size(GTK_IMAGE(image), 64);
	gtk_box_append(GTK_BOX(box), image);
	if (editable) {
		l->entry = gtk_entry_new();
		gtk_editable_set_text(GTK_EDITABLE(l->entry), name);
		gtk_box_append(GTK_BOX(box), l->entry);
	} else {
		ui_add_text(box, name, "name");
	}
	ui_dialog_show(r, parent);
}

// ---- you ----------------------------------------------------------------------------------------

static char *my_picture(void) {
	g_autofree char *accounts = g_build_filename("/var/lib/AccountsService/icons", g_get_user_name(), NULL);
	g_autofree char *face = g_build_filename(g_get_home_dir(), ".face", NULL);
	const char *files[] = {accounts, face};
	for (int i = 0; i < 2; i++)
		if (g_file_test(files[i], G_FILE_TEST_IS_REGULAR))
			return g_strdup(files[i]);
	return NULL;
}

static char *my_name(void) {
	const char *name = g_get_real_name();
	return g_strdup(name && *name && strcmp(name, "Unknown") ? name : g_get_user_name());
}

static void on_account(Request *r, gboolean ok) {
	g_autofree char *picture = my_picture(), *name = my_name();
	g_autofree char *uri = picture ? g_filename_to_uri(picture, NULL, NULL) : NULL;
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", "id", g_variant_new_string(g_get_user_name()));
	g_variant_builder_add(&b, "{sv}", "name", g_variant_new_string(name));
	g_variant_builder_add(&b, "{sv}", "image", g_variant_new_string(uri ? uri : ""));
	request_finish(r, RESPONSE_OK, g_variant_builder_end(&b));
}

void account_call(GVariant *params, GDBusMethodInvocation *inv) {
	const char *handle, *app_id, *parent, *reason = NULL;
	g_autoptr(GVariant) opts = NULL;
	g_variant_get(params, "(&o&s&s@a{sv})", &handle, &app_id, &parent, &opts);
	Request *r = request_new(inv, handle);
	if (!ui_ready()) {
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	g_variant_lookup(opts, "reason", "&s", &reason);
	g_autofree char *app = ui_app_name(app_id), *picture = my_picture(), *name = my_name();
	g_autofree char *body = g_strdup_printf("%s asks for your name and picture.", app);
	g_autofree char *who = g_strdup_printf("%s (%s)", name, g_get_user_name());
	GtkWidget *box = ui_dialog(r, NULL, "Share who you are?", body, "_Share", on_account, NULL);
	GtkWidget *image = picture ? gtk_image_new_from_file(picture) : gtk_image_new_from_icon_name("avatar-default-symbolic");
	gtk_image_set_pixel_size(GTK_IMAGE(image), 72);
	gtk_box_append(GTK_BOX(box), image);
	ui_add_text(box, who, "name");
	ui_add_text(box, reason, "info");
	ui_dialog_show(r, parent);
}

// ---- wallpaper ----------------------------------------------------------------------------------

static void on_wallpaper_set(GObject *src, GAsyncResult *res, gpointer data) {
	Request *r = data;
	gboolean ok = g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, NULL);
	request_finish(r, ok ? RESPONSE_OK : RESPONSE_FAILED, NULL);
	request_unref(r);
}

static void set_wallpaper(Request *r, gboolean ok) {
	// The app's copy may go away: keep one where lnome Settings lists them.
	GFile *from = r->data;
	g_autofree char *dir = g_build_filename(g_get_user_data_dir(), "backgrounds", NULL);
	g_autofree char *base = g_file_get_basename(from);
	g_autofree char *to = g_build_filename(dir, base, NULL);
	g_mkdir_with_parents(dir, 0755);
	for (int i = 2; g_file_test(to, G_FILE_TEST_EXISTS); i++) {
		g_free(to);
		g_autofree char *name = g_strdup_printf("%d-%s", i, base);
		to = g_build_filename(dir, name, NULL);
	}
	g_autoptr(GFile) dest = g_file_new_for_path(to);
	g_autoptr(GError) err = NULL;
	g_autoptr(GSubprocess) p = NULL;
	if (g_file_copy(from, dest, G_FILE_COPY_TARGET_DEFAULT_PERMS, NULL, NULL, NULL, &err))
		p = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, &err, "lnome-settings", "--wallpaper", to, NULL);
	if (!p) {
		g_warning("wallpaper: %s", err->message);
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	g_clear_pointer(&r->window, gtk_window_destroy);
	g_subprocess_wait_check_async(p, NULL, on_wallpaper_set, request_ref(r));
}

void wallpaper_call(GVariant *params, GDBusMethodInvocation *inv) {
	const char *handle, *app_id, *parent, *uri, *where = "both";
	g_autoptr(GVariant) opts = NULL;
	g_variant_get(params, "(&o&s&s&s@a{sv})", &handle, &app_id, &parent, &uri, &opts);
	Request *r = request_new(inv, handle);
	r->bare = TRUE;
	g_variant_lookup(opts, "set-on", "&s", &where);
	// The lock screen shows the desktop's picture; it has none of its own.
	g_autoptr(GFile) file = g_file_new_for_uri(uri);
	g_autofree char *path = g_file_get_path(file);
	g_autoptr(GdkPixbuf) picture = path ? gdk_pixbuf_new_from_file_at_size(path, 412, 260, NULL) : NULL;
	if (!picture || !strcmp(where, "lockscreen") || !ui_ready()) {
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	r->data = g_object_ref(file);
	r->free_data = g_object_unref;
	g_autofree char *app = ui_app_name(app_id);
	g_autofree char *body = g_strdup_printf("%s wants to change your wallpaper to this.", app);
	GtkWidget *box = ui_dialog(r, NULL, "New wallpaper?", body, "_Use it", set_wallpaper, NULL);
	g_autoptr(GdkTexture) texture = gdk_texture_new_for_pixbuf(picture);
	GtkWidget *image = gtk_picture_new_for_paintable(GDK_PAINTABLE(texture));
	gtk_widget_set_size_request(image, -1, gdk_pixbuf_get_height(picture));
	gtk_box_append(GTK_BOX(box), image);
	ui_dialog_show(r, parent);
}
