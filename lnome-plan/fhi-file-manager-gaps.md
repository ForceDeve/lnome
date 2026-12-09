# FHI as lnome's file manager: what's missing in FHI

lnome opens folders in FHI ("Show in folder", `xdg-open <folder>`) through `lnome-files`, without any
change to FHI. These are the gaps in FHI 0.1.6 itself, most useful first (from its source, 2026-12-10).

## 1. So "Show in folder" works properly

- **Start in a folder: `FHI <folder>`.** FHI takes no arguments and always starts at home; lnome gets
  around it with a zsh startup file. With `cwd` as an argument `lnome-files` becomes one line, and the
  list doesn't show home for a moment first. (`G_APPLICATION_HANDLES_COMMAND_LINE`, then
  `tab_new(st, folder, …)`.)
- **Highlight a file: `FHI --select <file>`.** "Show in folder" opens the right folder, but the file
  isn't selected. (`select_row` is there already; it has to wait for the list to load.)
- **Open in an existing window.** Every "Show in folder" is a new window. A tab in the last FHI window
  would do (needs a D-Bus call, or `G_APPLICATION_NON_UNIQUE` only for explicit new windows).

## 2. So files go in as well as out

- **Drops into FHI.** FHI has a drag source but no drop target: a picture dragged out of a browser, or
  a file from another FHI window, can't be dropped on the list. (`GtkDropTarget` for
  `GDK_TYPE_FILE_LIST`: on a row that is a folder, else the current folder.) A drop on the terminal
  could paste the path.
- **Copy files to the clipboard.** Ctrl+C in the list, so Ctrl+V works in Discord or a browser, and
  Ctrl+V in the list to paste files. (The same `GdkFileList`, on the clipboard.)
- **Move by dragging.** The drag only offers "copy". Wanted between folders or FHI windows.

## 3. Everyday file manager things (all possible by typing a command)

- **Trash**: there's only `rm`. Move to Trash from the list (`g_file_trash`), restore, empty.
- **Right-click menu**: Open, Open With…, Copy, Rename, Trash, Properties.
- **Rename / new folder** from the list.
- **Places**: home, Downloads, USB drives, phones, network. A plugged-in stick has nowhere to show up
  (`GVolumeMonitor`); phones and shares without a mount still open GNOME Files.
- **Thumbnails** (pictures, videos), or a preview of the selected file.
- **Undo** for a move, rename or Trash.

## Not gaps

- Open / Save dialogs: those are lnome-portal's now, in lnome's theme.
- Dragging to Flatpak apps: GTK already passes the file through the portal.
