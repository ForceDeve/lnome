# FHI as lnome's file manager

FHI 0.1.7 closed nearly all the gaps listed here for 0.1.6: opening a folder, selecting a file,
reusing a window, drops into FHI, copy / cut / paste, moving by dragging, trash, right-click menu,
rename, new folder, undo. lnome uses it directly:

- `FHI --service`, started at login (config.kdl), answers "Show in folder" for other apps
- `resources/lnome-mimeapps.list` makes it the default for folders and the trash, in lnome only

## Left

- **Thumbnails**: not in FHI yet.
- **Places** (USB drives, phones, network shares): written, not tested.

## For the distro

Build FHI with `-DFHI_PACKAGE=ON -DFHI_SYSTEM_DEFAULT=ON`: it then installs its own D-Bus service file
and system-wide defaults, so lnome-mimeapps.list isn't needed. Nautilus has a service file for the same
bus name: keep starting `FHI --service` at login if both are installed. Ship `gvfs`, `gvfs-fuse`,
`gvfs-backends`, `unzip`, `7z` and `unrar` with it.

## File picking (2026-12-10)

An app's "pick a file" request (the FileChooser portal's OpenFile) runs `FHI --pick` (`lnome-portal/chooser.c`).
Still GTK's dialog: saving, picking a folder, requests with extra options, and any FHI without `--pick`.
What FHI could add, so those move too and nothing is lost:
- `--filter`: the app's file types (e.g. only pictures). Now every file can be picked.
- `--save NAME` (ask before overwriting) and `--directory` (pick a folder).
- `--title TEXT`: which app is asking; now always "Select a file".
- `--print0`: file names with a line break in them can't be told apart now.
