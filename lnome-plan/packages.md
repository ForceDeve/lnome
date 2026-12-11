# lnome — what's built in, what's a package, what's dropped

The aim is everything GNOME does, except what's really bloat. Things only some people need are
packages: installing one adds its page to lnome Settings, removing it takes the page away, both while
Settings is open. Its settings are kept in `settings.ini` in case it comes back.

## How a package works

A shared library in `/usr/lib/lnome/settings/` (also `/usr/local/lib/…` and `~/.local/lnome/lib/…`) that
exports one `LnomeSettingsPage`: title, place in the sidebar, search words, options, the page, and what it adds
to niri's config. `lnome-settings/page.h` describes it, `lnome-packages/tablet/` is the example to copy. A
package is one `lnome_package()` line in `lnome-packages/CMakeLists.txt` plus its C files, and comes out as
`lnome-<name>_<version>_<arch>.deb`.

- A package's code runs inside Settings, so a package has to be trusted like any other program.
- Built for another `LNOME_SETTINGS_ABI` = left out, with a warning. Raise the number whenever `page.h`,
  `ui.h` or `settings.h` changes in a way that breaks them.
- An updated package is used from the next login on.
- To do: an apt repository for them, and a list in Settings to install them from.

## Built in

All there: Wi-Fi, Bluetooth, sound, displays (with Night Light), power, mouse, touchpad, keyboard, shortcuts, appearance,
wallpaper, multitasking, notifications, apps and their permissions, default apps, removable media (in Pop-ups), startup
apps, users, region and language, date and time, accessibility, privacy, wired network and proxy, About with storage.
What could be better: `settings-review.md`.

## Packages

| Package | State |
|---|---|
| `lnome-tablet`: drawing tablets | done: screen, on/off, left-handed, try the pen. Pen buttons and pressure need work in lnome's niri |
| Printers | to do; built in or package, not decided |
| VPN | to do |
| Colour profiles | to do |
| Thunderbolt | to do |
| Fingerprint | to do |
| Mobile broadband | to do |
| Sharing (SSH, remote desktop, media) | to do |

## Dropped (proposed)

Online accounts, search providers, GNOME Software, problem reporting, file history.

## Other apps in lnome's theme (and what the distro does differently)

lnome Settings → Appearance → "Use in other apps" (on by default) writes the theme's colours into
`~/.config/gtk-3.0/lnome.css` and `~/.config/gtk-4.0/lnome.css`, imports them on the first line of each
`gtk.css` (a person's own CSS after it still wins), and sets GTK 3's dark style in its `settings.ini`
(`lnome-settings/apptheme.c`). It runs at every theme change (Night look too), at login and with
`lnome-settings --apply`. GTK 3 apps (Shotwell) and GTK 4 apps, libadwaita ones too (GNOME Music), take it
when they start. This is the same on this machine and on the distro: it's per person, so it lives in their
home either way.

What differs:

- **This machine:** KDE Plasma had left its own GTK files there (Breeze colours, `gtk-modules` that GTK 4 warns
  about). Moved by hand on 2026-12-11 to `~/.config/lnome/backup/kde-gtk-2026-12-11/`. A fresh install has
  nothing to move.
- **Helium (Chromium):** in its Settings → Appearance, "GTK" makes the frame, tabs and menus take GTK 3's
  colours. On this machine that's one click (its profile says `extensions.theme.system_theme: 0`, Classic).
  On the distro, Helium's `.deb` ships an `initial_preferences` file so new profiles start in GTK mode:
  `{"extensions": {"theme": {"system_theme": 1}}}`. Where Helium looks for it (next to its executable,
  or `/etc/<name>/initial_preferences` as Debian's Chromium does) is to check when packaging it. Web pages
  aren't themed by any browser; they only follow dark/light.
- **Flatpak apps** (not on this machine): need read access to `~/.config/gtk-3.0` and `~/.config/gtk-4.0`
  (`flatpak override --user --filesystem=xdg-config/gtk-3.0:ro --filesystem=xdg-config/gtk-4.0:ro`); the
  distro could set that globally.
- Apps already open keep their colours until they're started again.
