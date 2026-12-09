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
