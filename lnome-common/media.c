// See media.h. Each player is asked for all it has whenever it says something changed (they differ
// a lot in what they tell by themselves); the cover is fetched and made small in the background.
#include "media.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <utime.h>

#define BUS "org.freedesktop.DBus"
#define PREFIX "org.mpris.MediaPlayer2"
#define OBJECT "/org/mpris/MediaPlayer2"
#define PROPS "org.freedesktop.DBus.Properties"
#define KEEP_ART 12

typedef struct {
	Media *m;
	char *name; // on the bus
	guint subs[2];
	guint ask_id;
	GCancellable *cancel;
	char *app, *title, *artist, *album, *art_url, *track;
	gboolean playing, can_toggle, can_next, can_prev, can_seek;
	gint64 length, position, stamp;
	double rate;
	int shuffle, loop;
	gint64 since; // when it last started playing; 1: before this was running
	gboolean early;
	double volume;       // what it says, 0..1; -1: it has none
	double volume_want;  // what it was told and hasn't confirmed; -1: nothing
	gint64 volume_at;    // when it was told
	gboolean volume_own; // it doesn't obey: its sound in PipeWire instead, at
	int level;           // this, in %; -1: not looked up
} Player;

struct Media {
	void (*changed)(const MediaState *, gpointer);
	gpointer data;
	GDBusConnection *bus;
	GCancellable *cancel;
	guint names_sub;
	GPtrArray *players; // Player*
	Player *current;
	MediaState state;
	// The cover in `state`, and the one being made.
	char *art_url;
	GCancellable *art_cancel;
	gboolean no_browsers;
	void (*no_volume)(gpointer);
	// The current player's sounds in PipeWire.
	struct {
		gboolean busy; // being looked up
		Player *of;
		GArray *ids;    // guint
		gint64 at;      // when they were looked up
		int set, delta; // to do once found; set -1: no
		gboolean asked; // there's something to do
	} sound;
};

static void update(Media *m);
static void sound_volume(Media *m, int set, int delta);

// ---- the cover --------------------------------------------------------------------------------

typedef struct {
	char *url, *out;
	guint8 color[3];
	gboolean has_color;
} Art;

static void art_free(gpointer p) {
	Art *a = p;
	g_free(a->url);
	g_free(a->out);
	g_free(a);
}

static char *art_dir(void) {
	return g_build_filename(g_get_user_runtime_dir(), "lnome-art", NULL); // memory, gone at logout
}

static int newest_first(gconstpointer a, gconstpointer b) {
	GStatBuf x, y;
	if (g_stat(*(char *const *)a, &x) || g_stat(*(char *const *)b, &y))
		return 0;
	return (y.st_mtime > x.st_mtime) - (y.st_mtime < x.st_mtime);
}

static void art_prune(const char *dir) {
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(g_free);
	const char *name;
	while (d && (name = g_dir_read_name(d)))
		g_ptr_array_add(all, g_build_filename(dir, name, NULL));
	if (all->len <= KEEP_ART)
		return;
	g_ptr_array_sort(all, newest_first);
	for (guint i = KEEP_ART; i < all->len; i++)
		g_unlink(g_ptr_array_index(all, i));
}

// The colour there's most of, strong ones counting more than greys.
static gboolean main_color(GdkPixbuf *p, guint8 out[3]) {
	int w = gdk_pixbuf_get_width(p), h = gdk_pixbuf_get_height(p), n = gdk_pixbuf_get_n_channels(p);
	int stride = gdk_pixbuf_get_rowstride(p);
	const guint8 *px = gdk_pixbuf_read_pixels(p);
	double sum[24][4] = {0};
	for (int y = 0; y < h; y += 4)
		for (int x = 0; x < w; x += 4) {
			const guint8 *c = px + y * stride + x * n;
			double r = c[0] / 255.0, g = c[1] / 255.0, b = c[2] / 255.0;
			double hi = fmax(r, fmax(g, b)), lo = fmin(r, fmin(g, b)), d = hi - lo;
			if (d < 0.08 || hi < 0.12)
				continue;
			double hue = hi == r ? (g - b) / d : hi == g ? 2 + (b - r) / d : 4 + (r - g) / d;
			int bin = (int)((hue < 0 ? hue + 6 : hue) * 4) % 24;
			double weight = d * d * hi;
			sum[bin][0] += r * weight, sum[bin][1] += g * weight, sum[bin][2] += b * weight, sum[bin][3] += weight;
		}
	int best = 0;
	for (int i = 1; i < 24; i++)
		if (sum[i][3] > sum[best][3])
			best = i;
	if (sum[best][3] < 1)
		return FALSE; // black and white
	double c[3], hi = 0;
	for (int i = 0; i < 3; i++) {
		c[i] = sum[best][i] / sum[best][3];
		hi = fmax(hi, c[i]);
	}
	for (int i = 0; i < 3; i++) // bright enough to see on black
		out[i] = (guint8)(CLAMP(c[i] / hi * fmax(hi, 0.85), 0, 1) * 255);
	return TRUE;
}

static void art_thread(GTask *task, gpointer src, gpointer data, GCancellable *cancel) {
	Art *a = data;
	g_autofree char *dir = art_dir();
	g_mkdir_with_parents(dir, 0700);
	g_autofree char *path = g_str_has_prefix(a->url, "file://") ? g_filename_from_uri(a->url, NULL, NULL)
		: a->url[0] == '/'										? g_strdup(a->url)
																: NULL;
	GStatBuf st = {0};
	if (path && g_stat(path, &st)) {
		g_task_return_boolean(task, FALSE);
		return;
	}
	// Browsers may use a file again for the next song.
	g_autofree char *id = g_strdup_printf("%s %lld %lld", a->url, (long long)st.st_mtime, (long long)st.st_size);
	g_autofree char *sum = g_compute_checksum_for_string(G_CHECKSUM_MD5, id, -1);
	g_autofree char *file = g_strconcat(sum, ".png", NULL);
	a->out = g_build_filename(dir, file, NULL);
	if (g_file_test(a->out, G_FILE_TEST_EXISTS)) {
		g_autoptr(GdkPixbuf) p = gdk_pixbuf_new_from_file(a->out, NULL);
		if (p) {
			g_utime(a->out, NULL);
			a->has_color = main_color(p, a->color);
			g_task_return_boolean(task, TRUE);
			return;
		}
	}

	// tmp files are named for this process: another one may be making the same cover.
	g_autofree char *tmp = g_strdup_printf("%s/.%s.%d", dir, sum, (int)getpid());
	g_autofree char *fetched = NULL;
	if (g_str_has_prefix(a->url, "https://") || g_str_has_prefix(a->url, "http://")) {
		fetched = g_strconcat(tmp, ".dl", NULL);
		const char *argv[] = {"curl", "-sfL", "--proto", "=http,https", "--max-time", "15", "--max-filesize", "8000000", "-o",
			fetched, "--", a->url, NULL};
		int status = 1;
		if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, &status, NULL) || status) {
			g_unlink(fetched);
			g_task_return_boolean(task, FALSE);
			return;
		}
	} else if (g_str_has_prefix(a->url, "data:image/")) {
		const char *comma = strstr(a->url, ";base64,");
		gsize n = 0;
		g_autofree guchar *bytes = comma ? g_base64_decode(comma + 8, &n) : NULL;
		fetched = g_strconcat(tmp, ".dl", NULL);
		if (!bytes || !g_file_set_contents(fetched, (char *)bytes, (gssize)n, NULL)) {
			g_task_return_boolean(task, FALSE);
			return;
		}
	}
	const char *from = fetched ? fetched : path;
	int w = 0, h = 0;
	gboolean ok = FALSE;
	if (from && gdk_pixbuf_get_file_info(from, &w, &h) && w > 0 && h > 0) {
		// The middle square, no bigger than shown.
		double k = fmin(1.0, (double)MEDIA_ART / MIN(w, h));
		g_autoptr(GdkPixbuf) p =
			gdk_pixbuf_new_from_file_at_scale(from, MAX(1, (int)ceil(w * k)), MAX(1, (int)ceil(h * k)), TRUE, NULL);
		if (p) {
			int pw = gdk_pixbuf_get_width(p), ph = gdk_pixbuf_get_height(p), side = MIN(pw, ph);
			g_autoptr(GdkPixbuf) sq = gdk_pixbuf_new_subpixbuf(p, (pw - side) / 2, (ph - side) / 2, side, side);
			a->has_color = main_color(sq, a->color);
			ok = gdk_pixbuf_save(sq, tmp, "png", NULL, "compression", "1", NULL) && !g_rename(tmp, a->out);
		}
	}
	if (fetched)
		g_unlink(fetched);
	if (ok)
		art_prune(dir);
	else
		g_unlink(tmp);
	g_task_return_boolean(task, ok);
}

static void on_art(GObject *src, GAsyncResult *res, gpointer data) {
	GTask *task = G_TASK(res);
	if (g_cancellable_is_cancelled(g_task_get_cancellable(task)))
		return; // another song since; `data` may be gone
	Media *m = data;
	Art *a = g_task_get_task_data(task);
	g_clear_object(&m->art_cancel);
	gboolean ok = g_task_propagate_boolean(task, NULL);
	g_free(m->state.art);
	m->state.art = ok ? g_strdup(a->out) : NULL;
	m->state.has_color = ok && a->has_color;
	memcpy(m->state.color, a->color, 3);
	m->changed(&m->state, m->data);
}

static void art_want(Media *m, const char *url) {
	if (!g_strcmp0(url, m->art_url))
		return;
	if (m->art_cancel)
		g_cancellable_cancel(m->art_cancel);
	g_clear_object(&m->art_cancel);
	g_free(m->art_url);
	m->art_url = g_strdup(url);
	if (!url || !*url) {
		g_clear_pointer(&m->state.art, g_free);
		m->state.has_color = FALSE;
		return;
	}
	// The last one stays until this one is ready: no blink between songs.
	m->art_cancel = g_cancellable_new();
	Art *a = g_new0(Art, 1);
	a->url = g_strdup(url);
	GTask *task = g_task_new(NULL, m->art_cancel, on_art, m);
	g_task_set_return_on_cancel(task, FALSE);
	g_task_set_task_data(task, a, art_free);
	g_task_run_in_thread(task, art_thread);
	g_object_unref(task);
}

// ---- the players ------------------------------------------------------------------------------

static void set_str(char **to, const char *v) {
	g_free(*to);
	*to = g_strdup(v ? v : "");
}

static gint64 number(GVariant *v) {
	// "x" in the standard; players send all sorts.
	if (!v)
		return 0;
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64))
		return g_variant_get_int64(v);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT64))
		return (gint64)MIN(g_variant_get_uint64(v), (guint64)G_MAXINT64);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32))
		return g_variant_get_int32(v);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32))
		return g_variant_get_uint32(v);
	if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
		return (gint64)CLAMP(g_variant_get_double(v), 0, 1e15);
	return 0;
}

static gint64 lookup_number(GVariant *dict, const char *key) {
	g_autoptr(GVariant) v = g_variant_lookup_value(dict, key, NULL);
	return number(v);
}

static void read_player(Player *p, GVariant *props) {
	const char *s = NULL;
	gboolean was = p->playing;
	p->playing = g_variant_lookup(props, "PlaybackStatus", "&s", &s) && !strcmp(s, "Playing");
	if (p->playing && !was)
		p->since = p->early ? 1 : g_get_monotonic_time();
	p->early = FALSE;
	gboolean can_play = FALSE, can_pause = FALSE, control = TRUE, b;
	g_variant_lookup(props, "CanPlay", "b", &can_play);
	g_variant_lookup(props, "CanPause", "b", &can_pause);
	g_variant_lookup(props, "CanControl", "b", &control);
	p->can_toggle = control && (p->playing ? can_pause : can_play);
	p->can_next = g_variant_lookup(props, "CanGoNext", "b", &b) && b && control;
	p->can_prev = g_variant_lookup(props, "CanGoPrevious", "b", &b) && b && control;
	p->can_seek = g_variant_lookup(props, "CanSeek", "b", &b) && b && control;
	p->shuffle = g_variant_lookup(props, "Shuffle", "b", &b) && control ? b : -1;
	p->loop = !control || !g_variant_lookup(props, "LoopStatus", "&s", &s) ? -1
		: !strcmp(s, "Track")											   ? 1
		: !strcmp(s, "Playlist")										   ? 2
																		   : 0;
	p->rate = 1;
	g_variant_lookup(props, "Rate", "d", &p->rate);
	p->position = MAX(0, lookup_number(props, "Position"));
	p->volume = -1;
	if (control)
		g_variant_lookup(props, "Volume", "d", &p->volume);
	if (p->volume_want >= 0) {
		if (fabs(p->volume - p->volume_want) < 0.03)
			p->volume_want = -1;
		else if (g_get_monotonic_time() - p->volume_at > 350000)
			p->volume_own = TRUE; // it had the time
	}
	p->stamp = g_get_monotonic_time();

	g_autoptr(GVariant) meta = g_variant_lookup_value(props, "Metadata", G_VARIANT_TYPE_VARDICT);
	const char *title = NULL, *album = NULL, *art = NULL, *url = NULL, *track = NULL;
	g_autofree const char **artists = NULL;
	if (meta) {
		g_variant_lookup(meta, "xesam:title", "&s", &title);
		g_variant_lookup(meta, "xesam:album", "&s", &album);
		g_variant_lookup(meta, "xesam:url", "&s", &url);
		g_variant_lookup(meta, "mpris:artUrl", "&s", &art);
		if (!g_variant_lookup(meta, "mpris:trackid", "&o", &track))
			g_variant_lookup(meta, "mpris:trackid", "&s", &track);
		g_variant_lookup(meta, "xesam:artist", "^a&s", &artists);
	}
	g_autofree char *name = NULL;
	if ((!title || !*title) && url && *url) { // a file without tags
		g_autofree char *base = g_path_get_basename(url);
		name = g_uri_unescape_string(base, NULL);
		title = name;
	}
	g_autofree char *artist = artists ? g_strjoinv(", ", (char **)artists) : NULL;
	set_str(&p->title, title);
	set_str(&p->artist, artist);
	set_str(&p->album, album);
	set_str(&p->art_url, art);
	set_str(&p->track, track);
	p->length = meta ? MAX(0, lookup_number(meta, "mpris:length")) : 0;
}

static void on_props(GObject *src, GAsyncResult *res, gpointer data) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	if (g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return; // the player went; `data` with it
	Player *p = data;
	if (!v)
		return;
	g_autoptr(GVariant) props = g_variant_get_child_value(v, 0);
	read_player(p, props);
	if (p->volume_own && p->volume_want >= 0) {
		int to = (int)lround(p->volume_want * 100);
		p->volume_want = -1;
		if (p == p->m->current)
			sound_volume(p->m, to, 0);
	}
	update(p->m);
}

static gboolean ask(gpointer data) {
	Player *p = data;
	p->ask_id = 0;
	g_dbus_connection_call(p->m->bus, p->name, OBJECT, PROPS, "GetAll", g_variant_new("(s)", PREFIX ".Player"),
		G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, p->cancel, on_props, p);
	return G_SOURCE_REMOVE;
}

static void ask_soon(Player *p) {
	if (!p->ask_id) // they tell a song's parts one by one
		p->ask_id = g_timeout_add(60, ask, p);
}

static void on_signal(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name,
	GVariant *params, gpointer data) {
	ask_soon(data);
}

static void on_identity(GObject *src, GAsyncResult *res, gpointer data) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	if (g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED) || !v)
		return;
	Player *p = data;
	g_autoptr(GVariant) props = g_variant_get_child_value(v, 0);
	const char *s = NULL;
	if (g_variant_lookup(props, "Identity", "&s", &s) && *s) {
		set_str(&p->app, s);
		update(p->m);
	}
}

static void player_free(gpointer data) {
	Player *p = data;
	g_cancellable_cancel(p->cancel);
	g_object_unref(p->cancel);
	g_clear_handle_id(&p->ask_id, g_source_remove);
	for (size_t i = 0; i < G_N_ELEMENTS(p->subs); i++)
		g_dbus_connection_signal_unsubscribe(p->m->bus, p->subs[i]);
	g_free(p->name);
	g_free(p->app);
	g_free(p->title);
	g_free(p->artist);
	g_free(p->album);
	g_free(p->art_url);
	g_free(p->track);
	g_free(p);
}

static gboolean is_browser(const Player *p) {
	static const char *const names[] = {"chromium", "chrome", "google-chrome", "firefox", "brave", "microsoft-edge", "edge",
		"opera", "vivaldi", "librewolf", "zen", "helium", "epiphany", "falkon", "plasma-browser-integration"};
	const char *name = p->name + strlen(PREFIX ".");
	size_t n = strcspn(name, ".");
	for (size_t i = 0; i < G_N_ELEMENTS(names); i++)
		if (strlen(names[i]) == n && !g_ascii_strncasecmp(name, names[i], n))
			return TRUE;
	return FALSE;
}

static void add_player(Media *m, const char *name, gboolean early) {
	// playerctld only repeats the others.
	if (!g_str_has_prefix(name, PREFIX ".") || !strcmp(name, PREFIX ".playerctld"))
		return;
	for (guint i = 0; i < m->players->len; i++)
		if (!strcmp(((Player *)g_ptr_array_index(m->players, i))->name, name))
			return;
	Player *p = g_new0(Player, 1);
	p->m = m;
	p->name = g_strdup(name);
	p->app = g_strdup(name + strlen(PREFIX "."));
	p->shuffle = p->loop = p->level = -1;
	p->volume = p->volume_want = -1;
	p->volume_own = is_browser(p);
	p->early = early;
	p->cancel = g_cancellable_new();
	p->subs[0] = g_dbus_connection_signal_subscribe(m->bus, name, PROPS, "PropertiesChanged", OBJECT, PREFIX ".Player",
		G_DBUS_SIGNAL_FLAGS_NONE, on_signal, p, NULL);
	p->subs[1] = g_dbus_connection_signal_subscribe(m->bus, name, PREFIX ".Player", "Seeked", OBJECT, NULL,
		G_DBUS_SIGNAL_FLAGS_NONE, on_signal, p, NULL);
	g_ptr_array_add(m->players, p);
	ask(p);
	g_dbus_connection_call(m->bus, name, OBJECT, PROPS, "GetAll", g_variant_new("(s)", PREFIX), G_VARIANT_TYPE("(a{sv})"),
		G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, p->cancel, on_identity, p);
}

static void on_name(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *signal,
	GVariant *params, gpointer data) {
	Media *m = data;
	const char *name, *old, *new;
	g_variant_get(params, "(&s&s&s)", &name, &old, &new);
	if (*old) {
		for (guint i = 0; i < m->players->len; i++) {
			Player *p = g_ptr_array_index(m->players, i);
			if (strcmp(p->name, name))
				continue;
			if (m->current == p)
				m->current = NULL;
			if (m->sound.of == p)
				m->sound.of = NULL;
			g_ptr_array_remove_index(m->players, i);
			update(m);
			break;
		}
	}
	if (*new)
		add_player(m, name, FALSE);
}

static void on_names(GObject *src, GAsyncResult *res, gpointer data) {
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
	if (g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED) || !v)
		return;
	g_autofree const char **names = NULL;
	g_variant_get(v, "(^a&s)", &names);
	for (const char **n = names; *n; n++)
		add_player(data, *n, TRUE);
}

// ---- which one, and telling -------------------------------------------------------------------

static gboolean has_song(const Player *p) {
	return p->title && *p->title && !(p->m->no_browsers && is_browser(p));
}

// The one shown stays until another starts playing.
static Player *pick(Media *m) {
	Player *best = m->current && has_song(m->current) ? m->current : NULL;
	for (guint i = 0; i < m->players->len; i++) {
		Player *p = g_ptr_array_index(m->players, i);
		if (!has_song(p) || p == best)
			continue;
		// (Two from before this was running: the same one everywhere.)
		if (!best || (p->playing && (p->since > best->since || (p->since == best->since && strcmp(p->name, best->name) < 0))))
			best = p;
	}
	return best;
}

static void update(Media *m) {
	Player *p = m->current = pick(m);
	MediaState *s = &m->state;
	s->present = p != NULL;
	s->players = 0;
	for (guint i = 0; i < m->players->len; i++)
		s->players += has_song(g_ptr_array_index(m->players, i));
	set_str(&s->app, p ? p->app : NULL);
	set_str(&s->title, p ? p->title : NULL);
	set_str(&s->artist, p ? p->artist : NULL);
	set_str(&s->album, p ? p->album : NULL);
	if (p) {
		s->playing = p->playing;
		s->length = p->length, s->position = p->position, s->stamp = p->stamp, s->rate = p->rate;
		s->can_toggle = p->can_toggle, s->can_next = p->can_next, s->can_prev = p->can_prev;
		s->can_seek = p->can_seek && p->length > 0;
		s->shuffle = p->shuffle, s->loop = p->loop;
		double v = p->volume_want >= 0 ? p->volume_want : p->volume;
		s->volume = p->volume_own || v < 0 ? p->level : (int)lround(CLAMP(v, 0, 1) * 100);
	} else {
		s->playing = FALSE;
		s->volume = -1;
	}
	art_want(m, p ? p->art_url : NULL);
	m->changed(s, m->data);
}

gint64 media_position(const MediaState *s) {
	gint64 at = s->position;
	if (s->playing)
		at += (gint64)((g_get_monotonic_time() - s->stamp) * s->rate);
	return s->length > 0 ? CLAMP(at, 0, s->length) : MAX(at, 0);
}

const MediaState *media_state(Media *m) {
	return &m->state;
}

static void call(Media *m, const char *iface, const char *method, GVariant *args) {
	g_dbus_connection_call(m->bus, m->current->name, OBJECT, iface, method, args, NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000,
		NULL, NULL, NULL);
}

static void set_prop(Media *m, const char *name, GVariant *v) {
	call(m, PROPS, "Set", g_variant_new("(ssv)", PREFIX ".Player", name, v));
	ask_soon(m->current);
}

// ---- the volume -------------------------------------------------------------------------------

// Whether a sound (its program's name in PipeWire) is this player's.
static gboolean sounds_like(const Player *p, const char *name) {
	if (!name || !*name)
		return FALSE;
	const char *bus = p->name + strlen(PREFIX ".");
	g_autofree char *id = g_ascii_strdown(bus, (gssize)strcspn(bus, "."));
	g_autofree char *app = g_ascii_strdown(p->app, -1), *it = g_ascii_strdown(name, -1);
	return strstr(it, id) || !strcmp(it, app) || (strlen(it) > 3 && strstr(app, it));
}

static void sound_set(Media *m) {
	Player *p = m->current;
	int to = CLAMP((m->sound.set >= 0 ? m->sound.set : p->level) + m->sound.delta, 0, 100);
	gboolean asked = m->sound.asked;
	m->sound.set = -1, m->sound.delta = 0, m->sound.asked = FALSE;
	if (!asked)
		return;
	p->level = to;
	g_autofree char *percent = g_strdup_printf("%d%%", to);
	for (guint i = 0; i < m->sound.ids->len; i++) {
		g_autofree char *id = g_strdup_printf("%u", g_array_index(m->sound.ids, guint, i));
		g_autoptr(GSubprocess) s = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
			"pactl", "set-sink-input-volume", id, percent, NULL);
	}
}

static void on_sounds(GObject *src, GAsyncResult *res, gpointer data) {
	g_autoptr(GError) err = NULL;
	g_autofree char *out = NULL;
	gboolean ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, &out, NULL, &err);
	if (g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	Media *m = data;
	Player *p = m->current;
	m->sound.busy = FALSE;
	g_array_set_size(m->sound.ids, 0);
	if (!p || p != m->sound.of) { // another one by now
		m->sound.set = -1, m->sound.delta = 0, m->sound.asked = FALSE;
		return;
	}
	// "Sink Input #12", and indented under it its volume and its program.
	g_auto(GStrv) lines = g_strsplit(ok && out ? out : "", "\n", -1);
	guint id = 0;
	int level = -1, found = -1;
	for (char **l = lines; *l; l++) {
		const char *at;
		if (sscanf(*l, "Sink Input #%u", &id) == 1) {
			level = -1;
		} else if ((at = strstr(*l, "\tVolume:")) && (at = strchr(at, '/'))) {
			level = atoi(at + 1);
		} else if ((at = strstr(*l, "application.name = \"")) || (at = strstr(*l, "application.process.binary = \""))) {
			g_autofree char *name = g_strdup(strchr(at, '"') + 1);
			name[strcspn(name, "\"")] = 0;
			if (id && sounds_like(p, name)) {
				g_array_append_val(m->sound.ids, id);
				found = MAX(found, level);
				id = 0; // not twice
			}
		}
	}
	m->sound.at = g_get_monotonic_time();
	if (!m->sound.ids->len) {
		gboolean asked = m->sound.asked;
		m->sound.set = -1, m->sound.delta = 0, m->sound.asked = FALSE;
		if (asked && m->no_volume)
			m->no_volume(m->data);
		return;
	}
	p->level = CLAMP(found, 0, 100);
	sound_set(m);
	update(m);
}

static void sound_find(Media *m) {
	if (m->sound.busy)
		return;
	m->sound.of = m->current;
	g_autoptr(GSubprocessLauncher) l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	g_subprocess_launcher_setenv(l, "LC_ALL", "C", TRUE);
	g_autoptr(GSubprocess) s = g_subprocess_launcher_spawn(l, NULL, "pactl", "list", "sink-inputs", NULL);
	if (!s) {
		if (m->sound.asked && m->no_volume)
			m->no_volume(m->data);
		m->sound.set = -1, m->sound.delta = 0, m->sound.asked = FALSE;
		return;
	}
	m->sound.busy = TRUE;
	g_subprocess_communicate_utf8_async(s, NULL, m->cancel, on_sounds, m);
}

// The player's sound in PipeWire to `set` % (-1: as it is) and `delta` more.
static void sound_volume(Media *m, int set, int delta) {
	if (set >= 0)
		m->sound.set = set, m->sound.delta = 0;
	m->sound.delta += delta;
	m->sound.asked = TRUE;
	// They come and go with the songs: looked up again after a while.
	if (!m->sound.busy && m->sound.of == m->current && m->sound.ids->len && m->current->level >= 0
		&& g_get_monotonic_time() - m->sound.at < 3 * G_USEC_PER_SEC) {
		sound_set(m);
		update(m);
	} else {
		sound_find(m);
	}
}

static void set_volume(Media *m, const char *how) {
	Player *p = m->current;
	int n = atoi(how + (*how == '=' || *how == '+' || *how == '-'));
	int set = *how == '=' ? CLAMP(n, 0, 100) : -1, delta = *how == '=' ? 0 : *how == '-' ? -n : n;
	if (p->volume_own || p->volume < 0) {
		sound_volume(m, set, delta);
		return;
	}
	double now = p->volume_want >= 0 ? p->volume_want : p->volume;
	p->volume_want = CLAMP(set >= 0 ? set / 100.0 : now + delta / 100.0, 0, 1);
	p->volume_at = g_get_monotonic_time();
	call(m, PROPS, "Set", g_variant_new("(ssv)", PREFIX ".Player", "Volume", g_variant_new_double(p->volume_want)));
	g_clear_handle_id(&p->ask_id, g_source_remove);
	p->ask_id = g_timeout_add(400, ask, p); // did it?
	update(m);
}

void media_on_no_volume(Media *m, void (*none)(gpointer)) {
	m->no_volume = none;
}

void media_command(Media *m, const char *command) {
	Player *p = m->current;
	if (g_str_has_prefix(command, "browsers ")) {
		gboolean no = command[9] == '0';
		if (no != m->no_browsers) {
			m->no_browsers = no;
			update(m);
		}
		return;
	}
	if (!p)
		return;
	if (!strcmp(command, "toggle")) {
		call(m, PREFIX ".Player", "PlayPause", NULL);
	} else if (!strcmp(command, "next")) {
		call(m, PREFIX ".Player", "Next", NULL);
	} else if (!strcmp(command, "prev")) {
		call(m, PREFIX ".Player", "Previous", NULL);
	} else if (g_str_has_prefix(command, "seek ")) {
		gint64 to = CLAMP(g_ascii_strtoll(command + 5, NULL, 10), 0, p->length);
		if (p->track && g_variant_is_object_path(p->track))
			call(m, PREFIX ".Player", "SetPosition", g_variant_new("(ox)", p->track, to));
		else
			call(m, PREFIX ".Player", "Seek", g_variant_new("(x)", to - media_position(&m->state)));
		// Shown there at once; the player says if not.
		p->position = m->state.position = to;
		p->stamp = m->state.stamp = g_get_monotonic_time();
		m->changed(&m->state, m->data);
		ask_soon(p);
	} else if (!strcmp(command, "shuffle") && p->shuffle >= 0) {
		set_prop(m, "Shuffle", g_variant_new_boolean(!p->shuffle));
	} else if (!strcmp(command, "loop") && p->loop >= 0) {
		set_prop(m, "LoopStatus", g_variant_new_string(p->loop == 0 ? "Playlist" : p->loop == 2 ? "Track" : "None"));
	} else if (g_str_has_prefix(command, "volume ")) {
		set_volume(m, command + 7);
	} else if (!strcmp(command, "level")) {
		if (p->volume_own || p->volume < 0)
			sound_find(m);
	} else if (!strcmp(command, "raise")) {
		call(m, PREFIX, "Raise", NULL);
	} else if (!strcmp(command, "player")) {
		guint at = 0;
		g_ptr_array_find(m->players, p, &at);
		for (guint i = 1; i < m->players->len; i++) {
			Player *q = g_ptr_array_index(m->players, (at + i) % m->players->len);
			if (has_song(q)) {
				q->since = g_get_monotonic_time(); // ahead of the others from now on
				m->current = q;
				update(m);
				break;
			}
		}
	}
}

static void on_bus(GObject *src, GAsyncResult *res, gpointer data) {
	g_autoptr(GError) err = NULL;
	GDBusConnection *bus = g_bus_get_finish(res, &err);
	if (!bus) {
		if (!g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_warning("no session bus: %s", err->message);
		return;
	}
	Media *m = data;
	m->bus = bus;
	m->names_sub = g_dbus_connection_signal_subscribe(bus, BUS, BUS, "NameOwnerChanged", "/org/freedesktop/DBus", PREFIX,
		G_DBUS_SIGNAL_FLAGS_MATCH_ARG0_NAMESPACE, on_name, m, NULL);
	g_dbus_connection_call(bus, BUS, "/org/freedesktop/DBus", BUS, "ListNames", NULL, G_VARIANT_TYPE("(as)"),
		G_DBUS_CALL_FLAGS_NONE, 3000, m->cancel, on_names, m);
}

Media *media_new(void (*changed)(const MediaState *, gpointer), gpointer data) {
	Media *m = g_new0(Media, 1);
	m->changed = changed;
	m->data = data;
	m->players = g_ptr_array_new_with_free_func(player_free);
	m->cancel = g_cancellable_new();
	m->state.shuffle = m->state.loop = m->state.volume = -1;
	m->sound.ids = g_array_new(FALSE, FALSE, sizeof(guint));
	m->sound.set = -1;
	g_bus_get(G_BUS_TYPE_SESSION, m->cancel, on_bus, m);
	return m;
}

void media_free(Media *m) {
	if (!m)
		return;
	g_cancellable_cancel(m->cancel);
	g_object_unref(m->cancel);
	if (m->art_cancel)
		g_cancellable_cancel(m->art_cancel);
	g_clear_object(&m->art_cancel);
	if (m->names_sub)
		g_dbus_connection_signal_unsubscribe(m->bus, m->names_sub);
	g_ptr_array_unref(m->players);
	g_array_unref(m->sound.ids);
	g_clear_object(&m->bus);
	g_free(m->state.app);
	g_free(m->state.title);
	g_free(m->state.artist);
	g_free(m->state.album);
	g_free(m->state.art);
	g_free(m->art_url);
	g_free(m);
}
