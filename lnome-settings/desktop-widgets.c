// lnome-settings: the Widgets page: the ones on the desktop, with their options, and the ones there are
// to add. Everything here comes from the widgets' .widget files (lnome-common/widgets.h); their code is
// only ever loaded by lnome-widgets, which lnome-shell runs while there's a widget.
#include "ui.h"
#include "../lnome-common/widgets.h"

static struct {
	GtkWidget *on, *add, *page;
	GPtrArray *kinds;
	GFileMonitor *file;
	GPtrArray *dirs; // GFileMonitor*
	guint refresh_id;
	char *shown; // what `on` shows: which widgets there are and what they're set to
} d;

static void refresh(void);
static void fill(void);

typedef struct {
	char *name; // the widget's group
	char *key;
	char **ids;
} Ref;

static void ref_free(gpointer p, GClosure *c) {
	Ref *r = p;
	g_free(r->name);
	g_free(r->key);
	g_strfreev(r->ids);
	g_free(r);
}

static Ref *ref_new(const char *name, const char *key, char **ids) {
	Ref *r = g_new0(Ref, 1);
	r->name = g_strdup(name), r->key = g_strdup(key), r->ids = g_strdupv(ids);
	return r;
}

static void set_value(const char *name, const char *key, const char *value) {
	g_autoptr(GKeyFile) kf = lnome_widgets_load();
	if (!g_key_file_has_group(kf, name))
		return;
	g_key_file_set_string(kf, name, key, value);
	lnome_widgets_save(kf);
	refresh(); // rows that depend on it
}

static void on_choice(GObject *dd, GParamSpec *ps, gpointer data) {
	Ref *r = data;
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (i < g_strv_length(r->ids))
		set_value(r->name, r->key, r->ids[i]);
}

static void on_switch(GObject *sw, GParamSpec *ps, gpointer data) {
	Ref *r = data;
	set_value(r->name, r->key, gtk_switch_get_active(GTK_SWITCH(sw)) ? "true" : "false");
}

static void on_remove(GtkButton *b, gpointer data) {
	g_autoptr(GKeyFile) kf = lnome_widgets_load();
	g_key_file_remove_group(kf, ((Ref *)data)->name, NULL);
	lnome_widgets_save(kf);
	refresh();
}

static void on_add(GtkButton *b, gpointer data) {
	const char *type = ((Ref *)data)->name;
	g_autoptr(GKeyFile) kf = lnome_widgets_load();
	g_autofree char *name = NULL;
	for (int i = 1; !name || g_key_file_has_group(kf, name); i++) {
		g_free(name);
		name = g_strdup_printf("%s-%d", type, i);
	}
	g_key_file_set_string(kf, name, "type", type); // lnome-widgets finds it a place
	lnome_widgets_save(kf);
	refresh();
}

static GtkWidget *dropdown(const char *name, const char *key, char **ids, char **labels, const char *now) {
	GtkWidget *dd = gtk_drop_down_new_from_strings((const char *const *)labels);
	for (guint i = 0; ids[i]; i++)
		if (!g_strcmp0(ids[i], now))
			gtk_drop_down_set_selected(GTK_DROP_DOWN(dd), i);
	g_signal_connect_data(dd, "notify::selected", G_CALLBACK(on_choice), ref_new(name, key, ids), ref_free, 0);
	return dd;
}

static const LnomeWidgetKind *kind_of(const char *type) {
	for (guint i = 0; type && i < d.kinds->len; i++) {
		const LnomeWidgetKind *k = g_ptr_array_index(d.kinds, i);
		if (!strcmp(k->type, type))
			return k;
	}
	return NULL;
}

static gboolean holds(GKeyFile *kf, const char *name, const LnomeWidgetKind *k, const LnomeWidgetOption *o) {
	for (guint i = 0; o->only_key && i < k->options->len; i++) {
		const LnomeWidgetOption *other = g_ptr_array_index(k->options, i);
		if (strcmp(other->key, o->only_key))
			continue;
		g_autofree char *v = lnome_widget_value(kf, name, other);
		return g_strv_contains((const char *const *)o->only_values, v);
	}
	return TRUE;
}

// The search doesn't list these rows: they come and go.
static void add_row(GtkWidget *list, GtkWidget *row) {
	sidebar_forget_row(row);
	gtk_list_box_append(GTK_LIST_BOX(list), row);
}

static void one_widget(GKeyFile *kf, const char *name, int number) {
	g_autofree char *type = g_key_file_get_string(kf, name, "type", NULL);
	const LnomeWidgetKind *k = kind_of(type);
	g_autofree char *title = k ? number > 1 ? g_strdup_printf("%s %d", k->name, number) : g_strdup(k->name)
							   : g_strdup_printf("%s (not installed)", type ? type : name);
	add_heading(d.on, title);
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(d.on), list);
	if (k) {
		g_autofree char *size = g_key_file_get_string(kf, name, "size", NULL);
		if (k->sizes->len > 1) {
			g_auto(GStrv) ids = g_new0(char *, k->sizes->len + 1), labels = g_new0(char *, k->sizes->len + 1);
			for (guint i = 0; i < k->sizes->len; i++) {
				const LnomeWidgetSize *s = g_ptr_array_index(k->sizes, i);
				ids[i] = g_strdup(s->id);
				labels[i] = g_strdup_printf("%s (%d × %d)", s->label, s->cols, s->rows);
			}
			add_row(list, make_row("Size", NULL, dropdown(name, "size", ids, labels, lnome_widget_size_of(k, size)->id)));
		}
		for (guint i = 0; i < k->options->len; i++) {
			const LnomeWidgetOption *o = g_ptr_array_index(k->options, i);
			if (!holds(kf, name, k, o))
				continue;
			g_autofree char *now = lnome_widget_value(kf, name, o);
			GtkWidget *control;
			if (o->ids) {
				control = dropdown(name, o->key, o->ids, o->labels, now);
			} else {
				control = gtk_switch_new();
				gtk_switch_set_active(GTK_SWITCH(control), !strcmp(now, "true"));
				g_signal_connect_data(control, "notify::active", G_CALLBACK(on_switch), ref_new(name, o->key, NULL), ref_free, 0);
			}
			add_row(list, make_row(o->title, o->subtitle, control));
		}
	}
	GtkWidget *remove = gtk_button_new_with_label("Remove");
	g_signal_connect_data(remove, "clicked", G_CALLBACK(on_remove), ref_new(name, NULL, NULL), ref_free, 0);
	add_row(list, make_row("Take it off the desktop", NULL, remove));
}

static void clear(GtkWidget *box) {
	GtkWidget *c;
	while ((c = gtk_widget_get_first_child(box)))
		gtk_box_remove(GTK_BOX(box), c);
}

static void fill(void) {
	g_clear_pointer(&d.kinds, g_ptr_array_unref);
	d.kinds = lnome_widget_kinds();

	g_autoptr(GKeyFile) kf = lnome_widgets_load();
	g_auto(GStrv) names = g_key_file_get_groups(kf, NULL);
	clear(d.on);
	g_autoptr(GHashTable) count = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (char **n = names; *n; n++) {
		char *type = g_key_file_get_string(kf, *n, "type", NULL);
		if (!type)
			type = g_strdup("");
		int number = GPOINTER_TO_INT(g_hash_table_lookup(count, type)) + 1;
		g_hash_table_replace(count, type, GINT_TO_POINTER(number));
		one_widget(kf, *n, number);
	}

	clear(d.add);
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(d.add), list);
	for (guint i = 0; i < d.kinds->len; i++) {
		const LnomeWidgetKind *k = g_ptr_array_index(d.kinds, i);
		GtkWidget *add = gtk_button_new_with_label("Add");
		g_signal_connect_data(add, "clicked", G_CALLBACK(on_add), ref_new(k->type, NULL, NULL), ref_free, 0);
		add_row(list, make_row(k->name, k->description, add));
	}
	if (!d.kinds->len)
		add_row(list, make_row("No widgets installed", "They come as packages of their own, such as lnome-widget-clock", NULL));
}

// What the page shows, but for the places (dragging a widget changes nothing here).
static char *state(void) {
	g_autoptr(GKeyFile) kf = lnome_widgets_load();
	g_auto(GStrv) names = g_key_file_get_groups(kf, NULL);
	for (char **n = names; *n; n++) {
		g_key_file_remove_key(kf, *n, "x", NULL);
		g_key_file_remove_key(kf, *n, "y", NULL);
	}
	GString *s = g_string_new(NULL);
	g_autofree char *text = g_key_file_to_data(kf, NULL, NULL);
	g_string_append(s, text);
	g_autoptr(GPtrArray) kinds = lnome_widget_kinds();
	for (guint i = 0; i < kinds->len; i++)
		g_string_append_printf(s, "\n%s", ((LnomeWidgetKind *)g_ptr_array_index(kinds, i))->type);
	return g_string_free(s, FALSE);
}

static gboolean do_refresh(gpointer _) {
	d.refresh_id = 0;
	char *now = state();
	if (!g_strcmp0(now, d.shown)) {
		g_free(now);
		return G_SOURCE_REMOVE;
	}
	g_free(d.shown);
	d.shown = now;
	fill();
	return G_SOURCE_REMOVE;
}

// Later: the control that asked for it is one of those replaced.
static void refresh(void) {
	if (!d.refresh_id)
		d.refresh_id = g_timeout_add(60, do_refresh, NULL);
}

static void on_file(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent e, gpointer _) {
	refresh();
}

GtkWidget *widgets_page(void) {
	GtkWidget *column;
	d.page = new_page(&column);
	add_note(column, "Drag a widget on the desktop to move it; a right click on one brings you here. "
					 "Without any, nothing of this runs.");
	add_heading(column, "Add a widget");
	d.add = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(column), d.add);
	d.on = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(column), d.on);
	d.shown = state();
	fill();

	g_autofree char *path = lnome_widgets_ini();
	g_autoptr(GFile) f = g_file_new_for_path(path);
	d.file = g_file_monitor_file(f, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
	if (d.file)
		g_signal_connect(d.file, "changed", G_CALLBACK(on_file), NULL);
	d.dirs = g_ptr_array_new();
	g_auto(GStrv) dirs = lnome_widget_dirs();
	for (char **dir = dirs; *dir; dir++) {
		g_autoptr(GFile) g = g_file_new_for_path(*dir);
		GFileMonitor *m = g_file_monitor_directory(g, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
		if (!m)
			continue;
		g_signal_connect(m, "changed", G_CALLBACK(on_file), NULL);
		g_ptr_array_add(d.dirs, m);
	}
	return d.page;
}
