// lnome-settings: the Users page (AccountsService; changes ask for the password).
#define _GNU_SOURCE // explicit_bzero
#include "ui.h"

#include <crypt.h>
#include <string.h>
#include <unistd.h>

#define AS "org.freedesktop.Accounts"
#define AS_PATH "/org/freedesktop/Accounts"
#define USER_IFACE AS ".User"
#define MIN_PASSWORD 6

typedef struct {
	char *path, *login, *name, *icon;
	guint64 uid;
	gboolean admin;
} User;

static struct {
	GtkWidget *list, *add, *none;
	GPtrArray *users; // User*
	guint round, left;
	guint soon;
} u;

static void user_free(gpointer p) {
	User *x = p;
	g_free(x->path), g_free(x->login), g_free(x->name), g_free(x->icon);
	g_free(x);
}

static void refresh(void);

static gboolean on_soon(gpointer _) {
	u.soon = 0;
	refresh();
	return G_SOURCE_REMOVE;
}

static void on_done(GVariant *v, const char *error, gpointer _) {
	if (error && !strstr(error, "uthor"))
		tell("That didn't work", error);
	if (!u.soon)
		u.soon = g_timeout_add(300, on_soon, NULL);
}

static void user_call(const char *path, const char *method, GVariant *args) {
	bus_call(AS, path, USER_IFACE, method, args, on_done, NULL);
}

static int admins(void) {
	int count = 0;
	for (guint i = 0; i < u.users->len; i++)
		count += ((User *)u.users->pdata[i])->admin;
	return count;
}

// ---- passwords -------------------------------------------------------------------------------

typedef struct {
	GtkWidget *window, *first, *second, *note, *ok, *login, *name, *admin; // the last three: a new user
	GtkWidget *old; // one's own, when there are saved passwords
	char *path;
} Pass;

static const char *text(GtkWidget *e) {
	return gtk_editable_get_text(GTK_EDITABLE(e));
}

static gboolean login_ok(const char *s) {
	return g_regex_match_simple("^[a-z_][a-z0-9_-]{0,30}$", s, 0, 0);
}

static void pass_check(GtkWidget *w, gpointer data) {
	Pass *p = data;
	const char *a = text(p->first), *b = text(p->second), *say = "";
	gboolean ok = strlen(a) >= MIN_PASSWORD && !strcmp(a, b);
	if (*a && strlen(a) < MIN_PASSWORD)
		say = "At least 6 characters, please.";
	else if (*b && strcmp(a, b))
		say = "The two aren't the same.";
	if (p->login && !login_ok(text(p->login))) {
		ok = FALSE;
		if (*text(p->login))
			say = "The login name: small letters and numbers, starting with a letter.";
	}
	gtk_label_set_text(GTK_LABEL(p->note), say);
	gtk_widget_set_sensitive(p->ok, ok);
}

static char *hashed(const char *password) {
	char *salt = crypt_gensalt("$y$", 0, NULL, 0); // yescrypt, Debian's
	char *h = salt ? crypt(password, salt) : NULL;
	return h && *h != '*' ? g_strdup(h) : NULL;
}

static void on_created(GVariant *v, const char *error, gpointer hash) {
	g_autofree char *h = hash;
	if (v) {
		const char *path;
		g_variant_get(v, "(&o)", &path);
		user_call(path, "SetPassword", g_variant_new("(ss)", h, ""));
	} else {
		on_done(NULL, error, NULL);
	}
	explicit_bzero(h, strlen(h));
}

// The saved passwords (the keyring) open with the login password, so they have to get the new one too.
static char *keyring_file(void) {
	return g_build_filename(g_get_user_data_dir(), "keyrings", "login.keyring", NULL);
}

static GVariant *secret(const char *session, const char *s) {
	return g_variant_new("(o@ay@ays)", session, g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, NULL, 0, 1),
		g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, s, strlen(s), 1), "text/plain");
}

static gboolean keyring_password(const char *old, const char *new) {
	static const char name[] = "org.freedesktop.secrets", path[] = "/org/freedesktop/secrets";
	g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	g_autoptr(GVariant) s = !bus ? NULL : g_dbus_connection_call_sync(bus, name, path, "org.freedesktop.Secret.Service", "OpenSession",
		g_variant_new("(sv)", "plain", g_variant_new_string("")), G_VARIANT_TYPE("(vo)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
	if (!s)
		return FALSE;
	const char *session;
	g_variant_get(s, "(v&o)", NULL, &session);
	g_autoptr(GVariant) done = g_dbus_connection_call_sync(bus, name, path, "org.gnome.keyring.InternalUnsupportedGuiltRiddenInterface",
		"ChangeWithMasterPassword", g_variant_new("(o@(oayays)@(oayays))", "/org/freedesktop/secrets/collection/login",
			secret(session, old), secret(session, new)), NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
	return done != NULL;
}

typedef struct {
	char *old, *new;
} Change;

static void on_own_changed(GVariant *v, const char *error, gpointer data) {
	Change *c = data;
	on_done(v, error, NULL);
	if (v && *c->old && !keyring_password(c->old, c->new))
		tell("Your password is changed, but not for saved passwords",
			"They still open with the one they had: the current password you typed isn't it. lnome asks for it when they're needed.");
	explicit_bzero(c->old, strlen(c->old));
	explicit_bzero(c->new, strlen(c->new));
	g_free(c->old), g_free(c->new);
	g_free(c);
}

static void on_pass_ok(GtkButton *b, gpointer data) {
	Pass *p = data;
	g_autofree char *hash = hashed(text(p->first));
	if (!hash) {
		tell("That didn't work", "The password couldn't be scrambled.");
		return;
	}
	if (p->login)
		bus_call(AS, AS_PATH, AS, "CreateUser", g_variant_new("(ssi)", text(p->login), *text(p->name) ? text(p->name) : text(p->login),
			(int)gtk_switch_get_active(GTK_SWITCH(p->admin))), on_created, g_steal_pointer(&hash));
	else if (p->old) {
		Change *c = g_new0(Change, 1);
		*c = (Change){g_strdup(text(p->old)), g_strdup(text(p->first))};
		bus_call(AS, p->path, USER_IFACE, "SetPassword", g_variant_new("(ss)", hash, ""), on_own_changed, c);
	} else
		user_call(p->path, "SetPassword", g_variant_new("(ss)", hash, ""));
	gtk_window_close(GTK_WINDOW(p->window));
}

static void pass_free(gpointer data) {
	Pass *p = data;
	g_free(p->path);
	g_free(p);
}

static void ask_password(const char *title, const char *note, const char *path, gboolean ask_old) {
	Dialog d = dialog_new(title, note);
	Pass *p = g_new0(Pass, 1);
	p->window = d.window;
	p->path = g_strdup(path);
	g_object_set_data_full(G_OBJECT(d.window), "pass", p, pass_free);
	if (!path) {
		dialog_field(&d, "Name", p->name = gtk_entry_new());
		dialog_field(&d, "Login name", p->login = gtk_entry_new());
		p->admin = gtk_switch_new();
		gtk_widget_set_halign(p->admin, GTK_ALIGN_START);
		dialog_field(&d, "Administrator", p->admin);
		g_signal_connect(p->login, "changed", G_CALLBACK(pass_check), p);
	}
	if (ask_old)
		dialog_field(&d, "Current password", p->old = gtk_password_entry_new());
	p->first = gtk_password_entry_new();
	gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(p->first), TRUE);
	dialog_field(&d, "New password", p->first);
	dialog_field(&d, "Once more", p->second = gtk_password_entry_new());
	p->note = gtk_label_new("");
	gtk_widget_add_css_class(p->note, "dim-label");
	gtk_box_append(GTK_BOX(d.column), p->note);
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	p->ok = dialog_button(&d, path ? "Change" : "Add", "suggested-action", G_CALLBACK(on_pass_ok), p);
	g_signal_connect(p->first, "changed", G_CALLBACK(pass_check), p);
	g_signal_connect(p->second, "changed", G_CALLBACK(pass_check), p);
	pass_check(NULL, p);
	gtk_window_present(GTK_WINDOW(d.window));
}

static void on_add(GtkButton *b, gpointer _) {
	ask_password("Add someone", NULL, NULL, FALSE);
}

// ---- one person ------------------------------------------------------------------------------

static const User *user_at(const char *path) {
	for (guint i = 0; i < u.users->len; i++)
		if (!strcmp(((User *)u.users->pdata[i])->path, path))
			return u.users->pdata[i];
	return NULL;
}

static void on_name(GtkButton *b, gpointer entry) {
	user_call(g_object_get_data(G_OBJECT(entry), "path"), "SetRealName", g_variant_new("(s)", text(entry)));
}

static void on_admin(GObject *sw, GParamSpec *ps, gpointer _) {
	user_call(g_object_get_data(sw, "path"), "SetAccountType", g_variant_new("(i)", (int)gtk_switch_get_active(GTK_SWITCH(sw))));
}

static void on_password(GtkButton *b, gpointer path) {
	const User *x = user_at(path);
	if (!x)
		return;
	g_autofree char *keyring = keyring_file();
	gboolean own = x->uid == getuid() && g_file_test(keyring, G_FILE_TEST_EXISTS);
	ask_password("New password", own ? "The current one is for your saved passwords, so they open with the new one too. "
		"Left empty, they keep the one they have." : NULL, path, own);
}

static void on_remove_yes(GtkButton *b, gpointer path) {
	const User *x = user_at(path);
	if (x)
		bus_call(AS, AS_PATH, AS, "DeleteUser", g_variant_new("(xb)", (gint64)x->uid, FALSE), on_done, NULL);
}

static void on_remove(GtkButton *b, gpointer path) {
	const User *x = user_at(path);
	if (!x)
		return;
	g_autofree char *title = g_strdup_printf("Remove %s?", x->name);
	confirm(title, "They can't log in any more. Their files stay in /home.", "Remove", G_CALLBACK(on_remove_yes), g_strdup(path));
	gtk_window_close(GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(b))));
}

// A square PNG: what the login screen, the lock screen and other desktops can show.
static void set_picture(const char *path, const char *file) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GdkPixbuf) full = gdk_pixbuf_new_from_file(file, &err);
	if (!full) {
		tell("That picture couldn't be read", err->message);
		return;
	}
	g_autoptr(GdkPixbuf) pic = gdk_pixbuf_apply_embedded_orientation(full);
	int w = gdk_pixbuf_get_width(pic), h = gdk_pixbuf_get_height(pic), side = MIN(w, h);
	g_autoptr(GdkPixbuf) square = gdk_pixbuf_new_subpixbuf(pic, (w - side) / 2, (h - side) / 2, side, side);
	g_autoptr(GdkPixbuf) small = gdk_pixbuf_scale_simple(square, 512, 512, GDK_INTERP_BILINEAR);
	g_autofree char *out = g_build_filename(g_get_user_runtime_dir(), "lnome-avatar.png", NULL);
	if (!gdk_pixbuf_save(small, out, "png", &err, NULL)) {
		tell("That picture couldn't be used", err->message);
		return;
	}
	user_call(path, "SetIconFile", g_variant_new("(s)", out));
}

static void on_picked(GtkNativeDialog *dialog, int response, gpointer path) {
	if (response == GTK_RESPONSE_ACCEPT) {
		g_autoptr(GFile) f = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(dialog));
		g_autofree char *file = f ? g_file_get_path(f) : NULL;
		if (file)
			set_picture(path, file);
	}
	g_free(path);
	g_object_unref(dialog);
}

static void on_picture(GtkButton *b, gpointer path) {
	GtkFileChooserNative *c = gtk_file_chooser_native_new("Picture", GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(b))), GTK_FILE_CHOOSER_ACTION_OPEN,
		"Choose", NULL);
	g_autoptr(GtkFileFilter) filter = gtk_file_filter_new();
	gtk_file_filter_set_name(filter, "Pictures");
	gtk_file_filter_add_pixbuf_formats(filter);
	gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(c), filter);
	g_signal_connect(c, "response", G_CALLBACK(on_picked), g_strdup(path));
	gtk_native_dialog_show(GTK_NATIVE_DIALOG(c));
}

static void dialog_row(GtkWidget *list, const char *title, const char *subtitle, GtkWidget *control) {
	GtkWidget *r = make_row(title, subtitle, control);
	sidebar_forget_row(r);
	gtk_list_box_append(GTK_LIST_BOX(list), r);
}

static void on_user(GtkButton *button, gpointer data) {
	const User *x = user_at(data);
	if (!x)
		return;
	char *path = g_strdup(x->path);
	Dialog d = dialog_new(x->name, NULL);
	g_object_set_data_full(G_OBJECT(d.window), "path", path, g_free);
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(d.column), list);

	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *name = gtk_entry_new();
	gtk_editable_set_text(GTK_EDITABLE(name), x->name);
	g_object_set_data(G_OBJECT(name), "path", path);
	gtk_box_append(GTK_BOX(h), name);
	GtkWidget *set = gtk_button_new_with_label("Save");
	g_signal_connect(set, "clicked", G_CALLBACK(on_name), name);
	gtk_box_append(GTK_BOX(h), set);
	dialog_row(list, "Name", NULL, h);

	GtkWidget *b = gtk_button_new_with_label("Choose…");
	g_signal_connect(b, "clicked", G_CALLBACK(on_picture), path);
	dialog_row(list, "Picture", NULL, b);
	b = gtk_button_new_with_label("Change…");
	g_signal_connect(b, "clicked", G_CALLBACK(on_password), path);
	dialog_row(list, "Password", NULL, b);

	gboolean last = x->admin && admins() < 2;
	GtkWidget *sw = gtk_switch_new();
	gtk_switch_set_active(GTK_SWITCH(sw), x->admin);
	gtk_widget_set_sensitive(sw, !last);
	g_object_set_data(G_OBJECT(sw), "path", path);
	g_signal_connect(sw, "notify::active", G_CALLBACK(on_admin), NULL);
	dialog_row(list, "Administrator", last ? "There has to be one" : "May install things and change the whole computer", sw);

	if (x->uid != getuid() && !last) {
		b = dialog_button(&d, "Remove…", "destructive-action", G_CALLBACK(on_remove), path);
	}
	dialog_button(&d, "Done", "suggested-action", NULL, NULL);
	gtk_window_present(GTK_WINDOW(d.window));
}

// ---- the list --------------------------------------------------------------------------------

static int by_name(gconstpointer a, gconstpointer b) {
	const User *x = *(User *const *)a, *y = *(User *const *)b;
	if ((x->uid == getuid()) != (y->uid == getuid()))
		return x->uid == getuid() ? -1 : 1;
	return g_utf8_collate(x->name, y->name);
}

static void show(void) {
	clear_list(u.list);
	g_ptr_array_sort(u.users, by_name);
	for (guint i = 0; i < u.users->len; i++) {
		User *x = u.users->pdata[i];
		LiveRow r = live_row("avatar-default-symbolic");
		if (x->icon && g_file_test(x->icon, G_FILE_TEST_IS_REGULAR))
			gtk_image_set_from_file(GTK_IMAGE(r.icon), x->icon);
		gtk_image_set_pixel_size(GTK_IMAGE(r.icon), 40);
		g_autofree char *sub = g_strdup_printf("%s%s%s", x->login, x->uid == getuid() ? ", you" : "", x->admin ? ", administrator" : "");
		live_row_text(&r, x->name, sub);
		GtkWidget *b = live_row_add(&r, gtk_button_new_from_icon_name("document-edit-symbolic"));
		gtk_widget_add_css_class(b, "flat");
		gtk_widget_set_tooltip_text(b, "Change");
		char *keep = g_strdup(x->path);
		g_object_set_data_full(G_OBJECT(r.row), "path", keep, g_free);
		g_signal_connect(b, "clicked", G_CALLBACK(on_user), keep);
		gtk_list_box_append(GTK_LIST_BOX(u.list), r.row);
	}
	gtk_widget_set_visible(u.list, u.users->len > 0);
}

typedef struct {
	char *path;
	guint round;
} Wait;

static void on_user_props(GVariant *d, const char *error, gpointer data) {
	Wait *w = data;
	if (w->round == u.round) {
		gboolean system = FALSE;
		if (d)
			g_variant_lookup(d, "SystemAccount", "b", &system);
		if (d && !system) {
			User *x = g_new0(User, 1);
			int type = 0;
			x->path = g_strdup(w->path);
			g_variant_lookup(d, "UserName", "s", &x->login);
			g_variant_lookup(d, "RealName", "s", &x->name);
			g_variant_lookup(d, "IconFile", "s", &x->icon);
			g_variant_lookup(d, "Uid", "t", &x->uid);
			g_variant_lookup(d, "AccountType", "i", &type);
			x->admin = type == 1;
			if (!x->name || !*x->name) {
				g_free(x->name);
				x->name = g_strdup(x->login ? x->login : "?");
			}
			g_ptr_array_add(u.users, x);
		}
		if (--u.left == 0)
			show();
	}
	g_free(w->path);
	g_free(w);
}

static void on_users(GVariant *v, const char *error, gpointer _) {
	gtk_widget_set_visible(u.none, v == NULL);
	gtk_widget_set_sensitive(u.add, v != NULL);
	if (!v)
		return;
	g_autoptr(GVariant) list = g_variant_get_child_value(v, 0);
	u.round++;
	u.left = g_variant_n_children(list);
	g_ptr_array_set_size(u.users, 0);
	for (gsize i = 0; i < g_variant_n_children(list); i++) {
		Wait *w = g_new0(Wait, 1);
		g_variant_get_child(list, i, "o", &w->path);
		w->round = u.round;
		bus_properties(AS, w->path, USER_IFACE, on_user_props, w);
	}
}

static void refresh(void) {
	bus_call(AS, AS_PATH, AS, "ListCachedUsers", NULL, on_users, NULL);
}

static void on_map(GtkWidget *w, gpointer _) {
	refresh();
}

GtkWidget *users_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	u.users = g_ptr_array_new_with_free_func(user_free);
	add_heading(column, "Who can log in");
	u.none = add_note(column, "The list of users (AccountsService) can't be reached.");
	gtk_widget_set_visible(u.none, FALSE);
	u.list = new_list();
	gtk_box_append(GTK_BOX(column), u.list);
	u.add = gtk_button_new_with_label("Add Someone…");
	gtk_widget_set_halign(u.add, GTK_ALIGN_START);
	gtk_widget_set_margin_top(u.add, 12);
	g_signal_connect(u.add, "clicked", G_CALLBACK(on_add), NULL);
	gtk_box_append(GTK_BOX(column), u.add);
	g_signal_connect(scroll, "map", G_CALLBACK(on_map), NULL);
	return scroll;
}
