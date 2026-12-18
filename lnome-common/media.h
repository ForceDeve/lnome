// What's playing: the music players on the session bus (MPRIS), one of them at a time, with its cover
// ready to show. Used by lnome-media (for lnome-shell) and by desktop widgets.
//
//   Media *m = media_new(on_change, data);     // needs a running GMainLoop
//   media_command(m, "next");
//   media_free(m);
//
// Costs nothing between changes: it only listens for the players' signals.
#pragma once

#include <glib.h>

typedef struct {
	gboolean present; // FALSE: no player, or one with nothing in it; the rest is empty
	gboolean playing;
	char *app;        // the player's name
	char *title, *artist, *album;
	char *art;        // a square PNG of at most MEDIA_ART px, or NULL
	guint8 color[3];  // the cover's main colour, bright enough for a dark background
	gboolean has_color;
	gint64 length;    // µs, 0: unknown (radio)
	gint64 position;  // µs, when `stamp` (g_get_monotonic_time) was; see media_position
	gint64 stamp;
	double rate;
	gboolean can_toggle, can_next, can_prev, can_seek;
	int shuffle;      // -1: it can't; 0, 1
	int loop;         // -1: it can't; 0: no, 1: this song, 2: the list
	int players;      // how many there are
	int volume;       // the player's own, 0..100; -1: not known (see "level")
} MediaState;

#define MEDIA_ART 360

typedef struct Media Media;

Media *media_new(void (*changed)(const MediaState *state, gpointer data), gpointer data);
void media_free(Media *m);
const MediaState *media_state(Media *m);
gint64 media_position(const MediaState *s); // now
// toggle, next, prev, seek <µs>, shuffle, loop, raise (its window), player (the next player)
// volume =N, volume +N, volume -N: the player's, in %. One that has none or doesn't obey (browsers): its
//   sound's in PipeWire. level: find that one out, if it isn't known yet.
// browsers 0, browsers 1: whether web browsers count as players (they do to begin with)
void media_command(Media *m, const char *command);
// Called when "volume" found nothing to change.
void media_on_no_volume(Media *m, void (*none)(gpointer data));
