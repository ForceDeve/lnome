// lnome-settings: what apps.c and terminal-apps.c share.
#pragma once

#include "ui.h"

#include <gio/gdesktopappinfo.h>

// apps.c: what a default app can be picked for.
typedef struct {
	const char *title, *subtitle;
	const char *types[16]; // the first one decides which apps can be picked
} AppKind;

extern const AppKind APP_KINDS[];
extern const guint N_APP_KINDS;
#define APP_KIND_TEXT 7 // where "Text files" is

// The desktop file `id` opens kind `kind` from now on, in lnome; -1: everything it can.
void default_set(int kind, GAppInfo *app, const char *id);
void default_forget(const char *id); // it opens nothing any more
void default_refresh(void);          // the page shows what there is now

// terminal-apps.c: FHI's apps (terminal programs and scripts, FHI >= 0.1.9).
typedef struct {
	char *id, *name, *command, *types, *where;
	gboolean hold;
	gboolean own, shipped; // there is a file of the user's / of FHI's; maybe both
} TermApp;

gboolean term_apps_there(void); // an FHI that has them is installed
GPtrArray *term_apps(void);     // TermApp*
char *term_app_label(const TermApp *t);
gboolean term_app_takes(const TermApp *t, const char *type);
gboolean term_app_installed(const TermApp *t);
gboolean term_app_runs(const TermApp *t, const char *program);
char *term_app_desktop_id(const char *id);
// Makes the desktop file that starts it. NULL: it couldn't be.
GAppInfo *term_app_desktop(const char *id);
// An installed terminal program (Terminal=true) as one; its id. NULL: it couldn't be.
char *term_app_from(GAppInfo *a);
gboolean is_plain_text(const char *type); // what FHI's @text means
void term_apps_section(GtkWidget *column);
void term_apps_fill(void);
