// lnome-files: FHI as lnome's file manager. FHI has no way yet to be told which folder to show, so
// this starts it there (how: open_folder) and answers everything that wants a file manager:
//   lnome-files [FOLDER|FILE|URI]...   a folder: FHI in it; a file: FHI in the folder holding it
//                                      (lnome-files.desktop makes this the default for folders)
//   lnome-files --service              org.freedesktop.FileManager1, which browsers call for "Show
//                                      in folder", as does the OpenURI portal. Started at login.
// Places that aren't in the file system (a phone's MTP, a network share without a mount) go to GNOME
// Files if there is one.
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>

#define MAX_WINDOWS 5

// ---- opening ------------------------------------------------------------------------------------

// FHI always starts its shell at home, with its own zsh startup files, which then run the user's
// from $ZDOTDIR. So we give it a $ZDOTDIR with a .zshenv (resources/fhi-zsh) that goes to the folder
// and hands over to the user's real files. The folder is in a file that the first shell takes away:
// FHI's later tabs are left alone.
static gboolean open_folder(const char *dir) {
	g_autofree char *run = g_build_filename(g_get_user_runtime_dir(), "lnome", NULL);
	g_mkdir_with_parents(run, 0700);
	g_autofree char *note = g_build_filename(run, "fhi-XXXXXX", NULL);
	int fd = g_mkstemp(note);
	if (fd < 0 || !g_close(fd, NULL) || !g_file_set_contents(note, dir, -1, NULL))
		return FALSE;

	g_auto(GStrv) env = g_get_environ();
	const char *user = g_environ_getenv(env, "FHI_USER_ZDOTDIR"); // when run from inside FHI
	if (!user)
		user = g_environ_getenv(env, "ZDOTDIR");
	g_autofree char *zdot = g_strdup(user ? user : g_get_home_dir());
	g_autofree char *ours = g_build_filename(g_get_home_dir(), ".local", "lnome", "share", "fhi-zsh", NULL);
	env = g_environ_unsetenv(env, "FHI_USER_ZDOTDIR");
	env = g_environ_unsetenv(env, "FHI_ZDOTDIR");
	env = g_environ_setenv(env, "ZDOTDIR", ours, TRUE);
	env = g_environ_setenv(env, "LNOME_USER_ZDOTDIR", zdot, TRUE);
	env = g_environ_setenv(env, "LNOME_FHI_DIR", note, TRUE);
	g_autoptr(GError) err = NULL;
	if (!g_spawn_async(dir, (char *[]){"FHI", NULL}, env, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &err)) {
		g_warning("%s", err->message);
		g_unlink(note);
		return FALSE;
	}
	return TRUE;
}

static void open_elsewhere(GFile *f) {
	g_autofree char *uri = g_file_get_uri(f);
	g_autoptr(GError) err = NULL;
	if (!g_spawn_async(NULL, (char *[]){"nautilus", uri, NULL}, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &err))
		g_warning("%s: not in the file system, and no GNOME Files: %s", uri, err->message);
}

static void clear(gpointer file) {
	if (file) // the arrays end with NULL
		g_object_unref(file);
}

// The folder to show for `f`: itself if `folder` and it is one, else the one it's in. NULL: no path.
static char *folder_for(GFile *f, gboolean folder) {
	if (g_file_has_uri_scheme(f, "trash"))
		return g_build_filename(g_get_user_data_dir(), "Trash", "files", NULL);
	g_autofree char *path = g_file_get_path(f); // also gvfs mounts, through its FUSE folder
	if (!path)
		return NULL;
	if (folder && g_file_test(path, G_FILE_TEST_IS_DIR))
		return g_steal_pointer(&path);
	char *dir = g_path_get_dirname(path);
	// Gone since (a download moved away): the closest folder that's still there.
	while (!g_file_test(dir, G_FILE_TEST_IS_DIR) && strcmp(dir, "/") && strcmp(dir, ".")) {
		char *up = g_path_get_dirname(dir);
		g_free(dir);
		dir = up;
	}
	return dir;
}

// One window per folder, however many of its files were asked for.
static gboolean open_all(GFile **files, gboolean folders) {
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	gboolean ok = TRUE;
	for (; *files && g_hash_table_size(seen) < MAX_WINDOWS; files++) {
		char *dir = folder_for(*files, folders);
		if (!dir)
			open_elsewhere(*files);
		else if (g_hash_table_add(seen, dir))
			ok = open_folder(dir) && ok;
	}
	return ok;
}

// ---- org.freedesktop.FileManager1 ---------------------------------------------------------------

static const char XML[] =
	"<node><interface name='org.freedesktop.FileManager1'>"
	"<method name='ShowFolders'><arg type='as' direction='in'/><arg type='s' direction='in'/></method>"
	"<method name='ShowItems'><arg type='as' direction='in'/><arg type='s' direction='in'/></method>"
	"<method name='ShowItemProperties'><arg type='as' direction='in'/><arg type='s' direction='in'/></method>"
	"</interface></node>";

static GMainLoop *loop;

static void on_method(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *method, GVariant *params, GDBusMethodInvocation *inv, gpointer _) {
	g_autofree const char **uris = NULL;
	g_variant_get(params, "(^a&s&s)", &uris, NULL);
	g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(clear);
	for (const char **u = uris; *u; u++)
		g_ptr_array_add(files, g_file_new_for_uri(*u));
	g_ptr_array_add(files, NULL);
	open_all((GFile **)files->pdata, !strcmp(method, "ShowFolders"));
	g_dbus_method_invocation_return_value(inv, NULL);
}

static void on_name_lost(GDBusConnection *c, const char *name, gpointer _) {
	g_warning("%s is taken", name);
	g_main_loop_quit(loop);
}

static int serve(void) {
	g_autoptr(GError) err = NULL;
	GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
	if (!bus) {
		g_printerr("lnome-files: %s\n", err->message);
		return 1;
	}
	loop = g_main_loop_new(NULL, FALSE);
	GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(XML, NULL);
	static const GDBusInterfaceVTable vtable = {on_method, NULL, NULL, {0}};
	g_dbus_connection_register_object(bus, "/org/freedesktop/FileManager1", node->interfaces[0], &vtable, NULL,
		NULL, NULL);
	// Held for the whole session, so the bus never starts GNOME Files for it.
	g_bus_own_name_on_connection(bus, "org.freedesktop.FileManager1", G_BUS_NAME_OWNER_FLAGS_REPLACE, NULL,
		on_name_lost, NULL, NULL);
	g_main_loop_run(loop);
	return 0;
}

int main(int argc, char **argv) {
	if (argc == 2 && !strcmp(argv[1], "--service"))
		return serve();
	g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(clear);
	for (int i = 1; i < argc; i++)
		g_ptr_array_add(files, g_file_new_for_commandline_arg(argv[i]));
	if (!files->len)
		g_ptr_array_add(files, g_file_new_for_path(g_get_home_dir()));
	g_ptr_array_add(files, NULL);
	return open_all((GFile **)files->pdata, TRUE) ? 0 : 1;
}
