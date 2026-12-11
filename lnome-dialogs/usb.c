// USB sticks, memory cards, phones, cameras: mounted when plugged in (not while the screen is
// locked), and a notification with Open and Eject. lnome Settings → Pop-ups.
#include "dialogs.h"

#include <string.h>

// What was plugged in: a drive, which may have several volumes, or a volume without one (a phone).
typedef struct {
	GDrive *drive;
	GPtrArray *volumes;
	guint32 note;
	gboolean announced;
} Device;

static GVolumeMonitor *monitor;
static GPtrArray *devices;

static Device *device_of(GVolume *v) {
	g_autoptr(GDrive) drive = g_volume_get_drive(v);
	for (guint i = 0; i < devices->len; i++) {
		Device *d = devices->pdata[i];
		if ((drive && d->drive == drive) || g_ptr_array_find(d->volumes, v, NULL))
			return d;
	}
	return NULL;
}

static void device_free(gpointer p) {
	Device *d = p;
	g_clear_object(&d->drive);
	g_ptr_array_unref(d->volumes);
	g_free(d);
}

// Plugged in by someone, and not an internal disk.
static gboolean is_pluggable(GVolume *v) {
	g_autofree char *class = g_volume_get_identifier(v, G_VOLUME_IDENTIFIER_KIND_CLASS);
	if (!g_strcmp0(class, "network"))
		return FALSE;
	g_autoptr(GDrive) drive = g_volume_get_drive(v);
	if (!drive)
		return g_volume_can_mount(v) && (g_volume_should_automount(v) || !g_strcmp0(class, "device"));
	return g_drive_is_removable(drive) || g_drive_is_media_removable(drive) || g_drive_can_eject(drive) || g_drive_can_stop(drive);
}

static gboolean screen_locked(void) {
	g_autoptr(GDBusConnection) sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
	g_autoptr(GVariant) r = !sys ? NULL : g_dbus_connection_call_sync(sys, "org.freedesktop.login1",
		"/org/freedesktop/login1/session/auto", "org.freedesktop.DBus.Properties", "Get",
		g_variant_new("(ss)", "org.freedesktop.login1.Session", "LockedHint"), G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 2000,
		NULL, NULL);
	if (!r)
		return FALSE;
	g_autoptr(GVariant) v = NULL;
	g_variant_get(r, "(v)", &v);
	return g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(v);
}

// ---- mounting -----------------------------------------------------------------------------------

typedef struct {
	GVolume *volume;
	gboolean open; // the folder, once it's there
	Ask *ask;
} Mounting;

static void show_problem(GVolume *v, const char *what, const GError *err) {
	g_autofree char *name = g_volume_get_name(v);
	g_autofree char *title = g_strdup_printf("Can't %s %s", what, name);
	note_send("USB", "drive-removable-media-symbolic", title, err->message, NULL, NULL, NULL, NULL);
}

static void on_password(gboolean ok, const char *password, gboolean choice, gpointer data) {
	GMountOperation *op = data;
	Mounting *m = g_object_get_data(G_OBJECT(op), "mounting");
	if (m)
		m->ask = NULL;
	if (ok) {
		g_mount_operation_set_password(op, password);
		g_mount_operation_set_password_save(op, G_PASSWORD_SAVE_NEVER);
	}
	g_mount_operation_reply(op, ok ? G_MOUNT_OPERATION_HANDLED : G_MOUNT_OPERATION_ABORTED);
	g_object_unref(op);
}

static void on_ask(GMountOperation *op, const char *message, const char *user, const char *domain, GAskPasswordFlags flags, Mounting *m) {
	if (m->ask || flags & (G_ASK_PASSWORD_NEED_USERNAME | G_ASK_PASSWORD_NEED_DOMAIN)) {
		g_mount_operation_reply(op, G_MOUNT_OPERATION_UNHANDLED);
		return;
	}
	g_autofree char *name = g_volume_get_name(m->volume);
	g_autofree char *title = g_strdup_printf("Unlock %s", name);
	m->ask = ask_show(&(AskSpec){.title = title, .message = "It's encrypted: its password is needed to open it.", .password = TRUE,
		.ok = "Unlock"}, on_password, g_object_ref(op));
}

// The question isn't wanted any more (the stick was pulled out).
static void on_aborted(GMountOperation *op, Mounting *m) {
	if (m->ask) {
		ask_cancel(g_steal_pointer(&m->ask));
		g_object_unref(op);
	}
}

static void announce(GVolume *v);

static void open_mount(GVolume *v) {
	g_autoptr(GMount) mount = g_volume_get_mount(v);
	if (!mount)
		return;
	g_autoptr(GFile) root = g_mount_get_default_location(mount);
	g_autofree char *uri = g_file_get_uri(root);
	g_autoptr(GError) err = NULL;
	if (!g_app_info_launch_default_for_uri(uri, NULL, &err))
		show_problem(v, "open", err);
}

static void on_mounted(GObject *src, GAsyncResult *res, gpointer p) {
	GMountOperation *op = p;
	Mounting *m = g_object_get_data(G_OBJECT(op), "mounting");
	g_autoptr(GError) err = NULL;
	gboolean ok = g_volume_mount_finish(m->volume, res, &err);
	on_aborted(op, m);
	if (!ok && !g_error_matches(err, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED) && !g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
		!g_error_matches(err, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED))
		show_problem(m->volume, "open", err);
	if (device_of(m->volume)) { // still plugged in
		if (m->open)
			open_mount(m->volume);
		announce(m->volume); // again, when it was opened from there: with Eject
	}
	g_object_set_data(G_OBJECT(op), "mounting", NULL);
	g_signal_handlers_disconnect_by_data(op, m);
	g_object_unref(m->volume);
	g_free(m);
	g_object_unref(op);
}

static void mount(GVolume *v, gboolean open) {
	Mounting *m = g_new0(Mounting, 1);
	m->volume = g_object_ref(v);
	m->open = open;
	GMountOperation *op = g_mount_operation_new();
	g_object_set_data(G_OBJECT(op), "mounting", m);
	g_signal_connect(op, "ask-password", G_CALLBACK(on_ask), m);
	g_signal_connect(op, "aborted", G_CALLBACK(on_aborted), m);
	g_volume_mount(v, G_MOUNT_MOUNT_NONE, op, NULL, on_mounted, op);
}

// ---- ejecting -----------------------------------------------------------------------------------

static void on_action(const char *key, gpointer data);

static void ejected(GVolume *v, gboolean ok, GError *err) {
	g_autofree char *name = g_volume_get_name(v);
	if (ok) {
		g_autofree char *text = g_strdup_printf("%s can be unplugged", name);
		if (popup_setting_bool("enabled", TRUE))
			shell_popup("usb", "media-eject-symbolic", text);
		else
			note_send("USB", "media-eject-symbolic", text, "", NULL, NULL, NULL, NULL);
	} else if (g_error_matches(err, G_IO_ERROR, G_IO_ERROR_BUSY)) {
		static const char *const again[] = {"eject", "Eject", NULL};
		g_autofree char *title = g_strdup_printf("%s is still in use", name);
		note_send("USB", "drive-removable-media-symbolic", title, "Close what's using it, and try again.", again, on_action,
			g_object_ref(v), g_object_unref);
	} else if (!g_error_matches(err, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED)) {
		show_problem(v, "eject", err);
	}
	g_clear_error(&err);
	g_object_unref(v);
}

static void on_drive_ejected(GObject *src, GAsyncResult *res, gpointer v) {
	GError *err = NULL;
	gboolean ok = g_drive_eject_with_operation_finish(G_DRIVE(src), res, &err);
	ejected(v, ok, err);
}

static void on_drive_stopped(GObject *src, GAsyncResult *res, gpointer v) {
	GError *err = NULL;
	gboolean ok = g_drive_stop_finish(G_DRIVE(src), res, &err);
	ejected(v, ok, err);
}

static void on_unmounted(GObject *src, GAsyncResult *res, gpointer v) {
	GError *err = NULL;
	gboolean ok = g_mount_unmount_with_operation_finish(G_MOUNT(src), res, &err);
	ejected(v, ok, err);
}

static void eject(GVolume *v) {
	g_autoptr(GDrive) drive = g_volume_get_drive(v);
	g_autoptr(GMount) mount = g_volume_get_mount(v);
	// Nobody to ask: in use means it stays.
	g_autoptr(GMountOperation) op = g_mount_operation_new();
	if (drive && g_drive_can_eject(drive))
		g_drive_eject_with_operation(drive, G_MOUNT_UNMOUNT_NONE, op, NULL, on_drive_ejected, g_object_ref(v));
	else if (drive && g_drive_can_stop(drive))
		g_drive_stop(drive, G_MOUNT_UNMOUNT_NONE, op, NULL, on_drive_stopped, g_object_ref(v));
	else if (mount)
		g_mount_unmount_with_operation(mount, G_MOUNT_UNMOUNT_NONE, op, NULL, on_unmounted, g_object_ref(v));
	else
		ejected(g_object_ref(v), TRUE, NULL); // not even mounted
}

// ---- the notification ---------------------------------------------------------------------------

static void on_action(const char *key, gpointer data) {
	GVolume *v = data;
	if (!device_of(v))
		return; // gone meanwhile
	if (!strcmp(key, "eject")) {
		eject(v);
	} else {
		g_autoptr(GMount) m = g_volume_get_mount(v);
		if (m)
			open_mount(v);
		else
			mount(v, TRUE);
	}
}

static void announce(GVolume *v) {
	Device *d = device_of(v);
	if (!d || d->announced)
		return;
	d->announced = TRUE;
	g_autofree char *how = popup_setting("usb", "full");
	g_autoptr(GMount) m = g_volume_get_mount(v);
	g_autofree char *name = m ? g_mount_get_name(m) : g_volume_get_name(v);
	if (!strcmp(how, "small")) {
		g_autofree char *text = g_strdup_printf("%s plugged in", name);
		shell_popup("usb", "drive-removable-media-symbolic", text);
	} else if (strcmp(how, "off")) {
		static const char *const actions[] = {"default", "Open", "open", "Open", "eject", "Eject", NULL};
		d->note = note_send("USB", "drive-removable-media-symbolic", name, "Plugged in", actions, on_action, g_object_ref(v), g_object_unref);
	}
}

// ---- plugging in and out ------------------------------------------------------------------------

static void on_added(GVolumeMonitor *mon, GVolume *v, gpointer _) {
	if (!is_pluggable(v))
		return;
	Device *d = device_of(v);
	if (!d) {
		d = g_new0(Device, 1);
		d->drive = g_volume_get_drive(v);
		d->volumes = g_ptr_array_new_with_free_func(g_object_unref);
		g_ptr_array_add(devices, d);
	}
	g_ptr_array_add(d->volumes, g_object_ref(v));

	g_autoptr(GMount) m = g_volume_get_mount(v);
	if (!m && g_volume_can_mount(v) && g_volume_should_automount(v) && popup_setting_bool("usb-mount", TRUE) && !screen_locked())
		mount(v, popup_setting_bool("usb-open", FALSE)); // announced (or opened) once that's done
	else
		announce(v);
}

static void on_removed(GVolumeMonitor *mon, GVolume *v, gpointer _) {
	Device *d = device_of(v);
	if (!d)
		return;
	g_ptr_array_remove(d->volumes, v);
	if (d->volumes->len)
		return;
	note_close(d->note);
	g_ptr_array_remove(devices, d);
}

static int starting;

static void watch(void) {
	devices = g_ptr_array_new_with_free_func(device_free);
	monitor = g_volume_monitor_get();
	// What's plugged in already isn't news.
	g_signal_connect(monitor, "volume-added", G_CALLBACK(on_added), NULL);
	g_signal_connect(monitor, "volume-removed", G_CALLBACK(on_removed), NULL);
}

static void on_started(GObject *src, GAsyncResult *res, gpointer _) {
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
	if (!--starting)
		watch();
}

// g_volume_monitor_get() waits for gvfs's services, one after another, and one can take half a
// minute when it's in trouble: the password prompts can't wait for that. So they're started first.
void usb_start(void) {
	GDBusConnection *bus = g_application_get_dbus_connection(G_APPLICATION(dialogs_app));
	const char *path = "/usr/share/gvfs/remote-volume-monitors";
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const char *name;
	starting = 1;
	while (bus && dir && (name = g_dir_read_name(dir))) {
		g_autoptr(GKeyFile) kf = g_key_file_new();
		g_autofree char *file = g_build_filename(path, name, NULL);
		g_autofree char *service = g_key_file_load_from_file(kf, file, G_KEY_FILE_NONE, NULL)
			? g_key_file_get_string(kf, "RemoteVolumeMonitor", "DBusName", NULL) : NULL;
		if (!service)
			continue;
		starting++;
		g_dbus_connection_call(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "StartServiceByName",
			g_variant_new("(su)", service, 0u), NULL, G_DBUS_CALL_FLAGS_NONE, 60000, NULL, on_started, NULL);
	}
	if (!--starting)
		watch();
}
