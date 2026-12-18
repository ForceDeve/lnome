// The ScreenCast portal: an app (a call, OBS, a browser) asks to see a screen or a window, you pick
// which, and niri makes the PipeWire stream (through org.gnome.Mutter.ScreenCast, its name for that).
#include "portal.h"

#include <string.h>

#define CAST "org.gnome.Mutter.ScreenCast"
#define CAST_PATH "/org/gnome/Mutter/ScreenCast"
#define RESTORE_VENDOR "lnome"

enum { SCREEN = 1, WINDOW = 2 };
enum { ONCE = 0, WHILE_RUNNING = 1, UNTIL_REVOKED = 2 };

typedef struct {
	guint type;
	char *id;    // a screen's connector, a window's app
	char *title; // a window's
	guint64 window;
	// The stream.
	char *path;
	guint32 node;
	guint signal;
	int x, y, w, h;
	gboolean has_size;
} Source;

typedef struct {
	guint types, cursor, persist;
	gboolean multiple;
	GPtrArray *restore; // Source, or NULL
	char *niri;         // niri's session
	guint closed_signal;
	GPtrArray *streams; // Source: being shared
	gboolean started;
} Cast;

static void source_free(gpointer p) {
	Source *s = p;
	if (s->signal)
		g_dbus_connection_signal_unsubscribe(bus, s->signal);
	g_free(s->id);
	g_free(s->title);
	g_free(s->path);
	g_free(s);
}

static Source *source_copy(const Source *s) {
	Source *c = g_new0(Source, 1);
	c->type = s->type;
	c->id = g_strdup(s->id);
	c->title = g_strdup(s->title);
	c->window = s->window;
	return c;
}

static GVariant *niri_call(const char *name, const char *path, const char *iface, const char *method, GVariant *args,
	const char *type) {
	g_autoptr(GError) err = NULL;
	GVariant *v = g_dbus_connection_call_sync(bus, name, path, iface, method, args, G_VARIANT_TYPE(type),
		G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
	if (!v)
		g_warning("niri: %s: %s", method, err->message);
	return v;
}

static void cast_closed(Session *session) {
	Cast *c = session->data;
	if (c->closed_signal)
		g_dbus_connection_signal_unsubscribe(bus, c->closed_signal);
	if (c->niri)
		g_dbus_connection_call(bus, CAST, c->niri, CAST ".Session", "Stop", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL,
			NULL, NULL);
	g_clear_pointer(&c->streams, g_ptr_array_unref);
	g_clear_pointer(&c->restore, g_ptr_array_unref);
	g_free(c->niri);
	g_free(c);
}

// ---- what there is to share ---------------------------------------------------------------------

static void add_screens(GPtrArray *out, GPtrArray *names) {
	g_autoptr(GVariant) v = niri_call("org.gnome.Mutter.DisplayConfig", "/org/gnome/Mutter/DisplayConfig",
		"org.gnome.Mutter.DisplayConfig", "GetCurrentState", NULL,
		"(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})");
	if (!v)
		return;
	g_autoptr(GVariant) monitors = g_variant_get_child_value(v, 1), logical = g_variant_get_child_value(v, 2);
	for (gsize i = 0; i < g_variant_n_children(logical); i++) {
		g_autoptr(GVariant) list = NULL;
		g_variant_get_child(logical, i, "(iidub@a(ssss)a{sv})", NULL, NULL, NULL, NULL, NULL, &list, NULL);
		if (!g_variant_n_children(list))
			continue;
		// One entry for a screen and its mirrors.
		const char *connector, *make, *model;
		g_variant_get_child(list, 0, "(&s&s&s&s)", &connector, &make, &model, NULL);
		Source *s = g_new0(Source, 1);
		s->type = SCREEN;
		s->id = g_strdup(connector);
		g_ptr_array_add(out, s);
		char *name = NULL;
		for (gsize k = 0; k < g_variant_n_children(monitors) && !name; k++) {
			g_autoptr(GVariant) props = NULL;
			const char *c;
			g_variant_get_child(monitors, k, "((&s&s&s&s)a(siiddada{sv})@a{sv})", &c, NULL, NULL, NULL, NULL, &props);
			if (!strcmp(c, connector))
				g_variant_lookup(props, "display-name", "s", &name);
		}
		g_ptr_array_add(names, name ? name : g_strdup_printf("%s %s", make, model));
	}
}

static int by_title(gconstpointer a, gconstpointer b) {
	const Source *x = *(Source *const *)a, *y = *(Source *const *)b;
	int c = g_utf8_collate(x->id, y->id);
	return c ? c : g_utf8_collate(x->title, y->title);
}

static void add_windows(GPtrArray *out) {
	g_autoptr(GVariant) v = niri_call("org.gnome.Shell.Introspect", "/org/gnome/Shell/Introspect",
		"org.gnome.Shell.Introspect", "GetWindows", NULL, "(a{ta{sv}})");
	if (!v)
		return;
	g_autoptr(GVariantIter) it = NULL;
	g_variant_get(v, "(a{ta{sv}})", &it);
	guint64 id;
	GVariant *props;
	while (g_variant_iter_loop(it, "{t@a{sv}}", &id, &props)) {
		const char *title = "", *app = "";
		g_variant_lookup(props, "title", "&s", &title);
		g_variant_lookup(props, "app-id", "&s", &app);
		// niri's stand-in for "whichever window I choose later", and lnome's own dialogs.
		if (!strcmp(app, "rs.bxt.niri.desktop") || g_str_has_prefix(app, "dev.lnome.Dialogs")
			|| g_str_has_prefix(app, "dev.lnome.Askpass"))
			continue;
		Source *s = g_new0(Source, 1);
		s->type = WINDOW;
		s->window = id;
		s->id = g_strdup(app);
		s->title = g_strdup(title);
		g_ptr_array_add(out, s);
	}
	g_ptr_array_sort(out, by_title);
}

// ---- starting -----------------------------------------------------------------------------------

typedef struct {
	char *session;
	gboolean remember;
	// The picker.
	GPtrArray *sources;
	GPtrArray *checks; // one per source
	GtkWidget *keep, *ok;
	GtkWidget *group; // never shown: makes the checks round, even a lone one
} Start;

static void start_free(gpointer p) {
	Start *st = p;
	g_free(st->session);
	g_clear_pointer(&st->sources, g_ptr_array_unref);
	g_clear_pointer(&st->checks, g_ptr_array_unref);
	g_clear_object(&st->group);
	g_free(st);
}

static GVariant *restore_data(GPtrArray *streams) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a(uss)"));
	for (guint i = 0; i < streams->len; i++) {
		Source *s = streams->pdata[i];
		g_variant_builder_add(&b, "(uss)", s->type, s->id, s->title ? s->title : "");
	}
	return g_variant_new("(suv)", RESTORE_VENDOR, 1, g_variant_builder_end(&b));
}

static void on_node(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *signal,
	GVariant *params, gpointer data) {
	Request *r = data;
	if (r->done)
		return;
	Start *st = r->data;
	Session *session = session_find(st->session);
	if (!session)
		return;
	Cast *cast = session->data;
	gboolean all = TRUE;
	for (guint i = 0; i < cast->streams->len; i++) {
		Source *s = cast->streams->pdata[i];
		if (!strcmp(s->path, path))
			g_variant_get(params, "(u)", &s->node);
		all &= s->node != 0;
	}
	if (!all)
		return;

	GVariantBuilder streams, results;
	g_variant_builder_init(&streams, G_VARIANT_TYPE("a(ua{sv})"));
	for (guint i = 0; i < cast->streams->len; i++) {
		Source *s = cast->streams->pdata[i];
		g_variant_builder_open(&streams, G_VARIANT_TYPE("(ua{sv})"));
		g_variant_builder_add(&streams, "u", s->node);
		g_variant_builder_open(&streams, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&streams, "{sv}", "source_type", g_variant_new_uint32(s->type));
		if (s->has_size) {
			g_variant_builder_add(&streams, "{sv}", "position", g_variant_new("(ii)", s->x, s->y));
			g_variant_builder_add(&streams, "{sv}", "size", g_variant_new("(ii)", s->w, s->h));
		}
		g_variant_builder_close(&streams);
		g_variant_builder_close(&streams);
	}
	g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&results, "{sv}", "streams", g_variant_builder_end(&streams));
	if (st->remember && cast->persist != ONCE) {
		g_variant_builder_add(&results, "{sv}", "persist_mode", g_variant_new_uint32(cast->persist));
		g_variant_builder_add(&results, "{sv}", "restore_data", restore_data(cast->streams));
	} else {
		g_variant_builder_add(&results, "{sv}", "persist_mode", g_variant_new_uint32(ONCE));
	}
	cast->started = TRUE;
	request_finish(r, RESPONSE_OK, g_variant_builder_end(&results));
}

static gboolean start_timed_out(gpointer data) {
	Request *r = data;
	if (!r->done) {
		g_warning("niri started no stream");
		Session *session = session_find(((Start *)r->data)->session);
		request_finish(r, RESPONSE_FAILED, NULL);
		if (session)
			session_end(session, TRUE);
	}
	return G_SOURCE_REMOVE;
}

// niri ended it: "stop sharing" in the top bar, or what was shared is gone.
static void on_niri_closed(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *signal, GVariant *params, gpointer data) {
	Session *session = session_find(data);
	if (!session)
		return;
	g_clear_pointer(&((Cast *)session->data)->niri, g_free);
	session_end(session, TRUE);
}

// Takes `sources`.
static void start_sharing(Request *r, GPtrArray *sources) {
	static const guint niri_cursor[] = {[1] = 0, [2] = 1, [4] = 2};
	Session *session = session_find(((Start *)r->data)->session);
	if (!session) {
		g_ptr_array_unref(sources);
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	Cast *cast = session->data;
	g_clear_pointer(&cast->streams, g_ptr_array_unref);
	cast->streams = sources;
	gboolean ok = FALSE;
	g_autoptr(GVariant) v = niri_call(CAST, CAST_PATH, CAST, "CreateSession",
		g_variant_new("(@a{sv})", g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)), "(o)");
	if (v) {
		g_variant_get(v, "(o)", &cast->niri);
		cast->closed_signal = g_dbus_connection_signal_subscribe(bus, CAST, CAST ".Session", "Closed", cast->niri, NULL,
			G_DBUS_SIGNAL_FLAGS_NONE, on_niri_closed, g_strdup(session->path), g_free);
		ok = TRUE;
	}
	for (guint i = 0; ok && i < sources->len; i++) {
		Source *s = sources->pdata[i];
		GVariantBuilder b;
		g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&b, "{sv}", "cursor-mode", g_variant_new_uint32(niri_cursor[cast->cursor]));
		g_autoptr(GVariant) stream = NULL;
		if (s->type == SCREEN) {
			stream = niri_call(CAST, cast->niri, CAST ".Session", "RecordMonitor", g_variant_new("(sa{sv})", s->id, &b), "(o)");
		} else {
			g_variant_builder_add(&b, "{sv}", "window-id", g_variant_new_uint64(s->window));
			stream = niri_call(CAST, cast->niri, CAST ".Session", "RecordWindow", g_variant_new("(a{sv})", &b), "(o)");
		}
		ok = stream != NULL;
		if (!ok)
			break;
		g_variant_get(stream, "(o)", &s->path);
		s->signal = g_dbus_connection_signal_subscribe(bus, CAST, CAST ".Stream", "PipeWireStreamAdded", s->path, NULL,
			G_DBUS_SIGNAL_FLAGS_NONE, on_node, request_ref(r), (GDestroyNotify)request_unref);
		if (s->type != SCREEN)
			continue;
		g_autoptr(GVariant) p = niri_call(CAST, s->path, "org.freedesktop.DBus.Properties", "Get",
			g_variant_new("(ss)", CAST ".Stream", "Parameters"), "(v)");
		g_autoptr(GVariant) box = p ? g_variant_get_child_value(p, 0) : NULL, dict = box ? g_variant_get_variant(box) : NULL;
		if (dict && g_variant_is_of_type(dict, G_VARIANT_TYPE_VARDICT))
			s->has_size = g_variant_lookup(dict, "position", "(ii)", &s->x, &s->y)
				&& g_variant_lookup(dict, "size", "(ii)", &s->w, &s->h);
	}
	if (ok) {
		g_autoptr(GVariant) started = niri_call(CAST, cast->niri, CAST ".Session", "Start", NULL, "()");
		ok = started != NULL;
	}
	if (!ok) {
		request_finish(r, RESPONSE_FAILED, NULL);
		session_end(session, TRUE);
		return;
	}
	g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, 10, start_timed_out, request_ref(r), (GDestroyNotify)request_unref);
}

// ---- the picker ---------------------------------------------------------------------------------

static void update_ok(Start *st) {
	gboolean any = FALSE;
	for (guint i = 0; i < st->checks->len; i++)
		any |= gtk_check_button_get_active(st->checks->pdata[i]);
	gtk_widget_set_sensitive(st->ok, any);
}

static void on_toggled(GtkCheckButton *b, gpointer st) {
	update_ok(st);
}

static void on_picked(Request *r, gboolean ok) {
	Start *st = r->data;
	GPtrArray *picked = g_ptr_array_new_with_free_func(source_free);
	for (guint i = 0; i < st->checks->len; i++)
		if (gtk_check_button_get_active(st->checks->pdata[i]))
			g_ptr_array_add(picked, source_copy(st->sources->pdata[i]));
	if (!picked->len) {
		g_ptr_array_unref(picked);
		return;
	}
	st->remember = st->keep && gtk_check_button_get_active(GTK_CHECK_BUTTON(st->keep));
	g_clear_pointer(&r->window, gtk_window_destroy);
	start_sharing(r, picked);
}

static void on_row(GtkListBox *list, GtkListBoxRow *row, gpointer data) {
	GtkCheckButton *check = g_object_get_data(G_OBJECT(row), "check");
	GtkCheckButton *group = g_object_get_data(G_OBJECT(check), "single");
	gtk_check_button_set_active(check, group ? TRUE : !gtk_check_button_get_active(check));
}

static void add_group(GtkWidget *box, Start *st, guint type, const char *heading, GPtrArray *names, gboolean multiple) {
	gboolean any = FALSE;
	for (guint i = 0; i < st->sources->len; i++)
		any |= ((Source *)st->sources->pdata[i])->type == type;
	if (!any)
		return;
	GtkWidget *l = gtk_label_new(heading);
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_widget_add_css_class(l, "group");
	gtk_box_append(GTK_BOX(box), l);
	GtkWidget *list = ui_list(box, type == SCREEN ? 220 : 330);
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list), TRUE);
	g_signal_connect(list, "row-activated", G_CALLBACK(on_row), NULL);
	for (guint i = 0; i < st->sources->len; i++) {
		Source *s = st->sources->pdata[i];
		if (s->type != type)
			continue;
		GtkWidget *row;
		if (type == SCREEN) {
			row = ui_list_row(list, NULL, "video-display", names->pdata[i], s->id);
		} else {
			g_autoptr(GDesktopAppInfo) info = ui_app_info(s->id);
			GIcon *icon = info ? g_app_info_get_icon(G_APP_INFO(info)) : NULL;
			g_autofree char *app = info ? g_strdup(g_app_info_get_display_name(G_APP_INFO(info))) : g_strdup(s->id);
			if (g_str_has_suffix(app, ".desktop"))
				app[strlen(app) - 8] = 0;
			row = ui_list_row(list, icon, "application-x-executable", *s->title ? s->title : app, *s->title ? app : NULL);
		}
		GtkWidget *check = gtk_check_button_new();
		if (!multiple) {
			g_object_set_data(G_OBJECT(check), "single", check);
			if (!st->group)
				st->group = g_object_ref_sink(gtk_check_button_new());
			gtk_check_button_set_group(GTK_CHECK_BUTTON(check), GTK_CHECK_BUTTON(st->group));
		}
		g_signal_connect(check, "toggled", G_CALLBACK(on_toggled), st);
		gtk_box_append(GTK_BOX(gtk_list_box_row_get_child(GTK_LIST_BOX_ROW(row))), check);
		g_object_set_data(G_OBJECT(row), "check", check);
		g_ptr_array_add(st->checks, g_object_ref(check));
	}
}

static void ask(Request *r, Cast *cast, const char *app_id, const char *parent) {
	Start *st = r->data;
	if (!ui_ready()) {
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	st->sources = g_ptr_array_new_with_free_func(source_free);
	st->checks = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) windows = g_ptr_array_new(); // given to `sources`
	if (cast->types & SCREEN)
		add_screens(st->sources, names);
	if (cast->types & WINDOW)
		add_windows(windows);
	for (guint i = 0; i < windows->len; i++)
		g_ptr_array_add(st->sources, windows->pdata[i]);

	g_autofree char *name = ui_app_name(app_id);
	g_autofree char *body = g_strdup_printf("%s wants to see your screen. Pick what it gets.", name);
	GtkWidget *box = ui_dialog(r, "video-display-symbolic", "Share your screen?", body, "_Share", on_picked, &st->ok);
	add_group(box, st, SCREEN, "Screens", names, cast->multiple);
	add_group(box, st, WINDOW, "Windows", NULL, cast->multiple);
	if (!st->sources->len)
		ui_add_text(box, "There's nothing to share.", "info");
	// The only screen, or the only thing, is most likely it.
	if (names->len == 1 || st->sources->len == 1)
		gtk_check_button_set_active(st->checks->pdata[0], TRUE);
	if (cast->persist != ONCE) {
		// Browsers and chats ask twice, for the preview and for the real thing: only until they
		// close, so on unless you say otherwise.
		gboolean running = cast->persist == WHILE_RUNNING;
		st->keep = gtk_check_button_new_with_label(running ? "Don't ask again until it's closed" : "Don't ask again for this");
		gtk_check_button_set_active(GTK_CHECK_BUTTON(st->keep), running);
		gtk_box_append(GTK_BOX(box), st->keep);
	}
	update_ok(st);
	ui_dialog_show(r, parent);
}

// ---- calls --------------------------------------------------------------------------------------

// What was allowed for good the last time, or NULL.
static GPtrArray *read_restore(GVariant *opts) {
	g_autoptr(GVariant) box = g_variant_lookup_value(opts, "restore_data", G_VARIANT_TYPE("(suv)")), list = NULL;
	const char *vendor;
	guint version;
	if (!box)
		return NULL;
	g_variant_get(box, "(&suv)", &vendor, &version, &list);
	if (strcmp(vendor, RESTORE_VENDOR) || version != 1 || !g_variant_is_of_type(list, G_VARIANT_TYPE("a(uss)")))
		return NULL;
	GPtrArray *out = g_ptr_array_new_with_free_func(source_free);
	for (gsize i = 0; i < g_variant_n_children(list); i++) {
		Source *s = g_new0(Source, 1);
		g_variant_get_child(list, i, "(uss)", &s->type, &s->id, &s->title);
		g_ptr_array_add(out, s);
	}
	return out;
}

// The same screens and windows as they are now, or NULL if one of them is gone: then you're asked.
static GPtrArray *find_again(Cast *cast) {
	if (!cast->restore || !cast->restore->len)
		return NULL;
	g_autoptr(GPtrArray) have = g_ptr_array_new_with_free_func(source_free), names = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) windows = g_ptr_array_new();
	add_screens(have, names);
	add_windows(windows);
	for (guint i = 0; i < windows->len; i++)
		g_ptr_array_add(have, windows->pdata[i]);
	GPtrArray *found = g_ptr_array_new_with_free_func(source_free);
	for (guint i = 0; i < cast->restore->len; i++) {
		Source *want = cast->restore->pdata[i], *best = NULL;
		for (guint k = 0; k < have->len && (cast->types & want->type); k++) {
			Source *s = have->pdata[k];
			// A window has to have the same title too: another one of that app may show anything.
			if (s->type == want->type && !strcmp(s->id, want->id) && (s->type == SCREEN || !strcmp(s->title, want->title)))
				best = s;
		}
		if (!best) {
			g_ptr_array_unref(found);
			return NULL;
		}
		g_ptr_array_add(found, source_copy(best));
	}
	return found;
}

void cast_call(const char *method, GVariant *params, GDBusMethodInvocation *inv) {
	const char *handle, *path, *app_id, *parent = "";
	g_autoptr(GVariant) opts = NULL;
	if (!strcmp(method, "Start"))
		g_variant_get(params, "(&o&o&s&s@a{sv})", &handle, &path, &app_id, &parent, &opts);
	else
		g_variant_get(params, "(&o&o&s@a{sv})", &handle, &path, &app_id, &opts);
	Request *r = request_new(inv, handle);
	Session *session = session_find(path);

	if (!strcmp(method, "CreateSession")) {
		if (session) {
			request_finish(r, RESPONSE_FAILED, NULL);
			return;
		}
		session = session_new(path, cast_closed);
		Cast *cast = session->data = g_new0(Cast, 1);
		cast->types = SCREEN;
		cast->cursor = 1;
		GVariantBuilder b;
		g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
		g_variant_builder_add(&b, "{sv}", "session_id", g_variant_new_string(path));
		request_finish(r, RESPONSE_OK, g_variant_builder_end(&b));
		return;
	}
	Cast *cast = session && session->closed == cast_closed ? session->data : NULL;
	if (!cast || cast->started) {
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	if (!strcmp(method, "SelectSources")) {
		g_variant_lookup(opts, "types", "u", &cast->types);
		g_variant_lookup(opts, "multiple", "b", &cast->multiple);
		g_variant_lookup(opts, "cursor_mode", "u", &cast->cursor);
		g_variant_lookup(opts, "persist_mode", "u", &cast->persist);
		cast->types &= SCREEN | WINDOW;
		if (cast->cursor != 2 && cast->cursor != 4)
			cast->cursor = 1;
		g_clear_pointer(&cast->restore, g_ptr_array_unref);
		cast->restore = read_restore(opts);
		request_finish(r, cast->types ? RESPONSE_OK : RESPONSE_FAILED, NULL);
		return;
	}
	Start *st = g_new0(Start, 1);
	st->session = g_strdup(path);
	r->data = st;
	r->free_data = start_free;
	GPtrArray *again = find_again(cast);
	if (again) {
		st->remember = TRUE;
		start_sharing(r, again);
	} else {
		ask(r, cast, app_id, parent);
	}
}
