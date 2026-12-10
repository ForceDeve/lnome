// lnome-settings: the sidebar. Pages grouped under headings; typing in the search box (or just
// typing) lists the matching pages and settings instead, and picking one goes to it.
#include "ui.h"

#include <string.h>

#define MAX_RESULTS 40

typedef struct {
	GtkWidget *row;
	char *title, *subtitle;
} Entry;

static GPtrArray *entries; // Entry*, every make_row row; they live as long as the app

static struct {
	GtkStack *stack;
	GArray *pages; // SidebarPage, in the order of the rows of `nav`
	GtkWidget *entry;
	GtkWidget *lists; // GtkStack: the page list / the results
	GtkWidget *nav;
	GtkWidget *results;
	GtkWidget *none;
} sb;

void sidebar_index_row(GtkWidget *row, const char *title, const char *subtitle) {
	if (!entries)
		entries = g_ptr_array_new();
	Entry *e = g_new0(Entry, 1);
	e->row = row;
	e->title = g_strdup(title);
	e->subtitle = g_strdup(subtitle);
	g_ptr_array_add(entries, e);
}

static const char *page_title(GtkWidget *child) {
	return gtk_stack_page_get_title(gtk_stack_get_page(sb.stack, child));
}

void sidebar_forget_row(GtkWidget *row) {
	for (guint i = 0; entries && i < entries->len; i++) {
		Entry *e = g_ptr_array_index(entries, i);
		if (e->row != row)
			continue;
		g_free(e->title);
		g_free(e->subtitle);
		g_free(e);
		g_ptr_array_remove_index(entries, i);
		return;
	}
}

static const SidebarPage *page_at(int i) {
	return &g_array_index(sb.pages, SidebarPage, i);
}

// The page a row is on; NULL if the row (or something it's in) isn't shown at the moment.
static GtkWidget *page_of(GtkWidget *row) {
	for (GtkWidget *w = row; w; w = gtk_widget_get_parent(w)) {
		if (!gtk_widget_get_visible(w))
			return NULL;
		if (gtk_widget_get_parent(w) == GTK_WIDGET(sb.stack))
			return w;
	}
	return NULL;
}

static const char *section_of(GtkWidget *row) {
	GtkWidget *list = gtk_widget_get_parent(row);
	GtkWidget *h = list ? gtk_widget_get_prev_sibling(list) : NULL;
	return h && GTK_IS_LABEL(h) && gtk_widget_has_css_class(h, "lnome-heading") ? gtk_label_get_text(GTK_LABEL(h)) : NULL;
}

// ---- going there ----------------------------------------------------------------------------

static gboolean unflash(gpointer row) {
	gtk_widget_remove_css_class(row, "lnome-found");
	g_object_unref(row);
	return G_SOURCE_REMOVE;
}

static gboolean scroll_to(gpointer data) {
	GtkWidget *row = data;
	GtkWidget *scroll = gtk_widget_get_ancestor(row, GTK_TYPE_SCROLLED_WINDOW);
	GtkWidget *view = scroll ? gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(scroll)) : NULL;
	double y;
	if (view && gtk_widget_translate_coordinates(row, view, 0, 0, NULL, &y)) {
		GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
		// `y` counts from the top of what's scrolled into view.
		double room = (gtk_adjustment_get_page_size(adj) - gtk_widget_get_height(row)) / 2;
		gtk_adjustment_set_value(adj, gtk_adjustment_get_value(adj) + y - MAX(room, 0));
	}
	gtk_widget_add_css_class(row, "lnome-found");
	g_timeout_add(1600, unflash, g_object_ref(row));
	g_object_unref(row);
	return G_SOURCE_REMOVE;
}

static void go_to(GtkListBoxRow *result) {
	GtkWidget *child = g_object_get_data(G_OBJECT(result), "page");
	GtkWidget *row = g_object_get_data(G_OBJECT(result), "row");
	if (!child)
		return;
	gtk_stack_set_visible_child(sb.stack, child);
	if (row) // once the page has been laid out
		g_timeout_add(150, scroll_to, g_object_ref(row));
}

// ---- search ---------------------------------------------------------------------------------

static gboolean has_words(char **words, const char *text) {
	g_autofree char *t = g_utf8_casefold(text, -1);
	for (char **w = words; *w; w++)
		if (!strstr(t, *w))
			return FALSE;
	return TRUE;
}

static void add_result(GtkWidget *page, GtkWidget *row, const char *title, const char *where) {
	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
	GtkWidget *t = gtk_label_new(title);
	gtk_label_set_xalign(GTK_LABEL(t), 0);
	gtk_label_set_ellipsize(GTK_LABEL(t), PANGO_ELLIPSIZE_END);
	gtk_box_append(GTK_BOX(v), t);
	if (where) {
		GtkWidget *s = gtk_label_new(where);
		gtk_label_set_xalign(GTK_LABEL(s), 0);
		gtk_label_set_ellipsize(GTK_LABEL(s), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(s, "subtitle");
		gtk_box_append(GTK_BOX(v), s);
	}
	GtkWidget *r = gtk_list_box_row_new();
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(r), v);
	g_object_set_data(G_OBJECT(r), "page", page);
	g_object_set_data(G_OBJECT(r), "row", row);
	gtk_list_box_append(GTK_LIST_BOX(sb.results), r);
}

static void on_search(GtkSearchEntry *entry, gpointer _) {
	GtkWidget *old;
	while ((old = gtk_widget_get_first_child(sb.results)))
		gtk_list_box_remove(GTK_LIST_BOX(sb.results), old);

	g_autofree char *query = g_utf8_casefold(gtk_editable_get_text(GTK_EDITABLE(entry)), -1);
	g_strstrip(query);
	if (!*query) {
		gtk_stack_set_visible_child_name(GTK_STACK(sb.lists), "pages");
		return;
	}
	g_auto(GStrv) words = g_strsplit_set(query, " ", -1);

	int n = 0;
	// Pages, then settings whose name matches, then ones where the rest does.
	for (guint i = 0; i < sb.pages->len; i++) {
		GtkWidget *page = gtk_stack_get_child_by_name(sb.stack, page_at(i)->page);
		if (!gtk_widget_get_visible(page)) // a package that was removed
			continue;
		g_autofree char *text = g_strjoin(" ", page_title(page), page_at(i)->keywords, NULL);
		if (has_words(words, text) && n++ < MAX_RESULTS)
			add_result(page, NULL, page_title(page), NULL);
	}
	for (int pass = 0; pass < 2; pass++)
		for (guint i = 0; entries && i < entries->len && n < MAX_RESULTS; i++) {
			Entry *e = g_ptr_array_index(entries, i);
			GtkWidget *page = page_of(e->row);
			if (!page)
				continue;
			const char *section = section_of(e->row);
			gboolean by_title = has_words(words, e->title);
			if (by_title != (pass == 0))
				continue;
			if (!by_title) {
				g_autofree char *text = g_strjoin(" ", e->title, e->subtitle ? e->subtitle : "", section ? section : "",
					page_title(page), NULL);
				if (!has_words(words, text))
					continue;
			}
			g_autofree char *where = section && strcmp(section, page_title(page))
				? g_strdup_printf("%s › %s", page_title(page), section)
				: g_strdup(page_title(page));
			add_result(page, e->row, e->title, where);
			n++;
		}
	gtk_widget_set_visible(sb.none, n == 0);
	gtk_stack_set_visible_child_name(GTK_STACK(sb.lists), "results");
}

static void on_search_enter(GtkSearchEntry *entry, gpointer _) {
	on_search(entry, NULL); // "search-changed" comes a moment after the typing
	GtkWidget *first = gtk_widget_get_first_child(sb.results);
	if (first) {
		gtk_list_box_select_row(GTK_LIST_BOX(sb.results), GTK_LIST_BOX_ROW(first));
		go_to(GTK_LIST_BOX_ROW(first));
	}
}

static void on_search_stop(GtkSearchEntry *entry, gpointer _) {
	gtk_editable_set_text(GTK_EDITABLE(entry), "");
	on_search(entry, NULL);
	gtk_widget_grab_focus(sb.nav);
}

static void on_result(GtkListBox *list, GtkListBoxRow *row, gpointer _) {
	go_to(row);
}

static gboolean on_find_key(GtkWidget *w, GVariant *args, gpointer _) {
	gtk_widget_grab_focus(sb.entry);
	return TRUE;
}

// ---- the pages ------------------------------------------------------------------------------

static void on_nav(GtkListBox *list, GtkListBoxRow *row, gpointer _) {
	if (row)
		gtk_stack_set_visible_child_name(sb.stack, page_at(gtk_list_box_row_get_index(row))->page);
}

// The stack went to another page by itself (search, LNOME_SETTINGS_PAGE).
static void on_stack_page(GObject *stack, GParamSpec *ps, gpointer _) {
	const char *name = gtk_stack_get_visible_child_name(sb.stack);
	for (guint i = 0; name && i < sb.pages->len; i++)
		if (!strcmp(page_at(i)->page, name)) {
			GtkListBoxRow *row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(sb.nav), (int)i);
			if (row != gtk_list_box_get_selected_row(GTK_LIST_BOX(sb.nav)))
				gtk_list_box_select_row(GTK_LIST_BOX(sb.nav), row);
		}
}

static void nav_header(GtkListBoxRow *row, GtkListBoxRow *before, gpointer _) {
	const SidebarPage *p = page_at(gtk_list_box_row_get_index(row));
	if (before && !strcmp(page_at(gtk_list_box_row_get_index(before))->category, p->category)) {
		gtk_list_box_row_set_header(row, NULL);
	} else if (!gtk_list_box_row_get_header(row)) {
		GtkWidget *h = gtk_label_new(p->category);
		gtk_label_set_xalign(GTK_LABEL(h), 0);
		gtk_widget_add_css_class(h, "lnome-category");
		gtk_list_box_row_set_header(row, h);
	}
}

static GtkWidget *scrolled(GtkWidget *child) {
	GtkWidget *s = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(s), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(s), child);
	gtk_widget_set_vexpand(s, TRUE);
	return s;
}

static GtkWidget *nav_row(const SidebarPage *p) {
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_box_append(GTK_BOX(h), gtk_image_new_from_icon_name(p->icon));
	gtk_box_append(GTK_BOX(h), gtk_label_new(page_title(gtk_stack_get_child_by_name(sb.stack, p->page))));
	return h;
}

void sidebar_add(const SidebarPage *page) {
	guint at = sb.pages->len;
	for (guint i = 0; i < sb.pages->len; i++)
		if (!strcmp(page_at(i)->category, page->category))
			at = i + 1;
	g_array_insert_val(sb.pages, at, *page);
	gtk_list_box_insert(GTK_LIST_BOX(sb.nav), nav_row(page), (int)at);
	gtk_list_box_invalidate_headers(GTK_LIST_BOX(sb.nav));
}

void sidebar_show(const char *page, gboolean show) {
	for (guint i = 0; i < sb.pages->len; i++)
		if (!strcmp(page_at(i)->page, page))
			gtk_widget_set_visible(GTK_WIDGET(gtk_list_box_get_row_at_index(GTK_LIST_BOX(sb.nav), (int)i)), show);
	gtk_list_box_invalidate_headers(GTK_LIST_BOX(sb.nav));
}

GtkWidget *sidebar_new(GtkWindow *window, GtkStack *stack, const SidebarPage *pages, size_t n) {
	sb.stack = stack;
	sb.pages = g_array_new(FALSE, FALSE, sizeof(SidebarPage));
	g_array_append_vals(sb.pages, pages, n);

	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(box, "sidebar");
	gtk_widget_add_css_class(box, "lnome-sidebar");
	gtk_widget_set_size_request(box, 230, -1);

	sb.entry = gtk_search_entry_new();
	g_object_set(sb.entry, "placeholder-text", "Search settings", NULL);
	gtk_search_entry_set_key_capture_widget(GTK_SEARCH_ENTRY(sb.entry), GTK_WIDGET(window));
	g_signal_connect(sb.entry, "search-changed", G_CALLBACK(on_search), NULL);
	g_signal_connect(sb.entry, "activate", G_CALLBACK(on_search_enter), NULL);
	g_signal_connect(sb.entry, "stop-search", G_CALLBACK(on_search_stop), NULL);
	gtk_box_append(GTK_BOX(box), sb.entry);

	sb.nav = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(sb.nav), GTK_SELECTION_BROWSE);
	gtk_widget_add_css_class(sb.nav, "navigation-sidebar");
	for (size_t i = 0; i < n; i++)
		gtk_list_box_append(GTK_LIST_BOX(sb.nav), nav_row(&pages[i]));
	gtk_list_box_set_header_func(GTK_LIST_BOX(sb.nav), nav_header, NULL, NULL);
	g_signal_connect(sb.nav, "row-selected", G_CALLBACK(on_nav), NULL);
	g_signal_connect(stack, "notify::visible-child-name", G_CALLBACK(on_stack_page), NULL);

	sb.results = gtk_list_box_new();
	gtk_widget_add_css_class(sb.results, "navigation-sidebar");
	g_signal_connect(sb.results, "row-activated", G_CALLBACK(on_result), NULL);
	sb.none = gtk_label_new("Nothing found");
	gtk_widget_add_css_class(sb.none, "dim-label");
	gtk_widget_set_margin_top(sb.none, 24);
	GtkWidget *found = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(found), sb.none);
	gtk_box_append(GTK_BOX(found), sb.results);

	sb.lists = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(sb.lists), scrolled(sb.nav), "pages");
	gtk_stack_add_named(GTK_STACK(sb.lists), scrolled(found), "results");
	gtk_box_append(GTK_BOX(box), sb.lists);

	GtkEventController *keys = gtk_shortcut_controller_new();
	gtk_shortcut_controller_set_scope(GTK_SHORTCUT_CONTROLLER(keys), GTK_SHORTCUT_SCOPE_GLOBAL);
	gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys),
		gtk_shortcut_new(gtk_shortcut_trigger_parse_string("<Control>f"),
			gtk_callback_action_new(on_find_key, NULL, NULL)));
	gtk_widget_add_controller(box, keys);
	return box;
}
