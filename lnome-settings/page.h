// lnome-settings: what a package that adds a page to Settings is made of.
//
// The package is a shared library in <prefix>/lib/lnome/settings (pages.c has the list) that
// exports one LnomeSettingsPage named lnome_settings_page:
//
//   G_MODULE_EXPORT const LnomeSettingsPage lnome_settings_page = {
//       .abi = LNOME_SETTINGS_ABI, .title = "Printers",
//       .sidebar = {"Devices", "printers", "printer-symbolic", "print scan ink"},
//       .page = printers_page,
//   };
//
// It can use everything in ui.h and settings.h; Settings itself provides those. Installing or
// removing the file adds or removes the page right away. See lnome-packages/ for real ones.
#pragma once

#include "settings.h"
#include "ui.h"

#include <gmodule.h>

// Goes up whenever this struct, Option, SidebarPage, LiveRow, Dialog or a function in ui.h or
// settings.h changes: packages built for another number are left out.
#define LNOME_SETTINGS_ABI 1

typedef struct {
	guint abi; // LNOME_SETTINGS_ABI
	const char *title;
	SidebarPage sidebar; // .page is the page's name: `lnome-settings --page <name>`
	// Rows for the options table (settings.h), shown with options_into(); NULL for none. Their
	// group is the package's own.
	const Option *options;
	size_t n_options;
	// Makes the page; called once, the first time it's shown.
	GtkWidget *(*page)(void);
	// Adds to niri's config, in a file of its own (settings-<name>.kdl) that overrides what's
	// before; NULL for nothing. Called without a window too. It goes away with the package.
	void (*kdl)(GString *out, GKeyFile *kf);
} LnomeSettingsPage;

#define LNOME_SETTINGS_PAGE_SYMBOL "lnome_settings_page"
