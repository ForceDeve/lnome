// lnome-settings: the Keyboard page: the list of layouts, over its rows of the options table.
// The layouts are [keyboard] layouts in settings.ini, like "ro,us,gb+pl" (layout, or
// layout+variant); settings.c turns them into niri's. Their names come from xkeyboard-config.
#include "ui.h"

#include <string.h>

#define RULES "/usr/share/X11/xkb/rules/evdev.xml"
#define MAX_LAYOUTS 4 // xkb's limit

typedef struct {
	char *id, *name;
} Layout;

static struct {
	GPtrArray *known; // Layout*, sorted by name; read when first needed
	GtkWidget *list, *add, *note;
	GtkWidget *picker, *picker_list, *search;
} k;

static void fill(void);

// ---- the layouts there are ------------------------------------------------------------------

typedef struct {
	GPtrArray *out;
	GString *text;
	char *layout;
	gboolean variant; // inside a <variant>
} Parse;

static gboolean in_config_item(GMarkupParseContext *c) {
	const GSList *stack = g_markup_parse_context_get_element_stack(c);
	return stack && stack->next && !strcmp(stack->next->data, "configItem");
}

static void add_known(GPtrArray *out, char *id) {
	Layout *l = g_new0(Layout, 1);
	l->id = id;
	g_ptr_array_add(out, l);
}

static void on_start(GMarkupParseContext *c, const char *el, const char **names, const char **values, gpointer data, GError **err) {
	Parse *p = data;
	if (!strcmp(el, "variant"))
		p->variant = TRUE;
	else if (!strcmp(el, "layout"))
		g_clear_pointer(&p->layout, g_free);
	g_string_truncate(p->text, 0);
}

static void on_end(GMarkupParseContext *c, const char *el, gpointer data, GError **err) {
	Parse *p = data;
	const GSList *stack = g_markup_parse_context_get_element_stack(c);
	gboolean here = in_config_item(c) && stack->next->next &&
		(!strcmp(stack->next->next->data, "layout") || !strcmp(stack->next->next->data, "variant"));
	if (!strcmp(el, "variant")) {
		p->variant = FALSE;
	} else if (here && !strcmp(el, "name")) {
		if (!p->variant) {
			g_free(p->layout);
			p->layout = g_strdup(p->text->str);
			add_known(p->out, g_strdup(p->layout));
		} else if (p->layout) {
			add_known(p->out, g_strdup_printf("%s+%s", p->layout, p->text->str));
		}
	} else if (here && !strcmp(el, "description") && p->out->len) {
		Layout *l = g_ptr_array_index(p->out, p->out->len - 1);
		if (!l->name)
			l->name = g_strdup(p->text->str);
	}
}

static void on_text(GMarkupParseContext *c, const char *text, gsize n, gpointer data, GError **err) {
	g_string_append_len(((Parse *)data)->text, text, n);
}

static int by_name(gconstpointer a, gconstpointer b) {
	const Layout *x = *(Layout *const *)a, *y = *(Layout *const *)b;
	return g_utf8_collate(x->name ? x->name : x->id, y->name ? y->name : y->id);
}

static GPtrArray *known(void) {
	if (k.known)
		return k.known;
	k.known = g_ptr_array_new();
	g_autofree char *xml = NULL;
	gsize n;
	if (g_file_get_contents(RULES, &xml, &n, NULL)) {
		Parse p = {.out = k.known, .text = g_string_new(NULL)};
		const GMarkupParser cb = {.start_element = on_start, .end_element = on_end, .text = on_text};
		g_autoptr(GMarkupParseContext) c = g_markup_parse_context_new(&cb, 0, &p, NULL);
		g_autoptr(GError) err = NULL;
		if (!g_markup_parse_context_parse(c, xml, n, &err))
			g_warning("keyboard: %s: %s", RULES, err->message);
		g_string_free(p.text, TRUE);
		g_free(p.layout);
	}
	g_ptr_array_sort(k.known, by_name);
	return k.known;
}

static const char *name_of(const char *id) {
	GPtrArray *all = known();
	for (guint i = 0; i < all->len; i++) {
		Layout *l = g_ptr_array_index(all, i);
		if (!strcmp(l->id, id))
			return l->name ? l->name : id;
	}
	return id;
}

// ---- the layouts in use ---------------------------------------------------------------------

static GStrv in_use(void) {
	g_autofree char *v = ui_get("keyboard", "layouts");
	return v && *v ? g_strsplit(v, ",", -1) : g_new0(char *, 1);
}

static void store(GStrv list) {
	g_autofree char *v = g_strjoinv(",", list);
	ui_set("keyboard", "layouts", v);
	fill();
}

static void on_up(GtkButton *b, gpointer pos) {
	guint i = GPOINTER_TO_UINT(pos);
	g_auto(GStrv) list = in_use();
	if (i < 1 || i >= g_strv_length(list))
		return;
	char *x = list[i];
	list[i] = list[i - 1];
	list[i - 1] = x;
	store(list);
}

static void on_remove(GtkButton *b, gpointer pos) {
	guint i = GPOINTER_TO_UINT(pos);
	g_auto(GStrv) list = in_use();
	guint n = g_strv_length(list);
	if (n < 2 || i >= n)
		return;
	g_free(list[i]);
	memmove(list + i, list + i + 1, (n - i) * sizeof *list);
	store(list);
}

static void fill(void) {
	GtkWidget *c;
	while ((c = gtk_widget_get_first_child(k.list)))
		gtk_list_box_remove(GTK_LIST_BOX(k.list), c);
	g_auto(GStrv) list = in_use();
	guint n = g_strv_length(list);
	for (guint i = 0; i < n; i++) {
		LiveRow r = live_row("input-keyboard-symbolic");
		live_row_text(&r, name_of(list[i]), i == 0 && n > 1 ? "The one you start with" : NULL);
		GtkWidget *up = live_row_add(&r, gtk_button_new_from_icon_name("go-up-symbolic"));
		gtk_widget_add_css_class(up, "flat");
		gtk_widget_set_tooltip_text(up, "Move up");
		gtk_widget_set_sensitive(up, i > 0);
		gtk_widget_set_visible(up, n > 1);
		g_signal_connect(up, "clicked", G_CALLBACK(on_up), GUINT_TO_POINTER(i));
		GtkWidget *del = live_row_add(&r, gtk_button_new_from_icon_name("user-trash-symbolic"));
		gtk_widget_add_css_class(del, "flat");
		gtk_widget_set_tooltip_text(del, "Remove");
		gtk_widget_set_sensitive(del, n > 1);
		g_signal_connect(del, "clicked", G_CALLBACK(on_remove), GUINT_TO_POINTER(i));
		gtk_list_box_append(GTK_LIST_BOX(k.list), r.row);
	}
	gtk_widget_set_visible(k.list, n > 0);
	gtk_widget_set_sensitive(k.add, n < MAX_LAYOUTS);
	gtk_label_set_text(GTK_LABEL(k.note), n == 0 ? "Using the system's layout." : n >= MAX_LAYOUTS ? "Four is the most there can be."
		: n > 1 ? "Super+Space switches between them; so does the pill in the top bar." : "");
	gtk_widget_set_visible(k.note, n != 1);
}

// ---- adding one -----------------------------------------------------------------------------

static gboolean matches(GtkListBoxRow *row, gpointer _) {
	g_autofree char *want = g_utf8_casefold(gtk_editable_get_text(GTK_EDITABLE(k.search)), -1);
	g_auto(GStrv) words = g_strsplit(want, " ", -1);
	const char *text = g_object_get_data(G_OBJECT(row), "text");
	for (char **w = words; *w; w++)
		if (!strstr(text, *w))
			return FALSE;
	return TRUE;
}

static void on_search(GtkEditable *e, gpointer _) {
	gtk_list_box_invalidate_filter(GTK_LIST_BOX(k.picker_list));
}

static void on_pick(GtkListBox *box, GtkListBoxRow *row, gpointer _) {
	const char *id = g_object_get_data(G_OBJECT(row), "id");
	g_auto(GStrv) list = in_use();
	guint n = g_strv_length(list);
	if (n < MAX_LAYOUTS && !g_strv_contains((const char *const *)list, id)) {
		list = g_renew(char *, list, n + 2);
		list[n] = g_strdup(id);
		list[n + 1] = NULL;
		store(list);
	}
	gtk_window_destroy(GTK_WINDOW(k.picker));
}

// Enter in the search box: the first one it shows.
static void on_search_enter(GtkWidget *e, gpointer _) {
	for (GtkWidget *c = gtk_widget_get_first_child(k.picker_list); c; c = gtk_widget_get_next_sibling(c))
		if (matches(GTK_LIST_BOX_ROW(c), NULL)) {
			on_pick(NULL, GTK_LIST_BOX_ROW(c), NULL);
			return;
		}
}

static void on_add(GtkButton *b, gpointer _) {
	g_auto(GStrv) list = in_use();
	Dialog d = dialog_new("Add a Layout", NULL);
	k.picker = d.window;
	k.search = gtk_search_entry_new();
	g_object_set(k.search, "placeholder-text", "Language or country", NULL);
	gtk_box_append(GTK_BOX(d.column), k.search);
	GtkWidget *sw = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_widget_set_size_request(sw, -1, 380);
	k.picker_list = new_list();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sw), k.picker_list);
	gtk_box_append(GTK_BOX(d.column), sw);
	GPtrArray *all = known();
	for (guint i = 0; i < all->len; i++) {
		Layout *l = g_ptr_array_index(all, i);
		if (!l->name || g_strv_contains((const char *const *)list, l->id))
			continue;
		GtkWidget *row = gtk_list_box_row_new();
		GtkWidget *label = gtk_label_new(l->name);
		gtk_label_set_xalign(GTK_LABEL(label), 0);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), label);
		g_autofree char *text = g_strdup_printf("%s %s", l->name, l->id);
		g_object_set_data_full(G_OBJECT(row), "text", g_utf8_casefold(text, -1), g_free);
		g_object_set_data(G_OBJECT(row), "id", l->id);
		gtk_list_box_append(GTK_LIST_BOX(k.picker_list), row);
	}
	GtkWidget *none = gtk_label_new("Nothing found");
	gtk_widget_set_margin_top(none, 16);
	gtk_list_box_set_placeholder(GTK_LIST_BOX(k.picker_list), none);
	gtk_list_box_set_filter_func(GTK_LIST_BOX(k.picker_list), matches, NULL, NULL);
	g_signal_connect(k.search, "search-changed", G_CALLBACK(on_search), NULL);
	g_signal_connect(k.search, "activate", G_CALLBACK(on_search_enter), NULL);
	g_signal_connect(k.picker_list, "row-activated", G_CALLBACK(on_pick), NULL);
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	gtk_window_set_focus(GTK_WINDOW(d.window), k.search);
	gtk_window_present(GTK_WINDOW(d.window));
}

static void on_shortcuts(GtkButton *b, gpointer _) {
	const char *argv[] = {"niri", "msg", "action", "show-hotkey-overlay", NULL};
	spawn_detached(argv);
}

void keyboard_show(void) {
	if (k.list)
		fill();
}

GtkWidget *keyboard_page(void) {
	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);
	add_heading(column, "Layouts");
	k.list = new_list();
	gtk_box_append(GTK_BOX(column), k.list);
	k.note = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(k.note), 0);
	gtk_label_set_wrap(GTK_LABEL(k.note), TRUE);
	gtk_widget_add_css_class(k.note, "subtitle");
	gtk_widget_set_margin_top(k.note, 8);
	gtk_widget_set_margin_start(k.note, 4);
	gtk_box_append(GTK_BOX(column), k.note);
	k.add = gtk_button_new_with_label("Add a Layout…");
	gtk_widget_set_halign(k.add, GTK_ALIGN_START);
	gtk_widget_set_margin_top(k.add, 10);
	g_signal_connect(k.add, "clicked", G_CALLBACK(on_add), NULL);
	gtk_box_append(GTK_BOX(column), k.add);

	options_into(column, "keyboard");

	add_heading(column, "Try it");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	GtkWidget *entry = gtk_entry_new();
	gtk_widget_set_size_request(entry, 240, -1);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Type here", NULL, entry));
	GtkWidget *show = gtk_button_new_with_label("Show");
	g_signal_connect(show, "clicked", G_CALLBACK(on_shortcuts), NULL);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Keyboard shortcuts", "The important ones, on top of the screen", show));
	fill();
	return scroll;
}
