// lnome-settings: the Wallpaper page's "What it costs".
//
// Live, every 2 seconds while it's on screen:
//   - the wallpaper's CPU and memory (/proc), and what it reports about itself: how it's drawn,
//     frames a second, characters changed, and its own GPU time (lnome-wallpaper writes
//     $XDG_RUNTIME_DIR/lnome-wallpaper.stats for 5 seconds after each SIGUSR1);
//   - niri's CPU: everything on screen, the wallpaper included;
//   - each graphics card: busy and watts (NVIDIA through NVML, AMD and Intel through sysfs). A card
//     that's asleep is left asleep: asking it would wake it;
//   - the battery's draw while unplugged: the whole laptop.
// No GPU driver says how much of niri's GPU work is the wallpaper's, so "Measure" finds out the
// other way round: 8 seconds as it is, then 8 seconds with the wallpaper held still (SIGUSR2),
// and the difference.
#define _GNU_SOURCE // memmem
#include <gmodule.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ui.h"

// ---- processes ------------------------------------------------------------------------------

// A process of ours by name (for niri: the session one).
static int find_pid(const char *comm) {
	GDir *d = g_dir_open("/proc", 0, NULL);
	if (!d)
		return 0;
	int found = 0;
	const char *n;
	while ((n = g_dir_read_name(d))) {
		if (n[0] < '0' || n[0] > '9')
			continue;
		g_autofree char *p = g_build_filename("/proc", n, "comm", NULL);
		g_autofree char *c = NULL;
		if (!g_file_get_contents(p, &c, NULL, NULL) || strcmp(g_strchomp(c), comm))
			continue;
		GStatBuf st;
		g_autofree char *dir = g_build_filename("/proc", n, NULL);
		if (g_stat(dir, &st) != 0 || st.st_uid != getuid())
			continue;
		found = atoi(n);
		g_autofree char *cp = g_build_filename("/proc", n, "cmdline", NULL);
		g_autofree char *cmd = NULL;
		gsize len = 0;
		if (g_file_get_contents(cp, &cmd, &len, NULL) && memmem(cmd, len, "--session", 9))
			break;
	}
	g_dir_close(d);
	return found;
}

static guint64 proc_ticks(int pid) {
	g_autofree char *p = g_strdup_printf("/proc/%d/stat", pid);
	g_autofree char *s = NULL;
	if (!pid || !g_file_get_contents(p, &s, NULL, NULL))
		return 0;
	const char *rest = strrchr(s, ')'); // the name can contain spaces
	if (!rest)
		return 0;
	g_auto(GStrv) f = g_strsplit(rest + 2, " ", 0);
	if (g_strv_length(f) < 13)
		return 0;
	return g_ascii_strtoull(f[11], NULL, 10) + g_ascii_strtoull(f[12], NULL, 10); // utime + stime
}

static long proc_rss_mb(int pid) {
	g_autofree char *p = g_strdup_printf("/proc/%d/status", pid);
	g_autofree char *s = NULL;
	if (!g_file_get_contents(p, &s, NULL, NULL))
		return 0;
	const char *r = strstr(s, "VmRSS:");
	return r ? atol(r + 6) / 1024 : 0;
}

static char *read_line(const char *dir, const char *name) {
	g_autofree char *p = g_build_filename(dir, name, NULL);
	char *s = NULL;
	if (!g_file_get_contents(p, &s, NULL, NULL))
		return NULL;
	return g_strchomp(s);
}

// ---- graphics cards -------------------------------------------------------------------------

typedef struct {
	char *name;
	gboolean asleep;
	double busy, watts; // < 0: this card doesn't say
} GpuNow;

// NVIDIA's driver library, opened once if there is an NVIDIA card.
static struct {
	gboolean tried;
	int (*get_handle)(unsigned, void **);
	int (*get_power)(void *, unsigned *);
	int (*get_util)(void *, unsigned *);
	int (*get_name)(void *, char *, unsigned);
} nv;

static gboolean nvml(void) {
	if (nv.tried)
		return nv.get_handle != NULL;
	nv.tried = TRUE;
	GModule *m = g_module_open("libnvidia-ml.so.1", G_MODULE_BIND_LAZY | G_MODULE_BIND_LOCAL);
	int (*init)(void) = NULL;
	if (!m || !g_module_symbol(m, "nvmlInit_v2", (gpointer *)&init) ||
	    !g_module_symbol(m, "nvmlDeviceGetHandleByIndex_v2", (gpointer *)&nv.get_handle) ||
	    !g_module_symbol(m, "nvmlDeviceGetPowerUsage", (gpointer *)&nv.get_power) ||
	    !g_module_symbol(m, "nvmlDeviceGetUtilizationRates", (gpointer *)&nv.get_util) ||
	    !g_module_symbol(m, "nvmlDeviceGetName", (gpointer *)&nv.get_name) || init() != 0) {
		nv.get_handle = NULL;
		return FALSE;
	}
	return TRUE;
}

// Energy counters (µJ) seen last time, per hwmon directory: watts = their change over time.
static GHashTable *energy_seen;

static double hwmon_watts(const char *dev) {
	g_autofree char *hw = g_build_filename(dev, "hwmon", NULL);
	GDir *d = g_dir_open(hw, 0, NULL);
	if (!d)
		return -1;
	double w = -1;
	const char *n;
	while (w < 0 && (n = g_dir_read_name(d))) {
		g_autofree char *dir = g_build_filename(hw, n, NULL);
		g_autofree char *avg = read_line(dir, "power1_average");
		g_autofree char *in = avg ? NULL : read_line(dir, "power1_input");
		if (avg || in) {
			w = g_ascii_strtod(avg ? avg : in, NULL) / 1e6;
			break;
		}
		g_autofree char *e = read_line(dir, "energy1_input"); // Intel's discrete cards
		if (!e)
			continue;
		if (!energy_seen)
			energy_seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
		double uj = g_ascii_strtod(e, NULL), now = g_get_monotonic_time() / 1e6;
		double *last = g_hash_table_lookup(energy_seen, dir);
		if (last && now > last[1])
			w = (uj - last[0]) / 1e6 / (now - last[1]);
		double *v = g_new(double, 2);
		v[0] = uj, v[1] = now;
		g_hash_table_replace(energy_seen, g_strdup(dir), v);
	}
	g_dir_close(d);
	return w;
}

static void gpu_free(gpointer p) {
	GpuNow *g = p;
	g_free(g->name);
	g_free(g);
}

// Every card, now.
static GPtrArray *gpus_now(void) {
	GPtrArray *out = g_ptr_array_new_with_free_func(gpu_free);
	GDir *d = g_dir_open("/sys/class/drm", 0, NULL);
	if (!d)
		return out;
	const char *n;
	int nv_index = 0;
	while ((n = g_dir_read_name(d))) {
		if (!g_str_has_prefix(n, "card") || strchr(n, '-'))
			continue;
		g_autofree char *dev = g_build_filename("/sys/class/drm", n, "device", NULL);
		g_autofree char *vendor = read_line(dev, "vendor");
		g_autofree char *rt = g_build_filename(dev, "power", NULL);
		g_autofree char *status = read_line(rt, "runtime_status");
		if (!vendor)
			continue;
		GpuNow *g = g_new0(GpuNow, 1);
		g->busy = g->watts = -1;
		g->asleep = !g_strcmp0(status, "suspended");
		if (!strcmp(vendor, "0x10de")) {
			g->name = g_strdup("NVIDIA graphics");
			void *h = NULL;
			unsigned mw = 0, util[2] = {0, 0};
			char name[96];
			if (!g->asleep && nvml() && nv.get_handle(nv_index, &h) == 0) {
				if (nv.get_name(h, name, sizeof name) == 0)
					g->name = (g_free(g->name), g_strdup(name));
				if (nv.get_power(h, &mw) == 0)
					g->watts = mw / 1000.0;
				if (nv.get_util(h, util) == 0)
					g->busy = util[0];
			}
			nv_index++;
		} else {
			g->name = g_strdup(!strcmp(vendor, "0x1002") ? "AMD graphics" : !strcmp(vendor, "0x8086") ? "Intel graphics" : "Graphics");
			if (!g->asleep) {
				g_autofree char *busy = read_line(dev, "gpu_busy_percent");
				if (busy)
					g->busy = g_ascii_strtod(busy, NULL);
				g->watts = hwmon_watts(dev);
			}
		}
		g_ptr_array_add(out, g);
	}
	g_dir_close(d);
	return out;
}

// ---- battery --------------------------------------------------------------------------------

// What the laptop draws from its batteries now, in watts; < 0 when plugged in (or no battery).
static double battery_watts(void) {
	GDir *d = g_dir_open("/sys/class/power_supply", 0, NULL);
	if (!d)
		return -1;
	double w = -1;
	const char *n;
	while ((n = g_dir_read_name(d))) {
		g_autofree char *dir = g_build_filename("/sys/class/power_supply", n, NULL);
		g_autofree char *type = read_line(dir, "type");
		g_autofree char *status = read_line(dir, "status");
		if (g_strcmp0(type, "Battery") || g_strcmp0(status, "Discharging"))
			continue;
		g_autofree char *p = read_line(dir, "power_now");
		g_autofree char *i = p ? NULL : read_line(dir, "current_now");
		g_autofree char *v = p ? NULL : read_line(dir, "voltage_now");
		double here = p ? g_ascii_strtod(p, NULL) / 1e6 : i && v ? g_ascii_strtod(i, NULL) * g_ascii_strtod(v, NULL) / 1e12 : -1;
		if (here >= 0)
			w = MAX(w, 0) + here;
	}
	g_dir_close(d);
	return w;
}

// ---- what the wallpaper says about itself ---------------------------------------------------

typedef struct {
	char mode[16];
	double fps, cpu_ms, gpu_ms, damage;
	long cells;
	int cols, rows;
} WpStats;

static gboolean wp_stats(WpStats *s) {
	g_autofree char *path = g_build_filename(g_get_user_runtime_dir(), "lnome-wallpaper.stats", NULL);
	GStatBuf st;
	if (g_stat(path, &st) != 0 || time(NULL) - st.st_mtime > 3)
		return FALSE; // not written lately: an old lnome-wallpaper, or it just started
	g_autoptr(GKeyFile) kf = g_key_file_new();
	g_autofree char *text = NULL, *group = NULL;
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return FALSE;
	group = g_strconcat("[s]\n", text, NULL);
	if (!g_key_file_load_from_data(kf, group, -1, G_KEY_FILE_NONE, NULL))
		return FALSE;
	g_autofree char *mode = g_key_file_get_string(kf, "s", "mode", NULL);
	g_strlcpy(s->mode, mode ? mode : "", sizeof s->mode);
	s->fps = g_key_file_get_double(kf, "s", "fps", NULL);
	s->cpu_ms = g_key_file_get_double(kf, "s", "cpu_ms", NULL);
	s->gpu_ms = g_key_file_get_double(kf, "s", "gpu_ms", NULL);
	s->damage = g_key_file_get_double(kf, "s", "damage", NULL);
	s->cells = g_key_file_get_int64(kf, "s", "cells", NULL);
	s->cols = g_key_file_get_integer(kf, "s", "cols", NULL);
	s->rows = g_key_file_get_integer(kf, "s", "rows", NULL);
	return TRUE;
}

static char *describe(const WpStats *s) {
	if (!strcmp(s->mode, "text")) {
		long all = (long)s->cols * s->rows;
		g_autofree char *gpu = s->gpu_ms >= 0
			? g_strdup_printf(" Its own GPU work: %.2f ms a frame (%.1f%% of the card's time).", s->gpu_ms, s->gpu_ms * s->fps / 10.0)
			: g_strdup("");
		return g_strdup_printf("Text mode: the scene is worked out once per character, and niri redraws only the "
				       "characters that changed. %d × %d characters, %.0f frames a second, %ld changed a frame "
				       "(%.0f%%), %.0f%% of the screen redrawn.%s",
			s->cols, s->rows, s->fps, s->cells, all ? 100.0 * s->cells / all : 0.0, s->damage, gpu);
	}
	if (!strcmp(s->mode, "niri-cells"))
		return g_strdup_printf("niri works the scene out once per character or block, %.0f frames a second, and "
				       "keeps it: a window moving over the wallpaper costs no scene work. It's drawn along "
				       "with other programs' frames where it can be, and not at all while covered. That "
				       "work is part of the compositor's below.", s->fps);
	if (!strcmp(s->mode, "shader"))
		return g_strdup_printf("niri works out every pixel of the scene on the graphics card, the whole screen every "
				       "frame, %.0f frames a second. That work is part of the compositor's below.", s->fps);
	if (!strcmp(s->mode, "cpu"))
		return g_strdup_printf("Drawn by the wallpaper on the CPU: %.0f frames a second, %.1f ms each, %.0f%% of the "
				       "screen redrawn.", s->fps, s->cpu_ms, s->damage);
	if (!strcmp(s->mode, "video") || !strcmp(s->mode, "loop"))
		return g_strdup_printf("%s: %.0f frames a second, %.1f ms of CPU each, %.0f%% of the screen redrawn.",
			!strcmp(s->mode, "loop") ? "Animation, playing from memory (no decoding)" : "Video", s->fps, s->cpu_ms, s->damage);
	if (!strcmp(s->mode, "still"))
		return g_strdup("A still picture: no work after it's shown.");
	if (!strcmp(s->mode, "paused"))
		return g_strdup("Paused to save power (Quality and cost): no work.");
	if (!strcmp(s->mode, "hidden"))
		return g_strdup("Covered by windows: paused until it shows again.");
	if (!strcmp(s->mode, "held"))
		return g_strdup("Held still for the measurement.");
	return g_strdup("");
}

// ---- the box --------------------------------------------------------------------------------

typedef struct {
	gint64 t0;
	guint64 wp0, niri0;
	double gpu_busy, gpu_watts, bat;
	int n, n_busy, n_watts, n_bat;
	double wp_cpu, niri_cpu; // when done
} Sample;

static struct {
	GtkWidget *wp_value, *wp_row, *niri_value, *gpu_box, *bat_value, *bat_row, *button, *result;
	guint64 wp_ticks, niri_ticks;
	int wp_pid, niri_pid;
	gint64 when;
	// Measure: 0 = not measuring, 1 = as it is, 2 = held, settling, 3 = held
	int phase;
	Sample a, b;
	guint sampler, timer;
} wc;

static void set_subtitle(GtkWidget *row, const char *text) {
	GtkWidget *sub = g_object_get_data(G_OBJECT(row), "subtitle");
	if (GTK_IS_LABEL(sub))
		gtk_label_set_text(GTK_LABEL(sub), text);
}

static GtkWidget *value_label(void) {
	GtkWidget *l = gtk_label_new("…");
	gtk_label_set_xalign(GTK_LABEL(l), 1);
	gtk_widget_add_css_class(l, "numeric");
	return l;
}

static void show_gpus(GPtrArray *gpus) {
	GtkWidget *c;
	while ((c = gtk_widget_get_first_child(wc.gpu_box)))
		gtk_list_box_remove(GTK_LIST_BOX(wc.gpu_box), c);
	for (guint i = 0; i < gpus->len; i++) {
		GpuNow *g = gpus->pdata[i];
		g_autofree char *v = g->asleep ? g_strdup("asleep")
			: g->busy >= 0 && g->watts >= 0 ? g_strdup_printf("%.0f%% busy · %.1f W", g->busy, g->watts)
			: g->busy >= 0 ? g_strdup_printf("%.0f%% busy", g->busy)
			: g->watts >= 0 ? g_strdup_printf("%.1f W", g->watts) : g_strdup("doesn't say");
		GtkWidget *l = value_label();
		gtk_label_set_text(GTK_LABEL(l), v);
		g_autofree char *title = g_strdup_printf("Graphics card: %s", g->name);
		gtk_list_box_append(GTK_LIST_BOX(wc.gpu_box),
			make_row(title, g->asleep ? "Not in use, so it isn't woken up to be measured" : "Everything it does, for every program", l));
	}
	if (!gpus->len)
		gtk_list_box_append(GTK_LIST_BOX(wc.gpu_box), make_row("Graphics card", "No card found to read", NULL));
}

static gboolean update(gpointer _) {
	if (wc.phase)
		return G_SOURCE_CONTINUE;
	int wpid = find_pid("lnome-wallpaper"), npid = find_pid("niri");
	if (wpid)
		kill(wpid, SIGUSR1); // keep it reporting
	guint64 wt = proc_ticks(wpid), nt = proc_ticks(npid);
	gint64 now = g_get_monotonic_time();
	double secs = (now - wc.when) / 1e6, hz = (double)sysconf(_SC_CLK_TCK);
	gboolean ok = wpid == wc.wp_pid && npid == wc.niri_pid && secs > 0.5;
	if (!wpid) {
		gtk_label_set_text(GTK_LABEL(wc.wp_value), "not running");
		set_subtitle(wc.wp_row, "lnome-wallpaper isn't running");
	} else if (ok) {
		g_autofree char *v = g_strdup_printf("%.1f%% CPU · %ld MB", 100.0 * (double)(wt - wc.wp_ticks) / hz / secs, proc_rss_mb(wpid));
		gtk_label_set_text(GTK_LABEL(wc.wp_value), v);
		WpStats s;
		g_autofree char *d = wp_stats(&s) ? describe(&s) : g_strdup("Reading what it's doing…");
		set_subtitle(wc.wp_row, d);
	}
	if (ok && npid) {
		g_autofree char *v = g_strdup_printf("%.1f%% CPU", 100.0 * (double)(nt - wc.niri_ticks) / hz / secs);
		gtk_label_set_text(GTK_LABEL(wc.niri_value), v);
	}
	g_autoptr(GPtrArray) gpus = gpus_now();
	show_gpus(gpus);
	double bat = battery_watts();
	g_autofree char *bv = bat >= 0 ? g_strdup_printf("%.1f W", bat) : g_strdup("plugged in");
	gtk_label_set_text(GTK_LABEL(wc.bat_value), bv);
	set_subtitle(wc.bat_row, bat >= 0 ? "What the whole laptop draws now" : "Its draw shows while running on battery");
	wc.wp_pid = wpid, wc.niri_pid = npid, wc.wp_ticks = wt, wc.niri_ticks = nt, wc.when = now;
	return G_SOURCE_CONTINUE;
}

static void on_shown(GtkWidget *w, gpointer _) {
	if (!wc.timer)
		wc.timer = g_timeout_add_seconds(2, update, NULL);
}

static void on_hidden(GtkWidget *w, gpointer _) {
	g_clear_handle_id(&wc.timer, g_source_remove);
}

// ---- Measure --------------------------------------------------------------------------------

#define MEASURE_SECS 8
#define SETTLE_SECS 2

static void sample_start(Sample *s) {
	memset(s, 0, sizeof *s);
	s->t0 = g_get_monotonic_time();
	s->wp0 = proc_ticks(find_pid("lnome-wallpaper"));
	s->niri0 = proc_ticks(find_pid("niri"));
}

static void sample_end(Sample *s) {
	double secs = (g_get_monotonic_time() - s->t0) / 1e6, hz = (double)sysconf(_SC_CLK_TCK);
	s->wp_cpu = 100.0 * (double)(proc_ticks(find_pid("lnome-wallpaper")) - s->wp0) / hz / secs;
	s->niri_cpu = 100.0 * (double)(proc_ticks(find_pid("niri")) - s->niri0) / hz / secs;
}

static gboolean on_sample(gpointer _) {
	Sample *s = wc.phase == 1 ? &wc.a : wc.phase == 3 ? &wc.b : NULL;
	if (!s)
		return G_SOURCE_CONTINUE;
	g_autoptr(GPtrArray) gpus = gpus_now();
	for (guint i = 0; i < gpus->len; i++) {
		GpuNow *g = gpus->pdata[i];
		if (g->busy >= 0)
			s->gpu_busy += g->busy, s->n_busy++;
		if (g->watts >= 0)
			s->gpu_watts += g->watts, s->n_watts++;
	}
	double bat = battery_watts();
	if (bat >= 0)
		s->bat += bat, s->n_bat++;
	s->n++;
	return G_SOURCE_CONTINUE;
}

static char *compare(const char *what, double with, double without, const char *unit, int decimals) {
	return g_strdup_printf("%s: %.*f → %.*f %s (the wallpaper: %+.*f)\n", what, decimals, with, decimals, without, unit,
		decimals, with - without);
}

static gboolean measure_step(gpointer _) {
	int wpid = find_pid("lnome-wallpaper");
	if (wc.phase == 1) {
		sample_end(&wc.a);
		if (wpid)
			kill(wpid, SIGUSR2); // hold still for 12 seconds
		wc.phase = 2;
		gtk_label_set_text(GTK_LABEL(wc.result), "Measuring… now with the wallpaper held still");
		g_timeout_add_seconds(SETTLE_SECS, measure_step, NULL);
	} else if (wc.phase == 2) {
		sample_start(&wc.b);
		wc.phase = 3;
		g_timeout_add_seconds(MEASURE_SECS, measure_step, NULL);
	} else {
		sample_end(&wc.b);
		wc.phase = 0;
		g_source_remove(wc.sampler);
		wc.sampler = 0;
		gtk_widget_set_sensitive(wc.button, TRUE);
		Sample *a = &wc.a, *b = &wc.b;
		GString *r = g_string_new("Moving → held still, averaged over 8 seconds each:\n");
		g_autofree char *w = compare("The wallpaper itself", a->wp_cpu, b->wp_cpu, "% CPU", 1);
		g_autofree char *n = compare("Compositor (niri)", a->niri_cpu, b->niri_cpu, "% CPU", 1);
		g_string_append(r, w);
		g_string_append(r, n);
		if (a->n_busy && b->n_busy) {
			g_autofree char *g = compare("Graphics card", a->gpu_busy / a->n_busy, b->gpu_busy / b->n_busy, "% busy", 1);
			g_string_append(r, g);
		}
		if (a->n_watts && b->n_watts) {
			g_autofree char *g = compare("Graphics card", a->gpu_watts / a->n_watts, b->gpu_watts / b->n_watts, "W", 2);
			g_string_append(r, g);
		}
		if (a->n_bat && b->n_bat) {
			g_autofree char *g = compare("Battery, whole laptop", a->bat / a->n_bat, b->bat / b->n_bat, "W", 1);
			g_string_append(r, g);
		} else {
			g_string_append(r, "Battery: plugged in, so no reading. Unplug to see the whole laptop's watts.\n");
		}
		g_string_append(r, "Other windows redrawing count too: a difference smaller than a few tenths may be chance. "
				   "Measure again to see.");
		gtk_label_set_text(GTK_LABEL(wc.result), r->str);
		g_string_free(r, TRUE);
	}
	return G_SOURCE_REMOVE;
}

static void on_measure(GtkButton *button, gpointer _) {
	if (wc.phase || !find_pid("lnome-wallpaper"))
		return;
	gtk_widget_set_sensitive(wc.button, FALSE);
	gtk_label_set_text(GTK_LABEL(wc.result), "Measuring… first as it is. Keep the screen still for 18 seconds");
	sample_start(&wc.a);
	wc.phase = 1;
	wc.sampler = g_timeout_add(500, on_sample, NULL);
	g_timeout_add_seconds(MEASURE_SECS, measure_step, NULL);
}

void wallpaper_cost(GtkWidget *column) {
	add_heading(column, "What it costs");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	wc.wp_value = value_label();
	wc.wp_row = make_row("Wallpaper", "Measuring…", wc.wp_value);
	gtk_list_box_append(GTK_LIST_BOX(list), wc.wp_row);
	wc.niri_value = value_label();
	gtk_list_box_append(GTK_LIST_BOX(list),
		make_row("Compositor (niri)", "Everything on screen, the wallpaper's frames included. Every frame costs it "
					      "about the same, however little changed: fewer frames is what saves", wc.niri_value));
	wc.bat_value = value_label();
	wc.bat_row = make_row("Battery", "…", wc.bat_value);
	gtk_list_box_append(GTK_LIST_BOX(list), wc.bat_row);

	wc.gpu_box = new_list();
	gtk_box_append(GTK_BOX(column), wc.gpu_box);

	GtkWidget *mlist = new_list();
	gtk_box_append(GTK_BOX(column), mlist);
	wc.button = gtk_button_new_with_label("Measure");
	gtk_widget_set_valign(wc.button, GTK_ALIGN_CENTER);
	g_signal_connect(wc.button, "clicked", G_CALLBACK(on_measure), NULL);
	gtk_list_box_append(GTK_LIST_BOX(mlist),
		make_row("The wallpaper's share",
			"No graphics driver says which of the compositor's work is the wallpaper's. This compares 8 seconds as "
			"it is with 8 seconds of it held still",
			wc.button));
	wc.result = gtk_label_new("CPU is in percent of one core.");
	gtk_label_set_xalign(GTK_LABEL(wc.result), 0);
	gtk_label_set_wrap(GTK_LABEL(wc.result), TRUE);
	gtk_label_set_selectable(GTK_LABEL(wc.result), TRUE);
	gtk_widget_add_css_class(wc.result, "dim-label");
	GtkWidget *rrow = gtk_list_box_row_new();
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(rrow), FALSE);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(rrow), wc.result);
	gtk_widget_set_margin_start(wc.result, 12);
	gtk_widget_set_margin_end(wc.result, 12);
	gtk_widget_set_margin_top(wc.result, 8);
	gtk_widget_set_margin_bottom(wc.result, 8);
	gtk_list_box_append(GTK_LIST_BOX(mlist), rrow);
	g_signal_connect(wc.wp_value, "map", G_CALLBACK(on_shown), NULL);
	g_signal_connect(wc.wp_value, "unmap", G_CALLBACK(on_hidden), NULL);
}
