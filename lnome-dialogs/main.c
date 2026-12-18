// lnome-dialogs: the session's system dialogs (see dialogs.h). Started at login with --service;
// a second invocation forwards its command line to the running one:
//   lnome-dialogs --end-session log-out|restart|power-off   (quick settings → Power)
//   lnome-dialogs --not-responding PID app=ID title=TITLE, --responding PID   (niri)
//   lnome-dialogs --demo keyring|not-responding|polkit|log-out|restart|power-off   (looks only; never acts)
// LNOME_DIALOGS_NO_SERVICES=1 skips the polkit agent, org.gnome.SessionManager and the battery warning (tests).
// LNOME_DIALOGS_APP_ID overrides the app id (tests next to a running service).
#include "dialogs.h"

#include <stdlib.h>
#include <string.h>

GtkApplication *dialogs_app;

static gboolean parse_kind(const char *s, EndKind *kind) {
	if (!strcmp(s, "log-out") || !strcmp(s, "logout"))
		*kind = END_LOGOUT;
	else if (!strcmp(s, "restart") || !strcmp(s, "reboot"))
		*kind = END_RESTART;
	else if (!strcmp(s, "power-off") || !strcmp(s, "poweroff") || !strcmp(s, "shutdown"))
		*kind = END_POWEROFF;
	else
		return FALSE;
	return TRUE;
}

static int on_command_line(GApplication *app, GApplicationCommandLine *cl, gpointer _) {
	int argc;
	char **argv = g_application_command_line_get_arguments(cl, &argc);
	int status = 0;
	for (int i = 1; i < argc && !status; i++) {
		EndKind kind;
		if (!strcmp(argv[i], "--service")) {
			continue;
		} else if (!strcmp(argv[i], "--end-session") && i + 1 < argc && parse_kind(argv[i + 1], &kind)) {
			end_session_show(kind, FALSE);
			i++;
		} else if (!strcmp(argv[i], "--not-responding") && i + 3 < argc && g_str_has_prefix(argv[i + 2], "app=") &&
			g_str_has_prefix(argv[i + 3], "title=")) {
			hang_report(atoi(argv[i + 1]), argv[i + 2] + strlen("app="), argv[i + 3] + strlen("title="));
			i += 3;
		} else if (!strcmp(argv[i], "--responding") && i + 1 < argc) {
			hang_over(atoi(argv[i + 1]));
			i++;
		} else if (!strcmp(argv[i], "--demo") && i + 1 < argc) {
			if (!strcmp(argv[i + 1], "keyring"))
				ask_demo();
			else if (!strcmp(argv[i + 1], "not-responding"))
				hang_demo();
			else if (!strcmp(argv[i + 1], "polkit"))
				polkit_demo();
			else if (!strcmp(argv[i + 1], "network"))
				nm_agent_demo();
			else if (parse_kind(argv[i + 1], &kind))
				end_session_show(kind, TRUE);
			else
				status = 2;
			i++;
		} else {
			status = 2;
		}
	}
	if (status)
		g_application_command_line_printerr(cl,
			"usage: lnome-dialogs [--service] [--end-session log-out|restart|power-off]\n"
			"                     [--demo keyring|network|not-responding|polkit|log-out|restart|power-off]\n");
	g_strfreev(argv);
	return status;
}

// LNOME_DIALOGS_SERVICES=nm-agent,usb: only those (for trying one out next to the running service).
static gboolean want(const char *service) {
	const char *only = g_getenv("LNOME_DIALOGS_SERVICES");
	if (!only || !*only)
		return TRUE;
	g_auto(GStrv) names = g_strsplit(only, ",", -1);
	return g_strv_contains((const char *const *)names, service);
}

static void on_startup(GApplication *app, gpointer _) {
	ui_init();
	g_application_hold(app); // a session service: stays until logout
	if (!g_getenv("LNOME_DIALOGS_NO_SERVICES")) {
		if (want("polkit"))
			polkit_agent_start();
		if (want("session"))
			session_manager_start();
		if (want("battery"))
			battery_start();
		if (want("awake"))
			awake_start();
		if (want("usb"))
			usb_start();
		if (want("events"))
			events_start();
		if (want("nm-agent"))
			nm_agent_start();
		if (want("reopen"))
			reopen_start();
#ifdef HAVE_GCR
		if (want("keyring"))
			keyring_start();
#endif
	}
}

int main(int argc, char **argv) {
	// The GL renderer stalls new windows on NVIDIA (Debian 12); dialogs should be instant.
	g_setenv("GSK_RENDERER", "cairo", FALSE);
	const char *id = g_getenv("LNOME_DIALOGS_APP_ID");
	dialogs_app = gtk_application_new(id && *id ? id : "dev.lnome.Dialogs", G_APPLICATION_HANDLES_COMMAND_LINE);
	g_signal_connect(dialogs_app, "startup", G_CALLBACK(on_startup), NULL);
	g_signal_connect(dialogs_app, "command-line", G_CALLBACK(on_command_line), NULL);
	int status = g_application_run(G_APPLICATION(dialogs_app), argc, argv);
	g_object_unref(dialogs_app);
	return status;
}
