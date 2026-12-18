// lnome-media: tells lnome-shell what's playing, for the now-playing pill and the notification menu.
// The shell starts it only while one of them is on, and it ends when the shell closes its input.
//
//   out:  {"title":…}   the song, one JSON object a line, whenever something changes ({} = nothing)
//         =0a1f…        the visualiser's bars, two hex digits each
//         !             the volume couldn't be changed: the player has none
//   in:   media.h's commands, and
//         bars <frames a second> <how many>    the visualiser on; "bars 0 0": off (and not listening)
#include "media.h"
#include "spectrum.h"

#include <glib-unix.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static GMainLoop *loop;
static Media *media;
static Spectrum *spectrum;
static guint bars_id;
static int n_bars;

static void json_str(GString *s, const char *key, const char *v) {
	g_autofree char *valid = g_utf8_make_valid(v ? v : "", -1);
	g_string_append_printf(s, "\"%s\":\"", key);
	for (const unsigned char *p = (const unsigned char *)valid; *p; p++) {
		if (*p == '"' || *p == '\\')
			g_string_append_c(s, '\\'), g_string_append_c(s, *p);
		else if (*p < 0x20)
			g_string_append_printf(s, "\\u%04x", *p);
		else
			g_string_append_c(s, *p);
	}
	g_string_append(s, "\",");
}

static void on_media(const MediaState *m, gpointer _) {
	static char *last;
	GString *s = g_string_new("{");
	if (m->present) {
		json_str(s, "app", m->app);
		json_str(s, "title", m->title);
		json_str(s, "artist", m->artist);
		json_str(s, "album", m->album);
		json_str(s, "art", m->art);
		if (m->has_color)
			g_string_append_printf(s, "\"color\":[%d,%d,%d],", m->color[0], m->color[1], m->color[2]);
		g_string_append_printf(s,
			"\"playing\":%s,\"length\":%lld,\"position\":%lld,\"rate\":%d,\"toggle\":%s,\"next\":%s,\"prev\":%s,"
			"\"seek\":%s,\"shuffle\":%d,\"loop\":%d,\"players\":%d,\"volume\":%d",
			m->playing ? "true" : "false", (long long)m->length, (long long)media_position(m), (int)(m->rate * 100),
			m->can_toggle ? "true" : "false", m->can_next ? "true" : "false", m->can_prev ? "true" : "false",
			m->can_seek ? "true" : "false", m->shuffle, m->loop, m->players, m->volume);
	}
	g_string_append(s, "}");
	if (g_strcmp0(last, s->str)) {
		puts(s->str);
		fflush(stdout);
	}
	g_free(last);
	last = g_string_free(s, FALSE);
}

static void on_no_volume(gpointer _) {
	puts("!");
	fflush(stdout);
}

static gboolean on_bars(gpointer _) {
	static gboolean silent;
	float b[SPECTRUM_MAX];
	gboolean any = spectrum_read(spectrum, b, n_bars);
	if (!any && silent)
		return G_SOURCE_CONTINUE; // said so already
	silent = !any;
	putchar('=');
	for (int i = 0; i < n_bars; i++)
		printf("%02x", (int)(b[i] * 255));
	putchar('\n');
	fflush(stdout);
	return G_SOURCE_CONTINUE;
}

static void set_bars(int fps, int n) {
	g_clear_handle_id(&bars_id, g_source_remove);
	if (fps <= 0 || n <= 0) {
		g_clear_pointer(&spectrum, spectrum_free);
		return;
	}
	n_bars = MIN(n, SPECTRUM_MAX);
	if (!spectrum)
		spectrum = spectrum_new();
	if (spectrum)
		bars_id = g_timeout_add(1000 / (guint)MIN(fps, 120), on_bars, NULL);
}

static gboolean on_input(GIOChannel *ch, GIOCondition cond, gpointer _) {
	g_autofree char *line = NULL;
	gsize end = 0;
	GIOStatus st = g_io_channel_read_line(ch, &line, NULL, &end, NULL);
	if (st == G_IO_STATUS_AGAIN)
		return G_SOURCE_CONTINUE;
	if (st != G_IO_STATUS_NORMAL || !line) {
		g_main_loop_quit(loop);
		return G_SOURCE_REMOVE;
	}
	line[end] = 0;
	int fps, n;
	if (sscanf(line, "bars %d %d", &fps, &n) == 2)
		set_bars(fps, n);
	else
		media_command(media, line);
	return G_SOURCE_CONTINUE;
}

int main(void) {
	g_setenv("GIO_USE_VFS", "local", TRUE); // only plain files: no need for gvfs
	loop = g_main_loop_new(NULL, FALSE);
	media = media_new(on_media, NULL);
	media_on_no_volume(media, on_no_volume);
	GIOChannel *in = g_io_channel_unix_new(STDIN_FILENO);
	g_io_add_watch(in, G_IO_IN | G_IO_HUP | G_IO_ERR, on_input, NULL);
	g_main_loop_run(loop);
	return 0;
}
