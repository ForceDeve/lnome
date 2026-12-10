// lnome-wallpaper: decoding (GStreamer). Video only, scaled by GStreamer to exactly the size we
// draw at, BGRx.
#pragma once

#include <gst/gst.h>
#include <stdint.h>

typedef struct {
	int w, h;       // display size (pixel aspect applied)
	gboolean image; // a still picture
} MediaInfo;

// Allow GPU decoders (NVDEC, VA-API) or not. Off: they are never picked (saves ~80 MB that
// CUDA maps, costs CPU on big videos).
void video_set_hw_decode(gboolean on);

// What the file is (runs a short discovery, up to 5 s).
// The first frame, scaled to w x h, then the cw x ch part of it at x, y: 0xAARRGGBB pixels
// (g_free), NULL if it can't be read. Waits for it.
uint32_t *video_still(const char *uri, int w, int h, int x, int y, int cw, int ch);
gboolean video_probe(const char *uri, MediaInfo *mi, GError **err);

typedef struct Video Video;

// Starts playing `uri`, frames scaled to w × h (aspect is the caller's business: we stretch),
// at most `fps` frames per second (0 = the file's own rate). Loops animations and videos.
Video *video_new(const char *uri, int w, int h, int fps);
void video_free(Video *v);

// The newest frame, if a new one arrived since the last call (non-blocking). Unref it.
GstSample *video_pull(Video *v);

void video_set_paused(Video *v, gboolean paused);

// The file is done for good: a still image (one frame, then end of stream), or an error.
gboolean video_done(Video *v);
gboolean video_failed(Video *v);

// Re-encode `uri` once at w × h (VP8 in WebM) into `out`, in the background. Playing that small
// file later costs a fraction of decoding the original. `done(ok)` runs on the main loop.
typedef struct Bake Bake;
typedef void (*BakeDone)(gboolean ok, gpointer data);
Bake *video_bake(const char *uri, int w, int h, const char *out, BakeDone done, gpointer data);
void video_bake_cancel(Bake *b);
