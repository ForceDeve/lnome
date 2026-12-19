// lnome-settings: the sidebar. Pages in groups (and groups in groups) that fold; typing in the search box (or just
// typing) lists the matching pages and settings instead, and picking one goes to it.
#include "ui.h"

#include <string.h>

#define MAX_RESULTS 40

typedef struct {
	GtkWidget *row;
	char *title, *subtitle;
	guint nth;       // which one it is
	GtkWidget *page; // while searching
} Entry;

static GPtrArray *entries; // Entry*, every make_row row; they live as long as the app

// A row of the list: a group or a page.
typedef struct Node Node;
struct Node {
	Node *parent;     // the group it's in; NULL: at the top
	char *path;       // groups: "System" or "System/Time & Language"
	SidebarPage page; // pages
	gboolean open;    // groups
	gboolean gone;    // pages: hidden by sidebar_show
	GtkWidget *row, *arrow;
};

static struct {
	GtkStack *stack;
	GPtrArray *nodes; // Node*, in the order of the rows of `nav`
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
	static guint n;
	e->nth = n++;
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

static Node *node_at(guint i) {
	return g_ptr_array_index(sb.nodes, i);
}

static gboolean is_in(const Node *n, const Node *group) {
	for (n = n->parent; n; n = n->parent)
		if (n == group)
			return TRUE;
	return FALSE;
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

static int by_page(gconstpointer a, gconstpointer b, gpointer _) {
	const Entry *x = *(Entry *const *)a, *y = *(Entry *const *)b;
	if (x->page == y->page)
		return x->nth < y->nth ? -1 : 1;
	for (GtkWidget *w = x->page; w; w = gtk_widget_get_next_sibling(w))
		if (w == y->page)
			return -1;
	return 1;
}

static void search_again(void);
static void on_search_enter(GtkSearchEntry *entry, gpointer _);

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
	gboolean all = pages_make_all(search_again); // it looks through their rows; until then, through those that are there
	g_auto(GStrv) words = g_strsplit_set(query, " ", -1);

	int n = 0;
	// Pages, then settings whose name matches, then ones where the rest does.
	for (guint i = 0; i < sb.nodes->len; i++) {
		const Node *node = node_at(i);
		if (node->path)
			continue;
		GtkWidget *page = gtk_stack_get_child_by_name(sb.stack, node->page.page);
		if (!gtk_widget_get_visible(page)) // a package that was removed
			continue;
		g_autofree char *text = g_strjoin(" ", page_title(page), node->page.keywords, NULL);
		if (has_words(words, text) && n++ < MAX_RESULTS)
			add_result(page, NULL, page_title(page), NULL);
	}
	// In the order of the pages, whichever was made first.
	g_autoptr(GPtrArray) found = g_ptr_array_new();
	for (guint i = 0; entries && i < entries->len; i++) {
		Entry *e = g_ptr_array_index(entries, i);
		if ((e->page = page_of(e->row)))
			g_ptr_array_add(found, e);
	}
	g_ptr_array_sort_with_data(found, by_page, NULL);
	for (int pass = 0; pass < 2; pass++)
		for (guint i = 0; i < found->len && n < MAX_RESULTS; i++) {
			Entry *e = g_ptr_array_index(found, i);
			GtkWidget *page = e->page;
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
	gtk_widget_set_visible(sb.none, n == 0 && all);
	gtk_stack_set_visible_child_name(GTK_STACK(sb.lists), "results");
}

static gboolean entered; // Enter came before every page was there to be searched

static void search_again(void) {
	if (!*gtk_editable_get_text(GTK_EDITABLE(sb.entry)))
		return;
	if (entered)
		on_search_enter(GTK_SEARCH_ENTRY(sb.entry), NULL);
	else
		on_search(GTK_SEARCH_ENTRY(sb.entry), NULL);
}

static void on_search_enter(GtkSearchEntry *entry, gpointer _) {
	on_search(entry, NULL); // "search-changed" comes a moment after the typing
	entered = !pages_make_all(search_again);
	if (entered)
		return;
	GtkWidget *first = gtk_widget_get_first_child(sb.results);
	if (first) {
		gtk_list_box_select_row(GTK_LIST_BOX(sb.results), GTK_LIST_BOX_ROW(first));
		go_to(GTK_LIST_BOX_ROW(first));
	}
}

static void on_search_stop(GtkSearchEntry *entry, gpointer _) {
	entered = FALSE;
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

// Which groups are open is remembered here, one a line.
static char *state_file(void) {
	return g_build_filename(g_get_user_state_dir(), "lnome", "settings-sidebar", NULL);
}

static void save_open(void) {
	g_autoptr(GString) text = g_string_new(NULL);
	for (guint i = 0; i < sb.nodes->len; i++)
		if (node_at(i)->path && node_at(i)->open)
			g_string_append_printf(text, "%s\n", node_at(i)->path);
	g_autofree char *file = state_file(), *dir = g_path_get_dirname(file);
	g_mkdir_with_parents(dir, 0700);
	g_autoptr(GError) err = NULL;
	if (!g_file_set_contents(file, text->str, -1, &err))
		g_warning("sidebar: %s", err->message);
}

static void load_open(void) {
	g_autofree char *file = state_file(), *text = NULL;
	if (!g_file_get_contents(file, &text, NULL, NULL))
		return;
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	for (guint i = 0; i < sb.nodes->len; i++)
		if (node_at(i)->path)
			node_at(i)->open = g_strv_contains((const char *const *)lines, node_at(i)->path);
}

static Node *page_node(const char *page) {
	for (guint i = 0; page && i < sb.nodes->len; i++)
		if (!node_at(i)->path && !strcmp(node_at(i)->page.page, page))
			return node_at(i);
	return NULL;
}

// Shows the rows whose groups are all open; a group without pages isn't there at all.
static void update_rows(void) {
	const Node *here = page_node(gtk_stack_get_visible_child_name(sb.stack));
	for (guint i = 0; i < sb.nodes->len; i++) {
		Node *n = node_at(i);
		gboolean show = !n->gone;
		if (n->path) {
			show = FALSE;
			for (guint k = 0; k < sb.nodes->len; k++)
				show |= !node_at(k)->path && !node_at(k)->gone && is_in(node_at(k), n);
			gtk_image_set_from_icon_name(GTK_IMAGE(n->arrow), n->open ? "pan-down-symbolic" : "pan-end-symbolic");
			gtk_accessible_update_state(GTK_ACCESSIBLE(n->row), GTK_ACCESSIBLE_STATE_EXPANDED, n->open, -1);
			// Folded over the page that's showing: marked, or nothing in the list would be.
			if (!n->open && here && is_in(here, n))
				gtk_widget_add_css_class(n->row, "lnome-here");
			else
				gtk_widget_remove_css_class(n->row, "lnome-here");
		}
		for (const Node *g = n->parent; g; g = g->parent)
			show &= g->open;
		gtk_widget_set_visible(n->row, show);
	}
}

static gboolean reveal_selected(gpointer _) {
	GtkListBoxRow *row = gtk_list_box_get_selected_row(GTK_LIST_BOX(sb.nav));
	GtkWidget *scroll = gtk_widget_get_ancestor(sb.nav, GTK_TYPE_SCROLLED_WINDOW);
	double y;
	if (!row || !gtk_widget_get_mapped(GTK_WIDGET(row)) ||
			!gtk_widget_translate_coordinates(GTK_WIDGET(row), scroll, 0, 0, NULL, &y))
		return G_SOURCE_REMOVE;
	GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
	double below = y + gtk_widget_get_height(GTK_WIDGET(row)) - gtk_adjustment_get_page_size(adj);
	if (y < 0)
		gtk_adjustment_set_value(adj, gtk_adjustment_get_value(adj) + y - 12);
	else if (below > 0)
		gtk_adjustment_set_value(adj, gtk_adjustment_get_value(adj) + below + 12);
	return G_SOURCE_REMOVE;
}

static void reveal_soon(GtkWidget *w, gpointer _) { // once the rows have been laid out
	g_timeout_add(100, reveal_selected, NULL);
}

static void fold(Node *group, gboolean open) {
	if (group->open == open)
		return;
	group->open = open;
	update_rows();
	save_open();
}

static void on_nav(GtkListBox *list, GtkListBoxRow *row, gpointer _) {
	if (row)
		gtk_stack_set_visible_child_name(sb.stack, node_at(gtk_list_box_row_get_index(row))->page.page);
}

static void on_nav_activated(GtkListBox *list, GtkListBoxRow *row, gpointer _) {
	Node *n = node_at(gtk_list_box_row_get_index(row));
	if (n->path)
		fold(n, !n->open);
}

// Left and Right fold and unfold; Left on a page goes to its group.
static gboolean on_nav_key(GtkEventControllerKey *c, guint key, guint code, GdkModifierType mods, gpointer _) {
	GtkWidget *f = gtk_root_get_focus(gtk_widget_get_root(sb.nav));
	GtkWidget *row = f ? gtk_widget_get_ancestor(f, GTK_TYPE_LIST_BOX_ROW) : NULL;
	if (!row || (key != GDK_KEY_Left && key != GDK_KEY_Right))
		return FALSE;
	Node *n = node_at(gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(row)));
	if (n->path && n->open != (key == GDK_KEY_Right))
		fold(n, !n->open);
	else if (key == GDK_KEY_Left && n->parent)
		gtk_widget_grab_focus(n->parent->row);
	return TRUE;
}

// The stack went to another page, maybe by itself (search, --page): its groups open.
static void on_stack_page(GObject *stack, GParamSpec *ps, gpointer _) {
	Node *n = page_node(gtk_stack_get_visible_child_name(sb.stack));
	if (!n)
		return;
	for (Node *g = n->parent; g; g = g->parent)
		g->open = TRUE;
	update_rows();
	GtkListBoxRow *row = GTK_LIST_BOX_ROW(n->row);
	if (row != gtk_list_box_get_selected_row(GTK_LIST_BOX(sb.nav)))
		gtk_list_box_select_row(GTK_LIST_BOX(sb.nav), row);
	reveal_soon(NULL, NULL);
}

static GtkWidget *nav_row(Node *n) {
	int depth = 0;
	for (const Node *g = n->parent; g; g = g->parent)
		depth++;
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_set_margin_start(h, depth * 12);
	const char *slash = n->path ? strrchr(n->path, '/') : NULL;
	GtkWidget *label = gtk_label_new(slash ? slash + 1 : n->path ? n->path
		: page_title(gtk_stack_get_child_by_name(sb.stack, n->page.page)));
	gtk_label_set_xalign(GTK_LABEL(label), 0);
	gtk_widget_set_hexpand(label, TRUE);
	if (!n->path)
		gtk_box_append(GTK_BOX(h), gtk_image_new_from_icon_name(n->page.icon));
	gtk_box_append(GTK_BOX(h), label);
	GtkWidget *row = gtk_list_box_row_new();
	if (n->path) {
		n->arrow = gtk_image_new();
		gtk_box_append(GTK_BOX(h), n->arrow);
		gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(row), FALSE);
		gtk_widget_add_css_class(row, depth ? "lnome-subgroup" : "lnome-group");
	}
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), h);
	return row;
}

// Goes in after what's already in its group.
static void insert(Node *n) {
	guint at = n->parent ? 0 : sb.nodes->len;
	for (guint i = 0; n->parent && i < sb.nodes->len; i++)
		if (node_at(i) == n->parent || is_in(node_at(i), n->parent))
			at = i + 1;
	n->row = nav_row(n);
	g_ptr_array_insert(sb.nodes, (int)at, n);
	gtk_list_box_insert(GTK_LIST_BOX(sb.nav), n->row, (int)at);
}

static Node *group_node(const char *path) {
	for (guint i = 0; i < sb.nodes->len; i++)
		if (node_at(i)->path && !strcmp(node_at(i)->path, path))
			return node_at(i);
	Node *n = g_new0(Node, 1);
	const char *slash = strrchr(path, '/');
	if (slash) {
		g_autofree char *outer = g_strndup(path, slash - path);
		n->parent = group_node(outer);
	}
	n->path = g_strdup(path);
	insert(n);
	return n;
}

static void add(const SidebarPage *page) {
	Node *n = g_new0(Node, 1);
	n->page = *page;
	n->parent = group_node(page->category);
	insert(n);
}

void sidebar_add(const SidebarPage *page) {
	add(page);
	update_rows();
}

void sidebar_show(const char *page, gboolean show) {
	Node *n = page_node(page);
	if (n)
		n->gone = !show;
	update_rows();
}

static GtkWidget *scrolled(GtkWidget *child) {
	GtkWidget *s = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(s), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(s), child);
	gtk_widget_set_vexpand(s, TRUE);
	return s;
}

void sidebar_set_window(GtkWindow *window) {
	gtk_search_entry_set_key_capture_widget(GTK_SEARCH_ENTRY(sb.entry), GTK_WIDGET(window));
}

GtkWidget *sidebar_new(GtkWindow *window, GtkStack *stack, const SidebarPage *pages, size_t n) {
	sb.stack = stack;
	sb.nodes = g_ptr_array_new();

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
		add(&pages[i]);
	load_open();
	GtkEventController *arrows = gtk_event_controller_key_new();
	g_signal_connect(arrows, "key-pressed", G_CALLBACK(on_nav_key), NULL);
	gtk_widget_add_controller(sb.nav, arrows);
	g_signal_connect(sb.nav, "row-activated", G_CALLBACK(on_nav_activated), NULL);
	g_signal_connect(sb.nav, "map", G_CALLBACK(reveal_soon), NULL);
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
	on_stack_page(NULL, NULL, NULL); // the page it starts on
	return box;
}
