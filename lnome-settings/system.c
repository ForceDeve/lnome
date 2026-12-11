// lnome-settings: the About, Date & Time and Region & Language pages (hostnamed, timedated, localed).
#define _GNU_SOURCE
#include "ui.h"

#include <langinfo.h>
#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <time.h>

static char *line_after(const char *file, const char *start) {
	g_autofree char *t = NULL;
	if (!g_file_get_contents(file, &t, NULL, NULL))
		return NULL;
	g_auto(GStrv) lines = g_strsplit(t, "\n", -1);
	for (char **l = lines; *l; l++)
		if (g_str_has_prefix(*l, start)) {
			char *v = strpbrk(*l, ":=");
			return v ? g_strdup(g_strstrip(v + 1)) : NULL;
		}
	return NULL;
}

static GtkWidget *value_label(void) {
	GtkWidget *l = gtk_label_new("…");
	gtk_label_set_xalign(GTK_LABEL(l), 1);
	gtk_label_set_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 44);
	gtk_label_set_selectable(GTK_LABEL(l), TRUE);
	gtk_widget_set_can_focus(l, FALSE);
	gtk_widget_add_css_class(l, "dim-label");
	return l;
}

// ---- about -----------------------------------------------------------------------------------

#define HN "org.freedesktop.hostname1"
#define HN_PATH "/org/freedesktop/hostname1"

enum { A_MODEL, A_CPU, A_MEMORY, A_GPU, A_DISK, A_OS, A_KERNEL, A_LNOME, A_BOOT, A_COUNT };
static const char *const ABOUT[A_COUNT] = {"Computer", "Processor", "Memory", "Graphics", "Disks", "System", "Kernel", "lnome", "Secure Boot"};

static struct {
	GtkWidget *name, *rename, *value[A_COUNT], *disks, *home, *scan;
	gboolean filled;
} ab;

static void on_renamed(GVariant *v, const char *error, gpointer _);

static void on_hostname(GVariant *d, const char *error, gpointer _) {
	if (!d)
		return;
	const char *pretty = "", *host = "", *vendor = "", *model = "";
	g_variant_lookup(d, "PrettyHostname", "&s", &pretty);
	g_variant_lookup(d, "Hostname", "&s", &host);
	g_variant_lookup(d, "HardwareVendor", "&s", &vendor);
	g_variant_lookup(d, "HardwareModel", "&s", &model);
	gtk_editable_set_text(GTK_EDITABLE(ab.name), *pretty ? pretty : host);
	gtk_widget_set_sensitive(ab.rename, FALSE);
	g_autofree char *m = g_strchug(g_strdup_printf("%s %s", g_str_has_prefix(model, vendor) ? "" : vendor, model));
	if (*m)
		gtk_label_set_text(GTK_LABEL(ab.value[A_MODEL]), m);
}

static void on_name_edit(GtkEditable *e, gpointer _) {
	gtk_widget_set_sensitive(ab.rename, *gtk_editable_get_text(e) != '\0');
}

static void on_rename(GtkButton *b, gpointer _) {
	const char *name = gtk_editable_get_text(GTK_EDITABLE(ab.name));
	// The network's name for it: letters, numbers and dashes.
	g_autofree char *ascii = g_str_to_ascii(name, NULL);
	GString *host = g_string_new(NULL);
	for (const char *c = ascii; *c && host->len < 63; c++)
		if (g_ascii_isalnum(*c))
			g_string_append_c(host, g_ascii_tolower(*c));
		else if (host->len && host->str[host->len - 1] != '-' && (*c == ' ' || *c == '-' || *c == '_' || *c == '.'))
			g_string_append_c(host, '-');
	while (host->len && host->str[host->len - 1] == '-')
		g_string_truncate(host, host->len - 1);
	bus_call(HN, HN_PATH, HN, "SetPrettyHostname", g_variant_new("(sb)", name, TRUE), on_renamed, host->len ? g_strdup(host->str) : NULL);
	g_string_free(host, TRUE);
}

static void on_renamed(GVariant *v, const char *error, gpointer host) {
	g_autofree char *name = host;
	if (v && name)
		bus_call(HN, HN_PATH, HN, "SetStaticHostname", g_variant_new("(sb)", name, TRUE), NULL, NULL);
	bus_properties(HN, HN_PATH, HN, on_hostname, NULL);
}

static char *cpu(void) {
	g_autofree char *model = line_after("/proc/cpuinfo", "model name");
	return g_strdup_printf("%s, %d threads", model ? model : "Unknown", g_get_num_processors());
}

static char *memory(void) {
	g_autofree char *t = line_after("/proc/meminfo", "MemTotal");
	double gib = t ? g_ascii_strtod(t, NULL) / 1048576 : 0;
	return g_strdup_printf("%.1f GiB", gib);
}

static char *graphics(void) {
	g_autofree char *out = command_output((const char *const[]){"lspci", NULL});
	GString *s = g_string_new(NULL);
	g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);
	for (char **l = lines; *l; l++) {
		if (!strstr(*l, "VGA compatible") && !strstr(*l, "3D controller") && !strstr(*l, "Display controller"))
			continue;
		char *name = strstr(*l, ": ");
		char *rev = strstr(*l, " (rev");
		if (rev)
			*rev = '\0';
		if (name)
			g_string_append_printf(s, "%s%s", s->len ? "\n" : "", name + 2);
	}
	return g_string_free(s, FALSE);
}

static char *disks(void) {
	GString *s = g_string_new(NULL);
	g_autoptr(GDir) dir = g_dir_open("/sys/block", 0, NULL);
	for (const char *d; dir && (d = g_dir_read_name(dir));) {
		if (!g_str_has_prefix(d, "nvme") && !g_str_has_prefix(d, "sd") && !g_str_has_prefix(d, "vd") && !g_str_has_prefix(d, "mmcblk"))
			continue;
		g_autofree char *size = NULL, *model = NULL, *rem = NULL;
		g_autofree char *p = g_strdup_printf("/sys/block/%s/size", d), *m = g_strdup_printf("/sys/block/%s/device/model", d),
						*r = g_strdup_printf("/sys/block/%s/removable", d);
		if (!g_file_get_contents(p, &size, NULL, NULL) || !g_ascii_strtoull(size, NULL, 10))
			continue;
		if (g_file_get_contents(r, &rem, NULL, NULL) && *rem == '1')
			continue;
		g_autofree char *nice = g_format_size(g_ascii_strtoull(size, NULL, 10) * 512);
		g_file_get_contents(m, &model, NULL, NULL);
		g_string_append_printf(s, "%s%s%s%s", s->len ? "\n" : "", model ? g_strstrip(model) : "", model ? ", " : "", nice);
	}
	return g_string_free(s, FALSE);
}

static char *secure_boot(void) {
	g_autofree char *v = NULL;
	gsize len;
	if (!g_file_test("/sys/firmware/efi", G_FILE_TEST_IS_DIR))
		return g_strdup("Not possible: the computer started the old way (BIOS)");
	if (!g_file_get_contents("/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c", &v, &len, NULL) || len < 5)
		return g_strdup("Not supported");
	return g_strdup(v[4] ? "On" : "Off");
}

static void set_value(int i, char *text) {
	gtk_label_set_text(GTK_LABEL(ab.value[i]), text && *text ? text : "Unknown");
	g_free(text);
}

static void on_copy(GtkButton *b, gpointer _) {
	GString *s = g_string_new(NULL);
	for (int i = 0; i < A_COUNT; i++)
		g_string_append_printf(s, "%s: %s\n", ABOUT[i], gtk_label_get_text(GTK_LABEL(ab.value[i])));
	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(b)), s->str);
	g_string_free(s, TRUE);
	gtk_button_set_label(b, "Copied");
}

static void space(void) {
	clear_list(ab.disks);
	g_autofree char *t = NULL;
	if (!g_file_get_contents("/proc/self/mounts", &t, NULL, NULL))
		return;
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_auto(GStrv) lines = g_strsplit(t, "\n", -1);
	for (char **l = lines; *l; l++) {
		g_auto(GStrv) w = g_strsplit(*l, " ", 4);
		if (g_strv_length(w) < 4 || !g_str_has_prefix(w[0], "/dev/") || g_str_has_prefix(w[0], "/dev/loop") || g_str_has_prefix(w[1], "/boot") ||
			!g_hash_table_add(seen, g_strdup(w[0])))
			continue;
		g_autofree char *where = g_strcompress(w[1]); // "\040" is a space
		struct statvfs f;
		if (statvfs(where, &f) || !f.f_blocks)
			continue;
		guint64 total = (guint64)f.f_blocks * f.f_frsize, free_ = (guint64)f.f_bavail * f.f_frsize;
		g_autofree char *a = g_format_size(free_), *b = g_format_size(total), *base = g_path_get_basename(where);
		g_autofree char *sub = g_strdup_printf("%s free of %s", a, b);
		LiveRow r = live_row("drive-harddisk-symbolic");
		live_row_text(&r, !strcmp(where, "/") ? "System" : base, sub);
		GtkWidget *bar = live_row_add(&r, gtk_level_bar_new());
		gtk_widget_set_size_request(bar, 180, -1);
		for (const char *const *o = (const char *const[]){GTK_LEVEL_BAR_OFFSET_LOW, GTK_LEVEL_BAR_OFFSET_HIGH, GTK_LEVEL_BAR_OFFSET_FULL, NULL}; *o; o++)
			gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(bar), *o);
		gtk_level_bar_set_value(GTK_LEVEL_BAR(bar), 1 - (double)free_ / total);
		gtk_list_box_append(GTK_LIST_BOX(ab.disks), r.row);
	}
}

typedef struct {
	guint64 size;
	char *name;
} Folder;

static int by_size(const void *a, const void *b) {
	guint64 x = ((const Folder *)a)->size, y = ((const Folder *)b)->size;
	return x < y ? 1 : x > y ? -1 : 0;
}

static void on_scanned(GObject *src, GAsyncResult *res, gpointer _) {
	g_autofree char *out = NULL;
	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, &out, NULL, NULL); // du complains of what it can't read
	gtk_widget_set_sensitive(ab.scan, TRUE);
	gtk_button_set_label(GTK_BUTTON(ab.scan), "Look Again");
	g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);
	g_autoptr(GArray) all = g_array_new(FALSE, FALSE, sizeof(Folder));
	for (char **l = lines; *l; l++) {
		char *tab = strchr(*l, '\t');
		if (!tab || !strcmp(tab + 1, g_get_home_dir()))
			continue;
		Folder f = {g_ascii_strtoull(*l, NULL, 10), tab + 1};
		g_array_append_val(all, f);
	}
	qsort(all->data, all->len, sizeof(Folder), by_size);
	clear_list(ab.home);
	for (guint i = 0; i < all->len && i < 10; i++) {
		Folder *f = &g_array_index(all, Folder, i);
		g_autofree char *size = g_format_size(f->size), *name = g_filename_display_basename(f->name);
		LiveRow r = live_row("folder-symbolic");
		live_row_text(&r, name, NULL);
		live_row_add(&r, gtk_label_new(size));
		gtk_list_box_append(GTK_LIST_BOX(ab.home), r.row);
	}
	gtk_widget_set_visible(ab.home, all->len > 0);
}

static void on_scan(GtkButton *b, gpointer _) {
	g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
		"nice", "du", "-xaB1", "--max-depth=1", g_get_home_dir(), NULL);
	if (!p)
		return;
	gtk_widget_set_sensitive(ab.scan, FALSE);
	gtk_button_set_label(b, "Looking…");
	g_subprocess_communicate_utf8_async(p, NULL, NULL, on_scanned, NULL);
}

static void on_about_map(GtkWidget *w, gpointer _) {
	space();
	bus_properties(HN, HN_PATH, HN, on_hostname, NULL);
	if (ab.filled)
		return;
	ab.filled = TRUE;
	struct utsname un;
	uname(&un);
	g_autofree char *os = line_after("/etc/os-release", "PRETTY_NAME");
	g_autofree char *ver = command_output((const char *const[]){"niri", "--version", NULL});
	set_value(A_CPU, cpu());
	set_value(A_MEMORY, memory());
	set_value(A_GPU, graphics());
	set_value(A_DISK, disks());
	set_value(A_OS, g_shell_unquote(os ? os : "", NULL));
	set_value(A_KERNEL, g_strdup_printf("%s %s", un.sysname, un.release));
	set_value(A_LNOME, g_strdup_printf("Wayland%s%s", ver ? ", " : "", ver ? ver : ""));
	set_value(A_BOOT, secure_boot());
}

GtkWidget *about_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	add_heading(column, "This computer");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	ab.name = gtk_entry_new();
	gtk_widget_set_size_request(ab.name, 220, -1);
	ab.rename = gtk_button_new_with_label("Rename");
	gtk_widget_set_sensitive(ab.rename, FALSE);
	g_signal_connect(ab.name, "changed", G_CALLBACK(on_name_edit), NULL);
	g_signal_connect(ab.rename, "clicked", G_CALLBACK(on_rename), NULL);
	gtk_box_append(GTK_BOX(h), ab.name);
	gtk_box_append(GTK_BOX(h), ab.rename);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Name", "What other devices call it", h));
	for (int i = 0; i < A_COUNT; i++)
		gtk_list_box_append(GTK_LIST_BOX(list), make_row(ABOUT[i], NULL, ab.value[i] = value_label()));
	GtkWidget *copy = gtk_button_new_with_label("Copy All This");
	gtk_widget_set_halign(copy, GTK_ALIGN_START);
	gtk_widget_set_margin_top(copy, 10);
	g_signal_connect(copy, "clicked", G_CALLBACK(on_copy), NULL);
	gtk_box_append(GTK_BOX(column), copy);

	add_heading(column, "Storage");
	ab.disks = new_list();
	gtk_box_append(GTK_BOX(column), ab.disks);
	add_heading(column, "What takes up space in your home folder");
	ab.home = new_list();
	gtk_widget_set_visible(ab.home, FALSE);
	gtk_box_append(GTK_BOX(column), ab.home);
	ab.scan = gtk_button_new_with_label("Look");
	gtk_widget_set_halign(ab.scan, GTK_ALIGN_START);
	gtk_widget_set_margin_top(ab.scan, 8);
	g_signal_connect(ab.scan, "clicked", G_CALLBACK(on_scan), NULL);
	gtk_box_append(GTK_BOX(column), ab.scan);
	g_signal_connect(scroll, "map", G_CALLBACK(on_about_map), NULL);
	return scroll;
}

// ---- searching a long list -------------------------------------------------------------------

typedef struct {
	GtkWidget *window, *list, *search;
	void (*pick)(const char *id);
} Picker;

static gboolean picker_shows(GtkListBoxRow *row, gpointer search) {
	g_autofree char *want = g_utf8_casefold(gtk_editable_get_text(GTK_EDITABLE(search)), -1);
	return strstr(g_object_get_data(G_OBJECT(row), "text"), want) != NULL;
}

static void on_picker_search(GtkEditable *e, gpointer list) {
	gtk_list_box_invalidate_filter(GTK_LIST_BOX(list));
}

static void on_picked(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
	Picker *p = data;
	g_autofree char *id = g_strdup(g_object_get_data(G_OBJECT(row), "id"));
	void (*pick)(const char *) = p->pick;
	gtk_window_close(GTK_WINDOW(p->window));
	pick(id);
}

static Picker *picker(const char *title, const char *text, void (*pick)(const char *)) {
	Dialog d = dialog_new(title, text);
	Picker *p = g_new0(Picker, 1);
	p->window = d.window;
	p->pick = pick;
	g_object_set_data_full(G_OBJECT(d.window), "picker", p, g_free);
	p->search = gtk_search_entry_new();
	gtk_box_append(GTK_BOX(d.column), p->search);
	GtkWidget *scroll = gtk_scrolled_window_new();
	gtk_widget_set_size_request(scroll, 440, 400);
	p->list = new_list();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), p->list);
	gtk_box_append(GTK_BOX(d.column), scroll);
	gtk_list_box_set_filter_func(GTK_LIST_BOX(p->list), picker_shows, p->search, NULL);
	g_signal_connect(p->search, "search-changed", G_CALLBACK(on_picker_search), p->list);
	g_signal_connect(p->list, "row-activated", G_CALLBACK(on_picked), p);
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	return p;
}

static void picker_add(Picker *p, const char *id, const char *title, const char *subtitle) {
	GtkWidget *row = make_row(title, subtitle, NULL);
	sidebar_forget_row(row);
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
	g_autofree char *all = g_strdup_printf("%s %s %s", title, subtitle ? subtitle : "", id);
	g_object_set_data_full(G_OBJECT(row), "text", g_utf8_casefold(all, -1), g_free);
	g_object_set_data_full(G_OBJECT(row), "id", g_strdup(id), g_free);
	gtk_list_box_append(GTK_LIST_BOX(p->list), row);
}

// ---- date and time ---------------------------------------------------------------------------

#define TD "org.freedesktop.timedate1"
#define TD_PATH "/org/freedesktop/timedate1"

static struct {
	GtkWidget *now, *ntp, *set, *zone;
	GtkWidget *window, *calendar, *hour, *minute;
	gboolean filling;
	guint tick;
} dt;

static void time_refresh(void);

static void on_time_done(GVariant *v, const char *error, gpointer _) {
	if (error && !strcasestr(error, "auth"))
		tell("That didn't work", error);
	time_refresh();
}

static char *zone_text(const char *zone) {
	const char *city = strrchr(zone, '/');
	g_autofree char *name = g_strdup(city ? city + 1 : zone);
	g_strdelimit(name, "_", ' ');
	g_autoptr(GTimeZone) tz = g_time_zone_new_identifier(zone);
	g_autoptr(GDateTime) t = tz ? g_date_time_new_now(tz) : NULL;
	g_autofree char *at = t ? g_date_time_format(t, "%:z, %H:%M") : NULL;
	return g_strdup_printf("%s%s%s%s", name, at ? " (UTC" : "", at ? at : "", at ? ")" : "");
}

static void on_time_props(GVariant *d, const char *error, gpointer _) {
	gboolean ntp = FALSE, can = FALSE;
	const char *zone = "";
	if (d) {
		g_variant_lookup(d, "NTP", "b", &ntp);
		g_variant_lookup(d, "CanNTP", "b", &can);
		g_variant_lookup(d, "Timezone", "&s", &zone);
	}
	dt.filling = TRUE;
	gtk_switch_set_active(GTK_SWITCH(dt.ntp), ntp);
	dt.filling = FALSE;
	gtk_widget_set_sensitive(dt.ntp, can);
	gtk_widget_set_sensitive(dt.set, d && !ntp);
	g_autofree char *t = *zone ? zone_text(zone) : g_strdup("Unknown");
	gtk_button_set_label(GTK_BUTTON(dt.zone), t);
	gtk_widget_set_sensitive(dt.zone, d != NULL);
}

static void time_refresh(void) {
	bus_properties(TD, TD_PATH, TD, on_time_props, NULL);
}

static void on_ntp(GObject *sw, GParamSpec *ps, gpointer _) {
	if (!dt.filling)
		bus_call(TD, TD_PATH, TD, "SetNTP", g_variant_new("(bb)", gtk_switch_get_active(GTK_SWITCH(sw)), TRUE), on_time_done, NULL);
}

static void zone_picked(const char *id) {
	bus_call(TD, TD_PATH, TD, "SetTimezone", g_variant_new("(sb)", id, TRUE), on_time_done, NULL);
}

static void on_zones(GVariant *v, const char *error, gpointer _) {
	if (!v) {
		tell("The time zones couldn't be listed", error);
		return;
	}
	Picker *p = picker("Time zone", NULL, zone_picked);
	g_autofree const char **zones = NULL;
	g_variant_get(v, "(^a&s)", &zones);
	for (const char **z = zones; *z; z++) {
		if (!strchr(*z, '/') || g_str_has_prefix(*z, "Etc/"))
			continue; // old names
		const char *city = strrchr(*z, '/');
		g_autofree char *name = g_strdup(city + 1), *area = g_strndup(*z, city - *z);
		g_strdelimit(name, "_", ' ');
		g_strdelimit(area, "_", ' ');
		picker_add(p, *z, name, area);
	}
	gtk_window_present(GTK_WINDOW(p->window));
}

static void on_zone(GtkButton *b, gpointer _) {
	bus_call(TD, TD_PATH, TD, "ListTimezones", NULL, on_zones, NULL);
}

static void on_set_ok(GtkButton *b, gpointer _) {
	g_autoptr(GDateTime) day = gtk_calendar_get_date(GTK_CALENDAR(dt.calendar));
	g_autoptr(GDateTime) t = g_date_time_new_local(g_date_time_get_year(day), g_date_time_get_month(day), g_date_time_get_day_of_month(day),
		gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(dt.hour)), gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(dt.minute)), 0);
	if (t)
		bus_call(TD, TD_PATH, TD, "SetTime", g_variant_new("(xbb)", g_date_time_to_unix(t) * G_USEC_PER_SEC, FALSE, TRUE), on_time_done, NULL);
	gtk_window_close(GTK_WINDOW(dt.window));
}

static void on_set(GtkButton *b, gpointer _) {
	Dialog d = dialog_new("Date and time", NULL);
	dt.window = d.window;
	dt.calendar = gtk_calendar_new();
	gtk_box_append(GTK_BOX(d.column), dt.calendar);
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	dt.hour = gtk_spin_button_new_with_range(0, 23, 1);
	dt.minute = gtk_spin_button_new_with_range(0, 59, 1);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(dt.hour), g_date_time_get_hour(now));
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(dt.minute), g_date_time_get_minute(now));
	gtk_box_append(GTK_BOX(h), dt.hour);
	gtk_box_append(GTK_BOX(h), gtk_label_new(":"));
	gtk_box_append(GTK_BOX(h), dt.minute);
	dialog_field(&d, "Time", h);
	dialog_button(&d, "Cancel", NULL, NULL, NULL);
	dialog_button(&d, "Set", "suggested-action", G_CALLBACK(on_set_ok), NULL);
	gtk_window_present(GTK_WINDOW(d.window));
}

static gboolean on_tick(gpointer _) {
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree char *t = g_date_time_format(now, "%A, %e %B %Y, %H:%M:%S");
	gtk_label_set_text(GTK_LABEL(dt.now), t);
	return G_SOURCE_CONTINUE;
}

static void on_time_map(GtkWidget *w, gpointer _) {
	on_tick(NULL);
	if (!dt.tick)
		dt.tick = g_timeout_add_seconds(1, on_tick, NULL);
	time_refresh();
}

static void on_time_unmap(GtkWidget *w, gpointer _) {
	g_clear_handle_id(&dt.tick, g_source_remove);
}

GtkWidget *datetime_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	add_heading(column, "Now");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("It is", NULL, dt.now = value_label()));
	dt.ntp = gtk_switch_new();
	g_signal_connect(dt.ntp, "notify::active", G_CALLBACK(on_ntp), NULL);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Set by itself", "From the internet", dt.ntp));
	dt.set = gtk_button_new_with_label("Set…");
	g_signal_connect(dt.set, "clicked", G_CALLBACK(on_set), NULL);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Date and time", "With “Set by itself” off", dt.set));
	dt.zone = gtk_button_new_with_label("…");
	g_signal_connect(dt.zone, "clicked", G_CALLBACK(on_zone), NULL);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Time zone", NULL, dt.zone));
	add_heading(column, "How it's shown");
	list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("In the top bar", "24-hour time, seconds, date format", link_button("Top Bar", "topbar")));
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("In apps", "From the formats", link_button("Region & Language", "region")));
	g_signal_connect(scroll, "map", G_CALLBACK(on_time_map), NULL);
	g_signal_connect(scroll, "unmap", G_CALLBACK(on_time_unmap), NULL);
	return scroll;
}

// ---- region and language ---------------------------------------------------------------------

#define LO "org.freedesktop.locale1"
#define LO_PATH "/org/freedesktop/locale1"

static const char *const FORMATS[] = {"LC_TIME", "LC_NUMERIC", "LC_MONETARY", "LC_MEASUREMENT", "LC_PAPER", "LC_ADDRESS", "LC_NAME", "LC_TELEPHONE",
	"LC_IDENTIFICATION"};

static struct {
	GtkWidget *lang, *format, *date, *number, *money, *note;
	GPtrArray *ids; // "ro_RO.UTF-8"
	gboolean filling;
} rg;

// "ro_RO.UTF-8" → "Romanian (Romania)", from the system's own description of it.
static char *locale_name(const char *id) {
	g_autofree char *base = g_strdup(id);
	char *dot = strchr(base, '.');
	const char *at = strchr(id, '@');
	if (dot)
		*dot = '\0';
	if (!strcmp(base, "C"))
		return g_strdup("None (C)");
	g_autofree char *file = g_strdup_printf("/usr/share/i18n/locales/%s%s", base, at ? at : "");
	g_autofree char *t = NULL;
	if (!g_file_get_contents(file, &t, NULL, NULL))
		return g_strdup(id);
	g_autoptr(GRegex) re = g_regex_new("^(language|territory)\\s+\"([^\"]*)\"", G_REGEX_MULTILINE, 0, NULL);
	g_autoptr(GMatchInfo) m = NULL;
	g_autofree char *lang = NULL, *land = NULL;
	for (g_regex_match(re, t, 0, &m); g_match_info_matches(m); g_match_info_next(m, NULL)) {
		g_autofree char *which = g_match_info_fetch(m, 1);
		char **to = !strcmp(which, "language") ? &lang : &land;
		g_free(*to);
		*to = g_match_info_fetch(m, 2);
	}
	if (!lang || !*lang)
		return g_strdup(id);
	return land && *land ? g_strdup_printf("%s (%s)%s", lang, land, at ? at : "") : g_strdup(lang);
}

static void preview(const char *id) {
	locale_t l = newlocale(LC_ALL_MASK, id, (locale_t)0);
	if (!l)
		return;
	char text[128];
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	strftime_l(text, sizeof text, "%x  %X", &tm, l);
	gtk_label_set_text(GTK_LABEL(rg.date), text);
	locale_t old = uselocale(l);
	snprintf(text, sizeof text, "%'.2f", 1234567.89);
	gtk_label_set_text(GTK_LABEL(rg.number), text);
	const struct lconv *c = localeconv();
	snprintf(text, sizeof text, c->p_cs_precedes ? "%2$s%3$s%1$'.2f" : "%1$'.2f%3$s%2$s", 1234.5, c->currency_symbol, c->p_sep_by_space == 1 ? " " : "");
	gtk_label_set_text(GTK_LABEL(rg.money), text);
	uselocale(old);
	freelocale(l);
}

static const char *picked(GtkWidget *dd) {
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	return i < rg.ids->len ? rg.ids->pdata[i] : NULL;
}

static void region_refresh(void);

static void on_locale_set(GVariant *v, const char *error, gpointer _) {
	if (v)
		gtk_widget_set_visible(rg.note, TRUE);
	else if (!strcasestr(error, "auth"))
		tell("That didn't work", error);
	region_refresh();
}

static void on_locale(GObject *dd, GParamSpec *ps, gpointer _) {
	const char *lang = picked(rg.lang), *format = picked(rg.format);
	if (rg.filling || !lang || !format)
		return;
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
	g_autofree char *l = g_strdup_printf("LANG=%s", lang);
	g_variant_builder_add(&b, "s", l);
	for (size_t i = 0; strcmp(lang, format) && i < G_N_ELEMENTS(FORMATS); i++) {
		g_autofree char *f = g_strdup_printf("%s=%s", FORMATS[i], format);
		g_variant_builder_add(&b, "s", f);
	}
	bus_call(LO, LO_PATH, LO, "SetLocale", g_variant_new("(asb)", &b, TRUE), on_locale_set, NULL);
}

static void region_select(const char *lang, const char *format) {
	rg.filling = TRUE;
	for (guint i = 0; i < rg.ids->len; i++) {
		if (!g_strcmp0(rg.ids->pdata[i], lang))
			gtk_drop_down_set_selected(GTK_DROP_DOWN(rg.lang), i);
		if (!g_strcmp0(rg.ids->pdata[i], format))
			gtk_drop_down_set_selected(GTK_DROP_DOWN(rg.format), i);
	}
	rg.filling = FALSE;
	preview(format);
}

static void on_locale_props(GVariant *d, const char *error, gpointer _) {
	g_autofree const char **list = NULL;
	g_autofree char *lang = NULL, *format = NULL;
	gboolean ok = d && g_variant_lookup(d, "Locale", "^a&s", &list);
	gtk_widget_set_sensitive(rg.lang, ok);
	gtk_widget_set_sensitive(rg.format, ok);
	for (const char **x = list; ok && *x; x++) {
		if (g_str_has_prefix(*x, "LANG=") && !lang)
			lang = g_strdup(*x + 5);
		if (g_str_has_prefix(*x, "LC_TIME=") && !format)
			format = g_strdup(*x + 8);
	}
	if (lang)
		region_select(lang, format ? format : lang);
}

static int by_text(const void *a, const void *b) {
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static void region_refresh(void) {
	g_autofree char *out = command_output((const char *const[]){"locale", "-a", NULL});
	g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);
	qsort(lines, g_strv_length(lines), sizeof *lines, by_text);
	g_ptr_array_set_size(rg.ids, 0);
	GtkStringList *a = gtk_string_list_new(NULL), *b = gtk_string_list_new(NULL);
	for (char **l = lines; *l; l++) {
		char *utf = strstr(*l, ".utf8");
		if (!utf || g_str_has_prefix(*l, "C."))
			continue;
		char *id = g_strdup_printf("%.*s.UTF-8%s", (int)(utf - *l), *l, utf + 5);
		g_autofree char *name = locale_name(id);
		g_ptr_array_add(rg.ids, id);
		gtk_string_list_append(a, name);
		gtk_string_list_append(b, name);
	}
	rg.filling = TRUE;
	gtk_drop_down_set_model(GTK_DROP_DOWN(rg.lang), G_LIST_MODEL(a));
	gtk_drop_down_set_model(GTK_DROP_DOWN(rg.format), G_LIST_MODEL(b));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(rg.lang), GTK_INVALID_LIST_POSITION);
	gtk_drop_down_set_selected(GTK_DROP_DOWN(rg.format), GTK_INVALID_LIST_POSITION);
	rg.filling = FALSE;
	g_object_unref(a);
	g_object_unref(b);
	bus_properties(LO, LO_PATH, LO, on_locale_props, NULL);
}

static void on_generated(GObject *src, GAsyncResult *res, gpointer button) {
	gboolean ok = g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, NULL);
	gtk_widget_set_sensitive(button, TRUE);
	gtk_button_set_label(GTK_BUTTON(button), "Add a Language…");
	int status = g_subprocess_get_if_exited(G_SUBPROCESS(src)) ? g_subprocess_get_exit_status(G_SUBPROCESS(src)) : 1;
	if (!ok && status != 126 && status != 127) // those: no password given
		tell("The language couldn't be added", "locale-gen didn't finish. Is the “locales” package installed?");
	region_refresh();
}

static GtkWidget *add_button;

static void locale_picked(const char *id) {
	if (!g_regex_match_simple("^[A-Za-z0-9_.@-]+$", id, 0, 0))
		return;
	g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE, NULL, "pkexec", "/bin/sh", "-c",
		"grep -qxF \"$1 UTF-8\" /etc/locale.gen || printf '%s UTF-8\\n' \"$1\" >>/etc/locale.gen; exec locale-gen", "sh", id, NULL);
	if (!p)
		return;
	gtk_widget_set_sensitive(add_button, FALSE);
	gtk_button_set_label(GTK_BUTTON(add_button), "Adding…");
	g_subprocess_wait_async(p, NULL, on_generated, add_button);
}

static void on_add(GtkButton *b, gpointer _) {
	g_autofree char *t = NULL;
	if (!g_file_get_contents("/usr/share/i18n/SUPPORTED", &t, NULL, NULL)) {
		tell("No languages to add", "The “locales” package isn't installed.");
		return;
	}
	Picker *p = picker("Add a language", "Apps show up in it if they have it.", locale_picked);
	g_auto(GStrv) lines = g_strsplit(t, "\n", -1);
	for (char **l = lines; *l; l++) {
		if (!g_str_has_suffix(*l, " UTF-8") || g_str_has_prefix(*l, "C."))
			continue;
		(*l)[strlen(*l) - 6] = '\0';
		if (g_ptr_array_find_with_equal_func(rg.ids, *l, g_str_equal, NULL))
			continue;
		g_autofree char *name = locale_name(*l);
		picker_add(p, *l, name, *l);
	}
	gtk_window_present(GTK_WINDOW(p->window));
}

static void on_region_map(GtkWidget *w, gpointer _) {
	region_refresh();
}

GtkWidget *region_page(void) {
	GtkWidget *column, *scroll = new_page(&column);
	rg.ids = g_ptr_array_new_with_free_func(g_free);
	add_heading(column, "Language");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	rg.lang = gtk_drop_down_new(NULL, NULL);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Language", "Apps and menus, for everyone on this computer", rg.lang));
	rg.format = gtk_drop_down_new(NULL, NULL);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Formats", "Dates, numbers, money, paper", rg.format));
	rg.note = add_note(column, "Counts from the next time you log in.");
	gtk_widget_set_visible(rg.note, FALSE);
	add_button = gtk_button_new_with_label("Add a Language…");
	gtk_widget_set_halign(add_button, GTK_ALIGN_START);
	gtk_widget_set_margin_top(add_button, 10);
	g_signal_connect(add_button, "clicked", G_CALLBACK(on_add), NULL);
	gtk_box_append(GTK_BOX(column), add_button);
	add_heading(column, "What the formats look like");
	list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Date and time", NULL, rg.date = value_label()));
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Numbers", NULL, rg.number = value_label()));
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Money", NULL, rg.money = value_label()));
	add_heading(column, "Typing");
	list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Keyboard layouts", NULL, link_button("Keyboard", "keyboard")));
	g_signal_connect(rg.lang, "notify::selected", G_CALLBACK(on_locale), NULL);
	g_signal_connect(rg.format, "notify::selected", G_CALLBACK(on_locale), NULL);
	g_signal_connect(scroll, "map", G_CALLBACK(on_region_map), NULL);
	return scroll;
}
