# FHI as lnome's file manager

FHI 0.1.7 closed nearly all the gaps listed here for 0.1.6: opening a folder, selecting a file,
reusing a window, drops into FHI, copy / cut / paste, moving by dragging, trash, right-click menu,
rename, new folder, undo. lnome uses it directly:

- `FHI --service`, started at login (config.kdl), answers "Show in folder" for other apps
- `resources/lnome-mimeapps.list` makes it the default for folders and the trash, in lnome only

## Left

- **Places** (USB drives, phones, network shares): written, not tested.

## For the distro

Build FHI with `-DFHI_PACKAGE=ON -DFHI_SYSTEM_DEFAULT=ON`: it then installs its own D-Bus service file
and system-wide defaults, so lnome-mimeapps.list isn't needed. Nautilus has a service file for the same
bus name: keep starting `FHI --service` at login if both are installed. Ship `gvfs`, `gvfs-fuse`,
`gvfs-backends`, `unzip`, `7z` and `unrar` with it.

## File picking (2026-12-10)

An app asking for a file, a folder or a place to save gets `FHI --pick` (`lnome-portal/chooser.c`; needs FHI
0.1.8: `--save`, `--directory`, `--filter`, `--title`, `--print0`). GTK's dialog stays when FHI is missing, too
old or crashes. Apps ask the portal because config.kdl's `environment` tells their toolkits to (GTK_USE_PORTAL,
GDK_DEBUG=portals, QT_QPA_PLATFORMTHEME); Chromium, Electron and Flatpaks do by themselves. Not reachable: programs
that build GtkFileChooserDialog themselves (file-roller, gnome-disks, LibreOffice's GTK plugin, Audacity/wx) or draw
their own (Java): they keep the dialog inside their toolkit, which needs no file manager installed.
An app's own extra options in the dialog (Text Editor's encoding) keep the app's default: FHI can't show them.
Small things FHI doesn't tell: which of the file types was chosen last (an app saving in several formats can't
know it; the name's extension says it usually).

## Terminal programs as default apps (2026-12-11, FHI 0.1.9)

FHI starts "apps" (`~/.config/fhi/apps/<id>.ini`) with `FHI --run <id> <files>`. Settings > Default Apps lists them,
adds and changes them, and turns installed terminal programs (`Terminal=true`) into them when picked
(`lnome-settings/terminal-apps.c`). It doesn't use `FHI --app-default`, which sets other desktops' defaults too: it
writes the same `fhi-<id>.desktop` and puts the choice in lnome-mimeapps.list. What `@text` means is copied from FHI's
apps.c (`is_plain_text`): keep both the same. An `FHI --app-desktop <id>` that only writes the desktop file would
make that copy unnecessary.
