// Windows in lnome's theme: the file chooser gets the whole-app colours, questions the dialog card
// that lnome-dialogs uses (lnome-common/dialog-style.h).
#include "portal.h"
#include "../lnome-common/dialog-style.h"

#include <gdk/wayland/gdkwayland.h>
#include <string.h>

// What the theme's whole-app CSS leaves grey in GTK's file chooser.
static const char CHOOSER_CSS[] =
	"filechooser, filechooser stack, filechooser box, filechooser paned, filechooser actionbar > revealer > box"
	" { background-color: transparent; }"
	"filechooser placessidebar, filechooser placessidebar list { background-color: @lnome_panel; color: @lnome_fg; }"
	"filechooser treeview.view { background-color: transparent; color: @lnome_fg; }"
	"filechooser treeview.view:selected { background-color: alpha(@lnome_accent, 0.35); color: @lnome_fg; }"
	"filechooser treeview.view header button, filechooser columnview header button"
	" { background: transparent; border: none; border-radius: 0; color: alpha(@lnome_fg, 0.6); }"
	"filechooser paned > separator { background: @lnome_panel; }"
	"filechooser actionbar > revealer > box { border-color: alpha(@lnome_fg, 0.12); }";

static gboolean tried;

gboolean ui_started(void) {
	return tried;
}

// GTK starts with the first window: what runs at login (Settings) doesn't need it.
gboolean ui_ready(void) {
	static gboolean ok;
	static GtkCssProvider *css;
	if (!tried) {
		tried = TRUE;
		ok = gtk_init_check();
	}
	if (!ok) {
		g_warning("no display");
		return FALSE;
	}
	if (!css) {
		css = gtk_css_provider_new();
		gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
			LNOME_CSS_PRIORITY);
		lnome_theme_pin_gtk();
	}
	// Read again for every window, so a theme change shows.
	LnomeTheme t;
	lnome_theme_load_current(&t);
	g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", t.dark, NULL);
	g_autofree char *colours = lnome_theme_gtk_css(&t);
	g_autofree char *all = g_strconcat(colours, CHOOSER_CSS, LNOME_DIALOG_CSS, NULL);
	gtk_css_provider_load_from_data(css, all, -1);
	lnome_theme_clear(&t);
	return TRUE;
}

void ui_present(Request *r, GtkWidget *window, const char *parent, const char *app_id) {
	r->window = GTK_WINDOW(window);
	// GDK takes the program's name as the app id when it creates the window on the compositor;
	// niri looks at it for config.kdl's window rules.
	g_set_prgname(app_id);
	gtk_widget_realize(window);
	GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(window));
	if (GDK_IS_WAYLAND_TOPLEVEL(s)) {
		if (g_str_has_prefix(parent, "wayland:") && parent[8])
			gdk_wayland_toplevel_set_transient_for_exported(GDK_TOPLEVEL(s), parent + 8);
	}
	gtk_window_present(GTK_WINDOW(window));
}

GDesktopAppInfo *ui_app_info(const char *app_id) {
	if (!app_id || !*app_id)
		return NULL;
	if (g_str_has_suffix(app_id, ".desktop"))
		return g_desktop_app_info_new(app_id);
	g_autofree char *file = g_strconcat(app_id, ".desktop", NULL);
	return g_desktop_app_info_new(file);
}

char *ui_app_name(const char *app_id) {
	if (*app_id) {
		g_autoptr(GDesktopAppInfo) info = ui_app_info(app_id);
		return g_strdup(info ? g_app_info_get_display_name(G_APP_INFO(info)) : app_id);
	}
	return g_strdup("An app");
}

// ---- questions ----------------------------------------------------------------------------------

typedef struct {
	void (*done)(Request *r, gboolean granted);
	GVariant *choices;  // a(ssa(ss)s)
	GPtrArray *widgets; // one per choice: a check button or a drop-down
	GVariant *picked;   // a(ss), kept after the window is gone
} Question;

static void question_free(gpointer p) {
	Question *q = p;
	g_clear_pointer(&q->choices, g_variant_unref);
	g_clear_pointer(&q->picked, g_variant_unref);
	g_ptr_array_unref(q->widgets);
	g_free(q);
}

static GVariant *read_choices(Question *q) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a(ss)"));
	for (guint i = 0; i < q->widgets->len; i++) {
		GtkWidget *w = g_ptr_array_index(q->widgets, i);
		const char *id;
		g_autoptr(GVariant) options = NULL;
		g_variant_get_child(q->choices, i, "(&s&s@a(ss)&s)", &id, NULL, &options, NULL);
		const char *value = "false";
		if (GTK_IS_DROP_DOWN(w)) {
			guint n = gtk_drop_down_get_selected(GTK_DROP_DOWN(w));
			if (n < g_variant_n_children(options))
				g_variant_get_child(options, n, "(&s&s)", &value, NULL);
		} else if (gtk_check_button_get_active(GTK_CHECK_BUTTON(w))) {
			value = "true";
		}
		g_variant_builder_add(&b, "(ss)", id, value);
	}
	return g_variant_ref_sink(g_variant_builder_end(&b));
}

GVariant *ui_ask_choices(Request *r) {
	Question *q = r->data;
	return q->picked;
}

static void question_answer(Request *r, gboolean granted) {
	Question *q = r->data;
	if (!q->done)
		return;
	void (*done)(Request *, gboolean) = g_steal_pointer(&q->done);
	q->picked = read_choices(q);
	request_ref(r);
	g_clear_pointer(&r->window, gtk_window_destroy);
	done(r, granted);
	request_unref(r);
}

static void on_grant(GtkButton *b, gpointer r) {
	question_answer(r, TRUE);
}

static void on_deny(GtkButton *b, gpointer r) {
	question_answer(r, FALSE);
}

static gboolean on_question_close(GtkWindow *w, gpointer r) {
	question_answer(r, FALSE);
	return TRUE;
}

static gboolean on_question_key(GtkEventControllerKey *c, guint key, guint code, GdkModifierType mods, gpointer r) {
	if (key != GDK_KEY_Escape)
		return FALSE;
	question_answer(r, FALSE);
	return TRUE;
}

static GtkWidget *add_label(GtkWidget *box, const char *text, const char *class) {
	if (!text || !*text)
		return NULL;
	GtkWidget *l = gtk_label_new(text);
	gtk_widget_add_css_class(l, class);
	gtk_label_set_justify(GTK_LABEL(l), GTK_JUSTIFY_CENTER);
	gtk_label_set_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 46);
	gtk_box_append(GTK_BOX(box), l);
	return l;
}

static void add_choice(GtkWidget *box, Question *q, GVariant *choice) {
	const char *label, *initial;
	g_autoptr(GVariant) options = NULL;
	g_variant_get(choice, "(&s&s@a(ss)&s)", NULL, &label, &options, &initial);
	gsize n = g_variant_n_children(options);
	GtkWidget *w;
	if (n == 0) {
		w = gtk_check_button_new_with_label(label);
		gtk_check_button_set_active(GTK_CHECK_BUTTON(w), !strcmp(initial, "true"));
		gtk_box_append(GTK_BOX(box), w);
	} else {
		w = gtk_drop_down_new_from_strings(NULL);
		g_autoptr(GtkStringList) names = gtk_string_list_new(NULL);
		guint sel = 0;
		for (gsize i = 0; i < n; i++) {
			const char *id, *name;
			g_variant_get_child(options, i, "(&s&s)", &id, &name);
			gtk_string_list_append(names, name);
			if (!strcmp(id, initial))
				sel = i;
		}
		gtk_drop_down_set_model(GTK_DROP_DOWN(w), G_LIST_MODEL(names));
		gtk_drop_down_set_selected(GTK_DROP_DOWN(w), sel);
		gtk_widget_set_hexpand(w, TRUE);
		gtk_widget_set_halign(w, GTK_ALIGN_END);
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
		gtk_box_append(GTK_BOX(row), gtk_label_new(label));
		gtk_box_append(GTK_BOX(row), w);
		gtk_box_append(GTK_BOX(box), row);
	}
	g_ptr_array_add(q->widgets, g_object_ref(w));
}

void ui_ask(Request *r, const char *parent, const Ask *ask, void (*done)(Request *r, gboolean granted)) {
	Question *q = g_new0(Question, 1);
	q->done = done;
	q->choices = g_variant_ref_sink(ask->choices ? ask->choices : g_variant_new_array(G_VARIANT_TYPE("(ssa(ss)s)"), NULL, 0));
	q->widgets = g_ptr_array_new_with_free_func(g_object_unref);
	r->data = q;
	r->free_data = question_free;

	GtkWidget *win = gtk_window_new();
	gtk_window_set_title(GTK_WINDOW(win), ask->title);
	gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
	gtk_window_set_modal(GTK_WINDOW(win), TRUE);
	gtk_widget_add_css_class(win, "lnome-dialog");
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_add_css_class(box, "card");
	gtk_widget_set_size_request(box, 420, -1);
	gtk_window_set_child(GTK_WINDOW(win), box);

	if (ask->icon && *ask->icon) {
		GtkWidget *icon = gtk_image_new_from_icon_name(ask->icon);
		gtk_image_set_pixel_size(GTK_IMAGE(icon), 40);
		gtk_widget_add_css_class(icon, "icon");
		gtk_box_append(GTK_BOX(box), icon);
	}
	add_label(box, ask->title, "title");
	add_label(box, ask->subtitle, "body");
	add_label(box, ask->body, "info");
	for (gsize i = 0; i < g_variant_n_children(q->choices); i++) {
		g_autoptr(GVariant) c = g_variant_get_child_value(q->choices, i);
		add_choice(box, q, c);
	}

	GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_box_set_homogeneous(GTK_BOX(buttons), TRUE);
	gtk_widget_set_margin_top(buttons, 12);
	GtkWidget *deny = gtk_button_new_with_mnemonic(ask->deny && *ask->deny ? ask->deny : "Deny");
	GtkWidget *grant = gtk_button_new_with_mnemonic(ask->grant && *ask->grant ? ask->grant : "Allow");
	gtk_widget_add_css_class(grant, "suggested-action");
	g_signal_connect(deny, "clicked", G_CALLBACK(on_deny), r);
	g_signal_connect(grant, "clicked", G_CALLBACK(on_grant), r);
	gtk_box_append(GTK_BOX(buttons), deny);
	gtk_box_append(GTK_BOX(buttons), grant);
	gtk_box_append(GTK_BOX(box), buttons);

	g_signal_connect(win, "close-request", G_CALLBACK(on_question_close), r);
	GtkEventController *keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_question_key), r);
	gtk_widget_add_controller(win, keys);
	// Deny has the focus: a key meant for the app underneath must not say yes.
	gtk_window_set_focus(GTK_WINDOW(win), deny);
	// The app id falls under config.kdl's rule for lnome's dialogs (centred, rounded).
	ui_present(r, win, parent, "dev.lnome.Dialogs.Portal");
}

// ---- other windows ------------------------------------------------------------------------------

static const char LIST_CSS[] =
	".lnome-dialog list { background: alpha(@lnome_fg, 0.06); border-radius: 12px; }"
	".lnome-dialog list > row { padding: 8px 12px; border-radius: 12px; color: @lnome_fg; }"
	".lnome-dialog list > row:hover { background: alpha(@lnome_fg, 0.07); }"
	".lnome-dialog list > row:selected { background: alpha(@lnome_accent, 0.35); }"
	".lnome-dialog .group { font-weight: 700; color: alpha(@lnome_fg, 0.6); }"
	".lnome-dialog button:disabled { opacity: 0.45; }"
	".lnome-dialog check { background: alpha(@lnome_fg, 0.12); border-color: transparent; color: @lnome_on_accent; }"
	".lnome-dialog check:checked { background: @lnome_accent; }";

static void answer_ok(Request *r) {
	request_ref(r); // it may end in there
	r->answer(r, TRUE);
	request_unref(r);
}

static void on_dialog_ok(GtkButton *b, gpointer r) {
	answer_ok(r);
}

static void dialog_cancel(Request *r) {
	if (r->cancel)
		r->cancel(r);
	request_finish(r, RESPONSE_CANCELLED, NULL);
}

static void on_dialog_cancel(GtkButton *b, gpointer r) {
	dialog_cancel(r);
}

static gboolean on_dialog_close(GtkWindow *w, gpointer r) {
	dialog_cancel(r);
	return TRUE;
}

static gboolean on_dialog_key(GtkEventControllerKey *c, guint key, guint code, GdkModifierType mods, gpointer r) {
	if (key != GDK_KEY_Escape)
		return FALSE;
	dialog_cancel(r);
	return TRUE;
}

void ui_add_text(GtkWidget *box, const char *text, const char *class) {
	add_label(box, text, class);
}

GtkWidget *ui_dialog(Request *r, const char *icon, const char *title, const char *body, const char *ok_label,
	void (*answer)(Request *r, gboolean ok), GtkWidget **ok) {
	static GtkCssProvider *css;
	if (!css) {
		css = gtk_css_provider_new();
		gtk_css_provider_load_from_data(css, LIST_CSS, -1);
		gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
			LNOME_CSS_PRIORITY + 1);
	}
	r->answer = answer;
	GtkWidget *win = gtk_window_new();
	r->window = GTK_WINDOW(win);
	gtk_window_set_title(GTK_WINDOW(win), title);
	gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
	gtk_window_set_modal(GTK_WINDOW(win), TRUE);
	gtk_widget_add_css_class(win, "lnome-dialog");
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_add_css_class(box, "card");
	gtk_widget_set_size_request(box, 460, -1);
	gtk_window_set_child(GTK_WINDOW(win), box);
	if (icon) {
		GtkWidget *w = gtk_image_new_from_icon_name(icon);
		gtk_image_set_pixel_size(GTK_IMAGE(w), 40);
		gtk_widget_add_css_class(w, "icon");
		gtk_box_append(GTK_BOX(box), w);
	}
	add_label(box, title, "title");
	add_label(box, body, "body");
	GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_box_append(GTK_BOX(box), content);

	GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_box_set_homogeneous(GTK_BOX(buttons), TRUE);
	gtk_widget_set_margin_top(buttons, 12);
	GtkWidget *no = gtk_button_new_with_label("Cancel"), *yes = gtk_button_new_with_mnemonic(ok_label);
	gtk_widget_add_css_class(yes, "suggested-action");
	g_signal_connect(no, "clicked", G_CALLBACK(on_dialog_cancel), r);
	g_signal_connect(yes, "clicked", G_CALLBACK(on_dialog_ok), r);
	gtk_box_append(GTK_BOX(buttons), no);
	gtk_box_append(GTK_BOX(buttons), yes);
	gtk_box_append(GTK_BOX(box), buttons);
	g_signal_connect(win, "close-request", G_CALLBACK(on_dialog_close), r);
	GtkEventController *keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_dialog_key), r);
	gtk_widget_add_controller(win, keys);
	gtk_window_set_focus(GTK_WINDOW(win), no);
	if (ok)
		*ok = yes;
	return content;
}

void ui_dialog_show(Request *r, const char *parent) {
	ui_present(r, GTK_WIDGET(r->window), parent, "dev.lnome.Dialogs.Portal");
}

GtkWidget *ui_list(GtkWidget *box, int height) {
	GtkWidget *scroll = gtk_scrolled_window_new(), *list = gtk_list_box_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), height);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
	gtk_widget_set_valign(list, GTK_ALIGN_START);
	gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list), FALSE);
	gtk_box_append(GTK_BOX(box), scroll);
	return list;
}

GtkWidget *ui_list_row(GtkWidget *list, GIcon *icon, const char *icon_name, const char *name, const char *detail) {
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12), *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *image = icon ? gtk_image_new_from_gicon(icon) : gtk_image_new_from_icon_name(icon_name);
	gtk_image_set_pixel_size(GTK_IMAGE(image), 32);
	gtk_box_append(GTK_BOX(h), image);
	const char *text[] = {name, detail}, *class[] = {"app-name", "app-reason"};
	for (int i = 0; i < 2; i++) {
		if (!text[i] || !*text[i])
			continue;
		GtkWidget *l = gtk_label_new(text[i]);
		gtk_label_set_xalign(GTK_LABEL(l), 0);
		gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(l, class[i]);
		gtk_box_append(GTK_BOX(v), l);
	}
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand(v, TRUE);
	gtk_box_append(GTK_BOX(h), v);
	GtkWidget *row = gtk_list_box_row_new();
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), h);
	gtk_list_box_append(GTK_LIST_BOX(list), row);
	return row;
}
