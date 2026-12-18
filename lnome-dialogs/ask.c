// A card that asks for a password, or yes or no: the keyring's prompts (keyring.c) and locked USB
// sticks (usb.c).
#include "dialogs.h"

#include <string.h>

struct Ask {
	Card card;
	GtkWidget *entry, *again, *choice, *status, *ok, *user;
	char **user_out;
	AskDone done;
	gpointer data;
};

// `done` is called once, and never after ask_cancel.
static void finish(Ask *a, gboolean ok) {
	AskDone done = a->done;
	gpointer data = a->data;
	gboolean choice = a->choice && gtk_check_button_get_active(GTK_CHECK_BUTTON(a->choice));
	// GTK keeps entries' text in memory that isn't swapped out.
	const char *password = ok && a->entry ? gtk_editable_get_text(GTK_EDITABLE(a->entry)) : NULL;
	if (ok && a->user && a->user_out)
		*a->user_out = g_strdup(gtk_editable_get_text(GTK_EDITABLE(a->user)));
	if (done)
		done(ok, password, choice, data);
	gtk_window_destroy(GTK_WINDOW(a->card.window));
	g_free(a);
}

void ask_cancel(Ask *a) {
	a->done = NULL;
	finish(a, FALSE);
}

static void on_ok(GtkWidget *w, Ask *a) {
	if (a->again && strcmp(gtk_editable_get_text(GTK_EDITABLE(a->entry)), gtk_editable_get_text(GTK_EDITABLE(a->again)))) {
		gtk_label_set_text(GTK_LABEL(a->status), "The two passwords aren't the same");
		gtk_widget_set_visible(a->status, TRUE);
		gtk_widget_grab_focus(a->again);
		return;
	}
	finish(a, TRUE);
}

static void on_entered(GtkWidget *w, Ask *a) {
	if (a->again)
		gtk_widget_grab_focus(a->again);
	else
		on_ok(w, a);
}

static void on_cancel(GtkWidget *w, Ask *a) {
	finish(a, FALSE);
}

static gboolean on_close(GtkWindow *w, Ask *a) {
	finish(a, FALSE);
	return TRUE;
}

static gboolean on_key(GtkEventControllerKey *c, guint keyval, guint code, GdkModifierType m, Ask *a) {
	if (keyval != GDK_KEY_Escape)
		return FALSE;
	finish(a, FALSE);
	return TRUE;
}

static GtkWidget *password_entry(Ask *a, const char *hint) {
	GtkWidget *e = gtk_password_entry_new();
	gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(e), TRUE);
	g_object_set(e, "placeholder-text", hint, NULL);
	gtk_widget_set_margin_top(e, 6);
	gtk_box_append(GTK_BOX(a->card.box), e);
	return e;
}

static gboolean some(const char *s) {
	return s && *s;
}

Ask *ask_show(const AskSpec *s, AskDone done, gpointer data) {
	Ask *a = g_new0(Ask, 1);
	a->done = done;
	a->data = data;
	a->card = card_new(some(s->title) ? s->title : "Password");
	card_icon(&a->card, s->icon ? s->icon : "dialog-password-symbolic");
	if (some(s->title))
		card_label(&a->card, s->title, "title");
	if (some(s->message))
		card_label(&a->card, s->message, "body");
	if (some(s->user_label)) {
		a->user = gtk_entry_new();
		a->user_out = s->user_out;
		g_object_set(a->user, "placeholder-text", s->user_label, NULL);
		gtk_editable_set_text(GTK_EDITABLE(a->user), s->user ? s->user : "");
		gtk_widget_set_margin_top(a->user, 6);
		gtk_box_append(GTK_BOX(a->card.box), a->user);
	}
	if (s->password) {
		a->entry = password_entry(a, "Password");
		g_signal_connect(a->entry, "activate", G_CALLBACK(on_entered), a);
		if (s->new_password) {
			a->again = password_entry(a, "Once more");
			g_signal_connect(a->again, "activate", G_CALLBACK(on_ok), a);
		}
	}
	a->status = card_label(&a->card, s->warning ? s->warning : "", "error");
	gtk_widget_set_visible(a->status, some(s->warning));
	if (some(s->choice)) {
		a->choice = gtk_check_button_new_with_mnemonic(s->choice);
		gtk_check_button_set_active(GTK_CHECK_BUTTON(a->choice), s->choice_on);
		gtk_widget_set_halign(a->choice, GTK_ALIGN_CENTER);
		gtk_box_append(GTK_BOX(a->card.box), a->choice);
	}
	GtkWidget *cancel = card_button(&a->card, some(s->cancel) ? s->cancel : "Cancel", NULL, G_CALLBACK(on_cancel), a);
	a->ok = card_button(&a->card, some(s->ok) ? s->ok : "OK", "suggested-action", G_CALLBACK(on_ok), a);
	// gcr's labels have mnemonics.
	gtk_button_set_use_underline(GTK_BUTTON(cancel), TRUE);
	gtk_button_set_use_underline(GTK_BUTTON(a->ok), TRUE);
	g_signal_connect(a->card.window, "close-request", G_CALLBACK(on_close), a);
	GtkEventController *keys = gtk_event_controller_key_new();
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), a);
	gtk_widget_add_controller(a->card.window, keys);
	if (a->user && a->entry)
		g_signal_connect_swapped(a->user, "activate", G_CALLBACK(gtk_widget_grab_focus), a->entry);
	gboolean user_first = a->user && !some(s->user);
	card_present(&a->card, user_first ? a->user : a->entry ? a->entry : a->ok);
	return a;
}

static void demo_done(gboolean ok, const char *password, gboolean choice, gpointer data) {
	g_message("demo: %s", ok ? "ok" : "cancelled");
}

void ask_demo(void) {
	ask_show(&(AskSpec){.title = "Unlock Login Keyring", .message = "The login keyring did not get unlocked when you logged into your computer.",
		.warning = "The unlock password was incorrect", .choice = "Automatically unlock this keyring whenever I'm logged in",
		.password = TRUE, .ok = "_Unlock"}, demo_done, NULL);
}
