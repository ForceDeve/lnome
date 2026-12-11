// lnome-nightlight: Night Light. Warms the screens' colours in the evening (lnome Settings → Displays).
//
// Runs all the time (one per display) and sleeps almost always: it looks at [nightlight] in
// ~/.config/lnome/settings.ini when that changes, and at the clock every 30 s. With "sun" the sun's
// times come from the time zone's city (zone.tab has where it is), so nothing asks where you are.
//
//   lnome-nightlight --plan    what it would do now, and the sun's times
#define _GNU_SOURCE
#include <fcntl.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "gamma-client-protocol.h"

#define DAYLIGHT 6500    // K: the screens untouched
#define FADE_MIN 30.0    // minutes it takes to come and go with the clock
#define STEP_MS 40       // smooth changes otherwise
#define STEP_K 120
#define PREVIEW_S 4

typedef struct {
	struct wl_output *wl;
	struct zwlr_gamma_control_v1 *ctl;
	guint32 name, size;
	gboolean failed;
} Output;

static struct {
	struct wl_display *display;
	struct zwlr_gamma_control_manager_v1 *manager;
	GPtrArray *outputs; // Output*
	GMainLoop *loop;
	GFileMonitor *monitor;
	char *path, *night_path;

	gboolean on;
	char *schedule;
	int from, to; // minutes
	int warm;     // K
	double lat, lon;
	gboolean place;

	int now;             // K, on the screens
	gint64 preview;      // until then, as if it were on (monotonic)
	guint step, reload;
	gboolean loaded;
} S;

// ---- colour ----------------------------------------------------------------------------------

// The colour of a black body, against daylight's (Tanner Helland's fit).
static void white(double k, double rgb[3]) {
	double t = k / 100;
	rgb[0] = 1;
	rgb[1] = t <= 66 ? 0.390081578769 * log(t) - 0.631841443788 : 1;
	rgb[2] = t >= 66 ? 1 : t <= 19 ? 0 : 0.543206789110 * log(t - 10) - 1.196254089141;
	for (int i = 0; i < 3; i++)
		rgb[i] = CLAMP(rgb[i], 0, 1);
}

static void paint(Output *o) {
	if (!o->ctl || !o->size)
		return;
	gsize bytes = (gsize)o->size * 3 * sizeof(guint16);
	int fd = memfd_create("lnome-nightlight", MFD_CLOEXEC);
	if (fd < 0)
		return;
	guint16 *t = ftruncate(fd, bytes) ? MAP_FAILED : mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (t != MAP_FAILED) {
		double rgb[3], day[3];
		white(S.now, rgb);
		white(DAYLIGHT, day);
		for (int c = 0; c < 3; c++)
			for (guint i = 0; i < o->size; i++)
				t[c * o->size + i] = (guint16)(65535.0 * i / (o->size - 1) * MIN(1, rgb[c] / day[c]));
		munmap(t, bytes);
		zwlr_gamma_control_v1_set_gamma(o->ctl, fd);
	}
	close(fd);
}

static void on_size(void *data, struct zwlr_gamma_control_v1 *ctl, guint32 size) {
	Output *o = data;
	o->size = size >= 2 ? size : 0;
	paint(o);
}

static void on_failed(void *data, struct zwlr_gamma_control_v1 *ctl) {
	Output *o = data;
	zwlr_gamma_control_v1_destroy(o->ctl); // can't, or another program has it
	o->ctl = NULL;
	o->size = 0;
	o->failed = TRUE;
}

static const struct zwlr_gamma_control_v1_listener gamma_events = {.gamma_size = on_size, .failed = on_failed};

// The screens as S.now says.
static void show(void) {
	if (!S.manager)
		return;
	for (guint i = 0; i < S.outputs->len; i++) {
		Output *o = S.outputs->pdata[i];
		if (S.now >= DAYLIGHT) {
			if (o->ctl) { // niri puts the colours back
				zwlr_gamma_control_v1_destroy(o->ctl);
				o->ctl = NULL;
				o->size = 0;
			}
			o->failed = FALSE;
		} else if (o->ctl) {
			paint(o);
		} else if (!o->failed) {
			o->ctl = zwlr_gamma_control_manager_v1_get_gamma_control(S.manager, o->wl);
			zwlr_gamma_control_v1_add_listener(o->ctl, &gamma_events, o);
		}
	}
	wl_display_flush(S.display);
}

// ---- the sun ---------------------------------------------------------------------------------

// "+4426+02606", or with seconds: degrees north and east.
static gboolean parse_place(const char *s, double *lat, double *lon) {
	const char *second = strpbrk(s + 1, "+-");
	if (!second)
		return FALSE;
	const char *part[2] = {s, second};
	gsize len[2] = {second - s - 1, strlen(second) - 1};
	double out[2];
	for (int i = 0; i < 2; i++) {
		int deg = i ? 3 : 2;
		gboolean secs = len[i] == (gsize)deg + 4;
		if (len[i] != (gsize)deg + 2 && !secs)
			return FALSE;
		g_autofree char *d = g_strndup(part[i] + 1, deg), *m = g_strndup(part[i] + 1 + deg, 2), *c = secs ? g_strndup(part[i] + 3 + deg, 2) : NULL;
		out[i] = (atoi(d) + atoi(m) / 60.0 + (c ? atoi(c) : 0) / 3600.0) * (*part[i] == '-' ? -1 : 1);
	}
	*lat = out[0];
	*lon = out[1];
	return TRUE;
}

static void find_place(void) {
	S.place = FALSE;
	g_autofree char *link = g_file_read_link("/etc/localtime", NULL);
	const char *zone = link ? strstr(link, "zoneinfo/") : NULL;
	g_autofree char *tz = NULL;
	if (zone)
		zone += strlen("zoneinfo/");
	else if (g_file_get_contents("/etc/timezone", &tz, NULL, NULL))
		zone = g_strstrip(tz);
	if (!zone)
		return;
	for (const char *const *f = (const char *const[]){"/usr/share/zoneinfo/zone.tab", "/usr/share/zoneinfo/zone1970.tab", NULL}; *f && !S.place; f++) {
		g_autofree char *t = NULL;
		if (!g_file_get_contents(*f, &t, NULL, NULL))
			continue;
		g_auto(GStrv) lines = g_strsplit(t, "\n", -1);
		for (char **l = lines; *l; l++) {
			g_auto(GStrv) w = g_strsplit(*l, "\t", 4);
			if (**l != '#' && g_strv_length(w) >= 3 && !strcmp(g_strstrip(w[2]), zone)) {
				S.place = parse_place(w[1], &S.lat, &S.lon);
				break;
			}
		}
	}
}

// Minutes after midnight, here; 18:00 and 6:00 where there's no telling.
static void sun(GDateTime *now, double *rise, double *set) {
	*rise = 6 * 60;
	*set = 18 * 60;
	if (!S.place)
		return;
	const double rad = G_PI / 180;
	double g = 2 * G_PI / 365 * (g_date_time_get_day_of_year(now) - 1 + 0.5);
	double eq = 229.18 * (0.000075 + 0.001868 * cos(g) - 0.032077 * sin(g) - 0.014615 * cos(2 * g) - 0.040849 * sin(2 * g));
	double decl = 0.006918 - 0.399912 * cos(g) + 0.070257 * sin(g) - 0.006758 * cos(2 * g) + 0.000907 * sin(2 * g) - 0.002697 * cos(3 * g) +
		0.00148 * sin(3 * g);
	double c = cos(90.833 * rad) / (cos(S.lat * rad) * cos(decl)) - tan(S.lat * rad) * tan(decl);
	double tz = (double)g_date_time_get_utc_offset(now) / G_TIME_SPAN_MINUTE;
	double noon = 720 - 4 * S.lon - eq + tz;
	if (c >= 1) { // no sunrise today
		*rise = 23 * 60 + 59;
		*set = 0;
		return;
	}
	if (c <= -1) { // no sunset
		*rise = 0;
		*set = 24 * 60;
		return;
	}
	double half = 4 * acos(c) / rad;
	*rise = fmod(noon - half + 1440, 1440);
	*set = fmod(noon + half + 1440, 1440);
}

// ---- when ------------------------------------------------------------------------------------

// How warm by the clock: 0 not at all, 1 fully. `from` → `to`, possibly over midnight.
static double warmth(double now, double from, double to) {
	double len = fmod(to - from + 1440, 1440), in = fmod(now - from + FADE_MIN / 2 + 1440, 1440);
	if (len == 0)
		return 0;
	double fade = MIN(FADE_MIN, len);
	if (in > len + fade)
		return 0;
	return CLAMP(MIN(in / fade, (len + fade - in) / fade), 0, 1);
}

static int target(void) {
	if (!S.on)
		return DAYLIGHT;
	if (g_get_monotonic_time() < S.preview)
		return S.warm;
	if (!strcmp(S.schedule, "always"))
		return S.warm;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	double t = g_date_time_get_hour(now) * 60 + g_date_time_get_minute(now) + g_date_time_get_second(now) / 60.0;
	double from = S.from, to = S.to;
	if (!strcmp(S.schedule, "sun"))
		sun(now, &to, &from);
	return (int)(DAYLIGHT + (S.warm - DAYLIGHT) * warmth(t, from, to));
}

static gboolean on_step(gpointer _) {
	int want = target();
	if (S.now == want) {
		S.step = 0;
		return G_SOURCE_REMOVE;
	}
	S.now = abs(want - S.now) <= STEP_K ? want : S.now + (want > S.now ? STEP_K : -STEP_K);
	show();
	return G_SOURCE_CONTINUE;
}

static void tell_night(void);

static gboolean look(gpointer _) {
	tell_night();
	int want = target();
	if (!S.step && abs(want - S.now) >= (want == DAYLIGHT || want == S.warm ? 1 : 10))
		S.step = g_timeout_add(STEP_MS, on_step, NULL);
	return G_SOURCE_CONTINUE;
}

// Says whether it's night, in a file: lnome-settings switches the theme and the wallpaper with it.
static void tell_night(void) {
	static int told = -1;
	int night = 0;
	if (S.on) {
		g_autoptr(GDateTime) now = g_date_time_new_now_local();
		double t = g_date_time_get_hour(now) * 60 + g_date_time_get_minute(now), from = S.from, to = S.to;
		if (!strcmp(S.schedule, "sun"))
			sun(now, &to, &from);
		night = !strcmp(S.schedule, "always") || warmth(t, from, to) >= 0.5;
	}
	if (night == told || !S.night_path)
		return;
	told = night;
	g_autoptr(GError) err = NULL;
	if (!g_file_set_contents(S.night_path, night ? "1" : "0", 1, &err))
		g_printerr("lnome-nightlight: %s\n", err->message);
}

static gboolean look_once(gpointer _) {
	look(NULL);
	return G_SOURCE_REMOVE;
}

// ---- settings --------------------------------------------------------------------------------

static int minutes(GKeyFile *kf, const char *key, int def) {
	g_autofree char *v = g_key_file_get_string(kf, "nightlight", key, NULL);
	int h, m;
	return v && sscanf(v, "%d:%d", &h, &m) == 2 ? CLAMP(h, 0, 23) * 60 + CLAMP(m, 0, 59) : def;
}

static void load(void) {
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_key_file_load_from_file(kf, S.path, G_KEY_FILE_NONE, NULL);
	int old = S.warm;
	S.on = g_key_file_get_boolean(kf, "nightlight", "enabled", NULL);
	g_free(S.schedule);
	S.schedule = g_key_file_get_string(kf, "nightlight", "schedule", NULL);
	if (!S.schedule)
		S.schedule = g_strdup("sun");
	S.from = minutes(kf, "from", 20 * 60);
	S.to = minutes(kf, "to", 6 * 60);
	int warm = g_key_file_get_integer(kf, "nightlight", "temperature", NULL);
	S.warm = warm ? CLAMP(warm, 1700, 6000) : 3700;
	if (S.loaded && S.on && S.warm != old) { // the slider is being moved
		S.preview = g_get_monotonic_time() + PREVIEW_S * G_USEC_PER_SEC;
		g_timeout_add_seconds(PREVIEW_S + 1, look_once, NULL);
	}
	S.loaded = TRUE;
}

static gboolean on_reload(gpointer _) {
	S.reload = 0;
	load();
	find_place(); // the time zone may have changed since
	look(NULL);
	return G_SOURCE_REMOVE;
}

static void on_changed(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent e, gpointer _) {
	if (!S.reload)
		S.reload = g_timeout_add(100, on_reload, NULL);
}

// ---- wayland ---------------------------------------------------------------------------------

static void on_global(void *data, struct wl_registry *r, guint32 name, const char *iface, guint32 version) {
	if (!strcmp(iface, zwlr_gamma_control_manager_v1_interface.name)) {
		S.manager = wl_registry_bind(r, name, &zwlr_gamma_control_manager_v1_interface, 1);
	} else if (!strcmp(iface, wl_output_interface.name)) {
		Output *o = g_new0(Output, 1);
		o->name = name;
		o->wl = wl_registry_bind(r, name, &wl_output_interface, 1);
		g_ptr_array_add(S.outputs, o);
		if (S.manager && S.now < DAYLIGHT)
			show(); // plugged in now
	}
}

static void on_global_gone(void *data, struct wl_registry *r, guint32 name) {
	for (guint i = 0; i < S.outputs->len; i++) {
		Output *o = S.outputs->pdata[i];
		if (o->name != name)
			continue;
		if (o->ctl)
			zwlr_gamma_control_v1_destroy(o->ctl);
		wl_output_destroy(o->wl);
		g_ptr_array_remove_index(S.outputs, i);
		g_free(o);
		return;
	}
}

static const struct wl_registry_listener registry_events = {.global = on_global, .global_remove = on_global_gone};

static gboolean on_wayland(int fd, GIOCondition cond, gpointer _) {
	if ((cond & (G_IO_HUP | G_IO_ERR)) || wl_display_dispatch(S.display) < 0) {
		g_main_loop_quit(S.loop); // the session ended
		return G_SOURCE_REMOVE;
	}
	wl_display_flush(S.display);
	return G_SOURCE_CONTINUE;
}

// One per display.
static gboolean only_one(void) {
	const char *display = g_getenv("WAYLAND_DISPLAY");
	g_autofree char *base = g_path_get_basename(display && *display ? display : "wayland-0");
	g_autofree char *name = g_strdup_printf("lnome-nightlight-%s.lock", base);
	g_autofree char *path = g_build_filename(g_get_user_runtime_dir(), name, NULL);
	g_autofree char *night = g_strdup_printf("lnome-night-%s", base);
	S.night_path = g_build_filename(g_get_user_runtime_dir(), night, NULL);
	int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600); // stays open
	return fd < 0 || flock(fd, LOCK_EX | LOCK_NB) == 0;
}

int main(int argc, char **argv) {
	S.path = g_build_filename(g_get_user_config_dir(), "lnome", "settings.ini", NULL);
	S.now = DAYLIGHT;
	load();
	find_place();
	if (argc > 1 && !strcmp(argv[1], "--plan")) {
		g_autoptr(GDateTime) now = g_date_time_new_now_local();
		double rise, set;
		sun(now, &rise, &set);
		g_print("%s, %s; sunrise %02d:%02d, sunset %02d:%02d%s; now %d K\n", S.on ? "on" : "off", S.schedule, (int)rise / 60, (int)rise % 60,
			(int)set / 60, (int)set % 60, S.place ? "" : " (guessed)", target());
		return 0;
	}
	if (!only_one())
		return 0;
	S.outputs = g_ptr_array_new();
	S.display = wl_display_connect(NULL);
	if (!S.display) {
		g_printerr("lnome-nightlight: no Wayland display\n");
		return 1;
	}
	wl_registry_add_listener(wl_display_get_registry(S.display), &registry_events, NULL);
	wl_display_roundtrip(S.display);
	if (!S.manager) // the theme and the wallpaper can still change
		g_printerr("lnome-nightlight: the compositor can't change the screens' colours\n");
	S.loop = g_main_loop_new(NULL, FALSE);
	g_autoptr(GFile) file = g_file_new_for_path(S.path);
	S.monitor = g_file_monitor_file(file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
	if (S.monitor)
		g_signal_connect(S.monitor, "changed", G_CALLBACK(on_changed), NULL);
	g_unix_fd_add(wl_display_get_fd(S.display), G_IO_IN | G_IO_HUP | G_IO_ERR, on_wayland, NULL);
	g_timeout_add_seconds(30, look, NULL);
	look(NULL);
	wl_display_flush(S.display);
	g_main_loop_run(S.loop);
	return 0;
}
