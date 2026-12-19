// The Print portal. First the app asks how to print (PreparePrint: the dialog), then it makes a PDF
// for that and hands it over with the number it got (Print).
#include "portal.h"

#include <gio/gunixfdlist.h>
#include <gtk/gtkunixprint.h>
#include <string.h>
#include <unistd.h>

typedef struct {
	GtkPrinter *printer;
	GtkPrintSettings *settings;
	GtkPageSetup *page;
} Choice;

typedef struct {
	char *title;
	int fd; // what to print, or -1: only asking
	GtkWidget *dialog;
} Job;

static GHashTable *choices; // token -> Choice, until it's printed

gboolean print_busy(void) {
	return choices && g_hash_table_size(choices);
}

static void choice_free(gpointer p) {
	Choice *c = p;
	g_object_unref(c->printer);
	g_object_unref(c->settings);
	g_object_unref(c->page);
	g_free(c);
}

static void job_free(gpointer p) {
	Job *j = p;
	if (j->fd >= 0)
		close(j->fd);
	g_free(j->title);
	g_free(j);
}

static void on_printed(GtkPrintJob *job, gpointer data, const GError *err) {
	Request *r = data;
	if (err)
		g_warning("print: %s", err->message);
	request_finish(r, err ? RESPONSE_FAILED : RESPONSE_OK, NULL);
}

static void print_fd(Request *r, Choice *c) {
	Job *j = r->data;
	g_autoptr(GtkPrintJob) job = gtk_print_job_new(j->title, c->printer, c->settings, c->page);
	g_autoptr(GError) err = NULL;
	if (!gtk_print_job_set_source_fd(job, j->fd, &err)) {
		g_warning("print: %s", err->message);
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	gtk_print_job_send(job, on_printed, request_ref(r), (GDestroyNotify)request_unref);
}

static void on_response(GtkDialog *dialog, int response, gpointer data) {
	Request *r = data;
	Job *j = r->data;
	GtkPrintUnixDialog *d = GTK_PRINT_UNIX_DIALOG(dialog);
	if (response != GTK_RESPONSE_OK || !gtk_print_unix_dialog_get_selected_printer(d)) {
		request_finish(r, RESPONSE_CANCELLED, NULL);
		return;
	}
	Choice *c = g_new0(Choice, 1);
	c->printer = g_object_ref(gtk_print_unix_dialog_get_selected_printer(d));
	c->settings = gtk_print_unix_dialog_get_settings(d);
	c->page = g_object_ref(gtk_print_unix_dialog_get_page_setup(d));
	if (j->fd >= 0) {
		g_clear_pointer(&r->window, gtk_window_destroy);
		print_fd(r, c);
		choice_free(c);
		return;
	}
	static guint32 last;
	if (!choices)
		choices = g_hash_table_new_full(NULL, NULL, NULL, choice_free);
	g_hash_table_insert(choices, GUINT_TO_POINTER(++last), c);
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&b, "{sv}", "settings", gtk_print_settings_to_gvariant(c->settings));
	g_variant_builder_add(&b, "{sv}", "page-setup", gtk_page_setup_to_gvariant(c->page));
	g_variant_builder_add(&b, "{sv}", "token", g_variant_new_uint32(last));
	request_finish(r, RESPONSE_OK, g_variant_builder_end(&b));
}

static void ask(Request *r, const char *parent, GVariant *settings, GVariant *page) {
	Job *j = r->data;
	if (!ui_ready()) {
		request_finish(r, RESPONSE_FAILED, NULL);
		return;
	}
	GtkWidget *w = gtk_print_unix_dialog_new(j->title, NULL);
	GtkPrintUnixDialog *d = GTK_PRINT_UNIX_DIALOG(w);
	gtk_print_unix_dialog_set_manual_capabilities(d, GTK_PRINT_CAPABILITY_PAGE_SET | GTK_PRINT_CAPABILITY_COPIES
		| GTK_PRINT_CAPABILITY_COLLATE | GTK_PRINT_CAPABILITY_REVERSE | GTK_PRINT_CAPABILITY_SCALE
		| GTK_PRINT_CAPABILITY_NUMBER_UP | GTK_PRINT_CAPABILITY_NUMBER_UP_LAYOUT | GTK_PRINT_CAPABILITY_GENERATE_PDF);
	gtk_print_unix_dialog_set_embed_page_setup(d, TRUE);
	if (settings) {
		g_autoptr(GtkPrintSettings) s = gtk_print_settings_new_from_gvariant(settings);
		gtk_print_unix_dialog_set_settings(d, s);
	}
	if (page && g_variant_n_children(page)) {
		g_autoptr(GtkPageSetup) p = gtk_page_setup_new_from_gvariant(page);
		gtk_print_unix_dialog_set_page_setup(d, p);
	}
	g_signal_connect(w, "response", G_CALLBACK(on_response), r);
	ui_present(r, w, parent, "dev.lnome.Portal");
}

void print_call(const char *method, GVariant *params, GDBusMethodInvocation *inv) {
	const char *handle, *parent, *title;
	g_autoptr(GVariant) settings = NULL, page = NULL, opts = NULL;
	Job *j = g_new0(Job, 1);
	j->fd = -1;
	if (!strcmp(method, "PreparePrint")) {
		g_variant_get(params, "(&o&s&s&s@a{sv}@a{sv}@a{sv})", &handle, NULL, &parent, &title, &settings, &page, &opts);
	} else {
		int index;
		g_variant_get(params, "(&o&s&s&sh@a{sv})", &handle, NULL, &parent, &title, &index, &opts);
		GUnixFDList *fds = g_dbus_message_get_unix_fd_list(g_dbus_method_invocation_get_message(inv));
		j->fd = fds ? g_unix_fd_list_get(fds, index, NULL) : -1;
	}
	j->title = g_strdup(title);
	Request *r = request_new(inv, handle);
	r->data = j;
	r->free_data = job_free;
	if (!strcmp(method, "PreparePrint")) {
		ask(r, parent, settings, page);
		return;
	}
	guint32 token = 0;
	g_variant_lookup(opts, "token", "u", &token);
	Choice *c = token && choices ? g_hash_table_lookup(choices, GUINT_TO_POINTER(token)) : NULL;
	if (j->fd < 0) {
		request_finish(r, RESPONSE_FAILED, NULL);
	} else if (c) {
		print_fd(r, c);
		g_hash_table_remove(choices, GUINT_TO_POINTER(token));
	} else {
		ask(r, parent, NULL, NULL);
	}
}
