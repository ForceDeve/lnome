// The keyring's prompts ("Unlock keyring", and gpg's through pinentry-gnome3) in lnome's look,
// instead of gcr-prompter's. gcr does the talking, with the passwords encrypted on the bus; this
// is the prompt it asks for. Off in lnome Settings → Pop-ups: gcr-prompter's again.
#include "dialogs.h"

#define GCR_API_SUBJECT_TO_CHANGE
#include <gcr/gcr-base.h>
#include <string.h>

#define PROMPTER "org.gnome.keyring.SystemPrompter"

enum { TITLE = 1, MESSAGE, DESCRIPTION, WARNING, CHOICE_LABEL, CALLER_WINDOW, CONTINUE_LABEL, CANCEL_LABEL, CHOICE_CHOSEN,
	PASSWORD_NEW, PASSWORD_STRENGTH };

typedef struct {
	GObject parent;
	char *text[CANCEL_LABEL + 1];
	gboolean choice_chosen, password_new;
	char *password; // gcr's secure memory
	Ask *ask;
	GTask *task;
} Prompt;

typedef struct {
	GObjectClass parent;
} PromptClass;

static const char *const NAMES[] = {[TITLE] = "title", "message", "description", "warning", "choice-label", "caller-window",
	"continue-label", "cancel-label", "choice-chosen", "password-new", "password-strength"};

static void prompt_iface(GcrPromptIface *iface);
static GType prompt_get_type(void);
G_DEFINE_TYPE_WITH_CODE(Prompt, prompt, G_TYPE_OBJECT, G_IMPLEMENT_INTERFACE(GCR_TYPE_PROMPT, prompt_iface))

static void forget_password(Prompt *p) {
	gcr_secure_memory_strfree(p->password);
	p->password = NULL;
}

// Takes the card away; whoever waits for it hears it was cancelled.
static void cancel(Prompt *p) {
	if (p->ask)
		ask_cancel(g_steal_pointer(&p->ask));
	GTask *task = g_steal_pointer(&p->task);
	if (task) {
		if (g_task_get_task_data(task))
			g_task_return_pointer(task, NULL, NULL);
		else
			g_task_return_int(task, GCR_PROMPT_REPLY_CANCEL);
		g_object_unref(task);
	}
}

static void on_answer(gboolean ok, const char *password, gboolean choice, gpointer data) {
	Prompt *p = data;
	p->ask = NULL; // it's going
	if (ok && choice != p->choice_chosen) {
		p->choice_chosen = choice;
		g_object_notify(G_OBJECT(p), "choice-chosen");
	}
	if (!ok) {
		cancel(p);
		return;
	}
	GTask *task = g_steal_pointer(&p->task);
	if (!task)
		return;
	if (g_task_get_task_data(task)) {
		forget_password(p);
		p->password = gcr_secure_memory_strdup(password ? password : "");
		g_task_return_pointer(task, p->password, NULL);
	} else {
		g_task_return_int(task, GCR_PROMPT_REPLY_CONTINUE);
	}
	g_object_unref(task);
}

static void start(Prompt *p, gboolean password, GCancellable *c, GAsyncReadyCallback cb, gpointer data) {
	cancel(p);
	p->task = g_task_new(p, c, cb, data);
	g_task_set_task_data(p->task, GINT_TO_POINTER(password), NULL);
	const char *warning = p->text[WARNING];
	const char *message = p->text[DESCRIPTION];
	// The title is a window's ("Unlock Keyring"); the message says what's wanted.
	const char *title = p->text[MESSAGE] && *p->text[MESSAGE] ? p->text[MESSAGE] : p->text[TITLE];
	p->ask = ask_show(&(AskSpec){
		.title = title, .message = message, .warning = warning, .choice = p->text[CHOICE_LABEL], .choice_on = p->choice_chosen,
		.icon = password ? "dialog-password-symbolic" : "dialog-question-symbolic",
		.password = password, .new_password = password && p->password_new,
		.ok = p->text[CONTINUE_LABEL], .cancel = p->text[CANCEL_LABEL]}, on_answer, p);
}

static void password_async(GcrPrompt *p, GCancellable *c, GAsyncReadyCallback cb, gpointer data) {
	start((Prompt *)p, TRUE, c, cb, data);
}

static const char *password_finish(GcrPrompt *p, GAsyncResult *res, GError **error) {
	return g_task_propagate_pointer(G_TASK(res), error);
}

static void confirm_async(GcrPrompt *p, GCancellable *c, GAsyncReadyCallback cb, gpointer data) {
	start((Prompt *)p, FALSE, c, cb, data);
}

static GcrPromptReply confirm_finish(GcrPrompt *p, GAsyncResult *res, GError **error) {
	gssize r = g_task_propagate_int(G_TASK(res), error);
	return r == GCR_PROMPT_REPLY_CONTINUE ? GCR_PROMPT_REPLY_CONTINUE : GCR_PROMPT_REPLY_CANCEL;
}

static void prompt_close_(GcrPrompt *gp) {
	cancel((Prompt *)gp);
}

static void prompt_iface(GcrPromptIface *iface) {
	iface->prompt_password_async = password_async;
	iface->prompt_password_finish = password_finish;
	iface->prompt_confirm_async = confirm_async;
	iface->prompt_confirm_finish = confirm_finish;
	iface->prompt_close = prompt_close_;
}

static void get_property(GObject *o, guint id, GValue *v, GParamSpec *spec) {
	Prompt *p = (Prompt *)o;
	if (id == CHOICE_CHOSEN)
		g_value_set_boolean(v, p->choice_chosen);
	else if (id == PASSWORD_NEW)
		g_value_set_boolean(v, p->password_new);
	else if (id == PASSWORD_STRENGTH)
		g_value_set_int(v, 0);
	else
		g_value_set_string(v, p->text[id]);
}

static void set_property(GObject *o, guint id, const GValue *v, GParamSpec *spec) {
	Prompt *p = (Prompt *)o;
	if (id == CHOICE_CHOSEN) {
		p->choice_chosen = g_value_get_boolean(v);
	} else if (id == PASSWORD_NEW) {
		p->password_new = g_value_get_boolean(v);
	} else {
		g_free(p->text[id]);
		p->text[id] = g_value_dup_string(v);
	}
	g_object_notify_by_pspec(o, spec);
}

static void prompt_dispose(GObject *o) {
	cancel((Prompt *)o);
	G_OBJECT_CLASS(prompt_parent_class)->dispose(o);
}

static void prompt_finalize(GObject *o) {
	Prompt *p = (Prompt *)o;
	forget_password(p);
	for (int i = TITLE; i <= CANCEL_LABEL; i++)
		g_free(p->text[i]);
	G_OBJECT_CLASS(prompt_parent_class)->finalize(o);
}

static void prompt_init(Prompt *p) {}

static void prompt_class_init(PromptClass *c) {
	GObjectClass *o = G_OBJECT_CLASS(c);
	o->get_property = get_property;
	o->set_property = set_property;
	o->dispose = prompt_dispose;
	o->finalize = prompt_finalize;
	for (guint i = TITLE; i <= PASSWORD_STRENGTH; i++)
		g_object_class_override_property(o, i, NAMES[i]);
}

// ---- the service --------------------------------------------------------------------------------

static guint owner;

static void apply(void) {
	gboolean want = popup_setting_bool("keyring", TRUE);
	GDBusConnection *bus = g_application_get_dbus_connection(G_APPLICATION(dialogs_app));
	if (want && !owner) {
		owner = g_bus_own_name_on_connection(bus, PROMPTER, G_BUS_NAME_OWNER_FLAGS_REPLACE | G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT,
			NULL, NULL, NULL, NULL);
	} else if (!want && owner) {
		g_bus_unown_name(owner);
		owner = 0;
	}
}

static void on_settings(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent event, gpointer _) {
	apply();
}

void keyring_start(void) {
	GDBusConnection *bus = g_application_get_dbus_connection(G_APPLICATION(dialogs_app));
	if (!bus)
		return;
	static GcrSystemPrompter *prompter;
	prompter = gcr_system_prompter_new(GCR_SYSTEM_PROMPTER_SINGLE, prompt_get_type());
	gcr_system_prompter_register(prompter, bus);
	apply();

	g_autofree char *path = g_build_filename(g_get_user_config_dir(), "lnome", "settings.ini", NULL);
	g_autoptr(GFile) file = g_file_new_for_path(path);
	GFileMonitor *m = g_file_monitor_file(file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
	if (m)
		g_signal_connect(m, "changed", G_CALLBACK(on_settings), NULL);
}
