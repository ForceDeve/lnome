// lnome-settings: rows that come and go (networks, Bluetooth devices) and small dialogs.
#include "ui.h"

LiveRow live_row(const char *icon) {
	LiveRow r;
	r.row = gtk_list_box_row_new();
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(r.row), FALSE);
	r.box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	r.icon = gtk_image_new_from_icon_name(icon);
	gtk_box_append(GTK_BOX(r.box), r.icon);
	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_hexpand(v, TRUE);
	gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
	r.title = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(r.title), 0);
	gtk_label_set_ellipsize(GTK_LABEL(r.title), PANGO_ELLIPSIZE_END);
	gtk_box_append(GTK_BOX(v), r.title);
	r.subtitle = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(r.subtitle), 0);
	gtk_label_set_wrap(GTK_LABEL(r.subtitle), TRUE);
	gtk_widget_add_css_class(r.subtitle, "subtitle");
	gtk_box_append(GTK_BOX(v), r.subtitle);
	gtk_box_append(GTK_BOX(r.box), v);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(r.row), r.box);
	return r;
}

void live_row_text(LiveRow *r, const char *title, const char *subtitle) {
	gtk_label_set_text(GTK_LABEL(r->title), title);
	gtk_label_set_text(GTK_LABEL(r->subtitle), subtitle ? subtitle : "");
	gtk_widget_set_visible(r->subtitle, subtitle && *subtitle);
}

GtkWidget *live_row_add(LiveRow *r, GtkWidget *w) {
	gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(r->box), w);
	return w;
}

static gboolean on_escape(GtkEventControllerKey *k, guint key, guint code, GdkModifierType mods, gpointer window) {
	if (key != GDK_KEY_Escape)
		return FALSE;
	gtk_window_close(window);
	return TRUE;
}

Dialog dialog_new(const char *title, const char *text) {
	Dialog d;
	d.window = gtk_window_new();
	gtk_window_set_title(GTK_WINDOW(d.window), title);
	gtk_window_set_resizable(GTK_WINDOW(d.window), FALSE);
	GtkWindow *parent = ui_window();
	if (parent && gtk_widget_get_mapped(GTK_WIDGET(parent))) {
		gtk_window_set_transient_for(GTK_WINDOW(d.window), parent);
		gtk_window_set_modal(GTK_WINDOW(d.window), TRUE);
	}
	GtkEventController *keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_escape), d.window);
	gtk_widget_add_controller(d.window, keys);

	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
	gtk_widget_add_css_class(v, "lnome-form");
	gtk_widget_set_size_request(v, 400, -1);
	d.column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_box_append(GTK_BOX(v), d.column);
	if (text) {
		GtkWidget *l = gtk_label_new(text);
		gtk_label_set_xalign(GTK_LABEL(l), 0);
		gtk_label_set_wrap(GTK_LABEL(l), TRUE);
		gtk_label_set_max_width_chars(GTK_LABEL(l), 48);
		gtk_box_append(GTK_BOX(d.column), l);
	}
	d.buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_halign(d.buttons, GTK_ALIGN_END);
	gtk_box_append(GTK_BOX(v), d.buttons);
	gtk_window_set_child(GTK_WINDOW(d.window), v);
	return d;
}

GtkWidget *dialog_field(Dialog *d, const char *label, GtkWidget *control) {
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *l = gtk_label_new(label);
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_widget_set_size_request(l, 120, -1);
	gtk_widget_set_hexpand(control, TRUE);
	gtk_box_append(GTK_BOX(h), l);
	gtk_box_append(GTK_BOX(h), control);
	gtk_box_append(GTK_BOX(d->column), h);
	return h;
}

GtkWidget *dialog_button(Dialog *d, const char *label, const char *css_class, GCallback cb, gpointer data) {
	GtkWidget *b = gtk_button_new_with_label(label);
	if (css_class)
		gtk_widget_add_css_class(b, css_class);
	if (cb)
		g_signal_connect(b, "clicked", cb, data);
	else
		g_signal_connect_swapped(b, "clicked", G_CALLBACK(gtk_window_close), d->window);
	gtk_box_append(GTK_BOX(d->buttons), b);
	return b;
}
