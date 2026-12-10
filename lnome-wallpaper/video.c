// lnome-wallpaper: decoding with GStreamer's playbin (video only: audio is never decoded).
#include "video.h"

#include <gst/app/gstappsink.h>
#include <gst/pbutils/pbutils.h>
#include <glib/gstdio.h>
#include <string.h>

struct Video {
	GstElement *pipe;
	GstAppSink *sink;
	guint bus_watch;
	gint frames; // frames that reached the sink (streaming thread)
	gboolean done, failed, paused;
};

void video_set_hw_decode(gboolean on) {
	static GHashTable *orig; // factory name → original rank
	if (!orig)
		orig = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	GList *feats = gst_registry_get_feature_list(gst_registry_get(), GST_TYPE_ELEMENT_FACTORY);
	for (GList *l = feats; l; l = l->next) {
		GstPluginFeature *f = l->data;
		const char *plugin = gst_plugin_feature_get_plugin_name(f);
		const char *klass = gst_element_factory_get_metadata(GST_ELEMENT_FACTORY(f), GST_ELEMENT_METADATA_KLASS);
		if (!plugin || !klass || !strstr(klass, "Decoder") ||
		    (strcmp(plugin, "nvcodec") && strcmp(plugin, "va") && strcmp(plugin, "vaapi")))
			continue;
		const char *name = GST_OBJECT_NAME(f);
		if (!g_hash_table_contains(orig, name))
			g_hash_table_insert(orig, g_strdup(name), GUINT_TO_POINTER(gst_plugin_feature_get_rank(f)));
		gst_plugin_feature_set_rank(f, on ? GPOINTER_TO_UINT(g_hash_table_lookup(orig, name)) : GST_RANK_NONE);
	}
	gst_plugin_feature_list_free(feats);
}

gboolean video_probe(const char *uri, MediaInfo *mi, GError **err) {
	GstDiscoverer *d = gst_discoverer_new(5 * GST_SECOND, err);
	if (!d)
		return FALSE;
	GstDiscovererInfo *info = gst_discoverer_discover_uri(d, uri, err);
	g_object_unref(d);
	if (!info)
		return FALSE;
	GList *streams = gst_discoverer_info_get_video_streams(info);
	gboolean ok = streams != NULL;
	if (ok) {
		GstDiscovererVideoInfo *vi = streams->data;
		int w = (int)gst_discoverer_video_info_get_width(vi), h = (int)gst_discoverer_video_info_get_height(vi);
		guint pn = gst_discoverer_video_info_get_par_num(vi), pd = gst_discoverer_video_info_get_par_denom(vi);
		if (pn && pd && pn != pd)
			w = (int)((gint64)w * pn / pd);
		mi->w = MAX(w, 1), mi->h = MAX(h, 1);
		mi->image = gst_discoverer_video_info_is_image(vi);
	} else if (!err || !*err) {
		g_set_error(err, GST_STREAM_ERROR, GST_STREAM_ERROR_WRONG_TYPE, "no picture in this file");
	}
	gst_discoverer_stream_info_list_free(streams);
	gst_discoverer_info_unref(info);
	return ok;
}

uint32_t *video_still(const char *uri, int w, int h, int x, int y, int cw, int ch) {
	GstElement *pipe = gst_parse_launch("uridecodebin name=in ! videoconvert ! videoscale method=lanczos add-borders=false ! "
					    "capsfilter name=size ! appsink name=sink sync=false max-buffers=1", NULL);
	if (!pipe)
		return NULL;
	g_autoptr(GstElement) in = gst_bin_get_by_name(GST_BIN(pipe), "in"), size = gst_bin_get_by_name(GST_BIN(pipe), "size"),
			      sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
	GstCaps *caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "BGRA", "width", G_TYPE_INT, w, "height",
		G_TYPE_INT, h, "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, NULL);
	g_object_set(in, "uri", uri, NULL);
	g_object_set(size, "caps", caps, NULL);
	gst_caps_unref(caps);
	gst_element_set_state(pipe, GST_STATE_PAUSED);
	GstSample *s = gst_app_sink_try_pull_preroll(GST_APP_SINK(sink), 10 * GST_SECOND);
	uint32_t *out = NULL;
	GstVideoInfo vi;
	GstMapInfo map;
	if (s && gst_video_info_from_caps(&vi, gst_sample_get_caps(s)) && gst_buffer_map(gst_sample_get_buffer(s), &map, GST_MAP_READ)) {
		gsize stride = (gsize)GST_VIDEO_INFO_PLANE_STRIDE(&vi, 0);
		if (x >= 0 && y >= 0 && x + cw <= w && y + ch <= h && map.size >= stride * (gsize)h) {
			out = g_new(uint32_t, (gsize)cw * ch);
			for (int j = 0; j < ch; j++) {
				const uint32_t *row = (const uint32_t *)(map.data + (gsize)(y + j) * stride) + x;
				for (int i = 0; i < cw; i++)
					out[(gsize)j * cw + i] = row[i];
			}
		}
		gst_buffer_unmap(gst_sample_get_buffer(s), &map);
	}
	if (s)
		gst_sample_unref(s);
	gst_element_set_state(pipe, GST_STATE_NULL);
	gst_object_unref(pipe);
	return out;
}

static GstFlowReturn on_new_sample(GstAppSink *sink, gpointer data) {
	Video *v = data;
	g_atomic_int_inc(&v->frames);
	return GST_FLOW_OK;
}

// FFmpeg's decoders start a frame thread per core, each holding frames: at 1080p that's ~200 MB.
// Two threads: ~130 MB, same CPU time (a wallpaper doesn't need low latency).
static void on_element_added(GstBin *bin, GstBin *sub, GstElement *el, gpointer _) {
	GstElementFactory *f = gst_element_get_factory(el);
	if (f && g_str_has_prefix(GST_OBJECT_NAME(f), "avdec_") &&
	    g_object_class_find_property(G_OBJECT_GET_CLASS(el), "max-threads"))
		g_object_set(el, "max-threads", 2, NULL);
}

static gboolean on_bus(GstBus *bus, GstMessage *msg, gpointer data) {
	Video *v = data;
	switch (GST_MESSAGE_TYPE(msg)) {
	case GST_MESSAGE_EOS:
		if (g_atomic_int_get(&v->frames) <= 1) {
			v->done = TRUE; // a still picture: keep the frame, nothing more will come
		} else if (!gst_element_seek_simple(v->pipe, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT, 0)) {
			g_warning("can't loop: seeking back failed");
			v->done = TRUE;
		}
		break;
	case GST_MESSAGE_ERROR: {
		GError *e = NULL;
		gst_message_parse_error(msg, &e, NULL);
		g_warning("decoding failed: %s", e ? e->message : "?");
		g_clear_error(&e);
		v->failed = v->done = TRUE;
		break;
	}
	default:
		break;
	}
	return G_SOURCE_CONTINUE;
}

// Some demuxers (FFmpeg's GIF one) give every frame timestamp 0, so the frame-rate cap and
// appsink's sync would keep only the first frame and the animation looks like a still. Once
// timestamps stop going forward, number the frames ourselves: each frame's own duration, else
// the stream's frame rate, else GIF's usual 1/10 s.
typedef struct {
	GstClockTime next, last_in, frame;
	gboolean active;
} Retime;

static GstPadProbeReturn on_retime(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
	Retime *r = data;
	if (info->type & GST_PAD_PROBE_TYPE_EVENT_BOTH) {
		GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
		if (GST_EVENT_TYPE(ev) == GST_EVENT_FLUSH_STOP) {
			r->next = 0, r->last_in = GST_CLOCK_TIME_NONE;
		} else if (GST_EVENT_TYPE(ev) == GST_EVENT_CAPS) {
			GstCaps *caps;
			gst_event_parse_caps(ev, &caps);
			int n = 0, d = 1;
			GstStructure *s = gst_caps_get_structure(caps, 0);
			if (s && gst_structure_get_fraction(s, "framerate", &n, &d) && n > 0)
				r->frame = gst_util_uint64_scale(GST_SECOND, d, n);
		}
		return GST_PAD_PROBE_OK;
	}
	GstBuffer *b = GST_PAD_PROBE_INFO_BUFFER(info);
	GstClockTime in = GST_BUFFER_PTS(b);
	if (!r->active && GST_CLOCK_TIME_IS_VALID(r->last_in) && (!GST_CLOCK_TIME_IS_VALID(in) || in <= r->last_in))
		r->active = TRUE;
	r->last_in = in;
	GstClockTime dur = GST_BUFFER_DURATION(b);
	if (!GST_CLOCK_TIME_IS_VALID(dur) || dur == 0)
		dur = r->frame ? r->frame : GST_SECOND / 10;
	if (!r->active) {
		if (GST_CLOCK_TIME_IS_VALID(in))
			r->next = in + dur;
		return GST_PAD_PROBE_OK;
	}
	b = gst_buffer_make_writable(b);
	GST_BUFFER_PTS(b) = r->next;
	GST_BUFFER_DTS(b) = GST_CLOCK_TIME_NONE;
	GST_BUFFER_DURATION(b) = dur;
	r->next += dur;
	GST_PAD_PROBE_INFO_DATA(info) = b;
	return GST_PAD_PROBE_OK;
}

static void add_retimer(GstElement *bin) {
	GstPad *pad = gst_element_get_static_pad(bin, "sink");
	if (!pad)
		return;
	Retime *r = g_new0(Retime, 1);
	r->last_in = GST_CLOCK_TIME_NONE;
	gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_EVENT_FLUSH,
		on_retime, r, g_free);
	gst_object_unref(pad);
}

Video *video_new(const char *uri, int w, int h, int fps) {
	g_autofree char *rate = fps > 0 ? g_strdup_printf("videorate drop-only=true max-rate=%d ! ", fps) : g_strdup("");
	// add-borders=false + fixed size = stretch to exactly w × h (fill/fit are done by choosing
	// w × h with the right aspect, and cropping / bars when copying).
	g_autofree char *desc = g_strdup_printf("%svideoconvertscale add-borders=false ! "
						"video/x-raw,format=BGRx,width=%d,height=%d ! "
						"appsink name=sink max-buffers=1 drop=true sync=true enable-last-sample=false",
		rate, w, h);
	GError *err = NULL;
	GstElement *bin = gst_parse_bin_from_description(desc, TRUE, &err);
	if (!bin) {
		g_warning("pipeline: %s", err->message);
		g_error_free(err);
		return NULL;
	}

	Video *v = g_new0(Video, 1);
	v->pipe = gst_element_factory_make("playbin", NULL);
	if (!v->pipe) {
		g_warning("GStreamer's playbin is missing (gstreamer1.0-plugins-base)");
		gst_object_unref(bin);
		g_free(v);
		return NULL;
	}
	v->sink = GST_APP_SINK(gst_bin_get_by_name(GST_BIN(bin), "sink"));
	GstAppSinkCallbacks cb = {.new_sample = on_new_sample};
	gst_app_sink_set_callbacks(v->sink, &cb, v, NULL);
	// flags: video only (no audio, no subtitles, no visualisations) + native-video: playbin must not
	// add its own scaler, which keeps the aspect ratio with black bars (ASCII frames are not the
	// shape of the video: cells are twice as tall as wide).
	add_retimer(bin);
	g_object_set(v->pipe, "uri", uri, "video-sink", bin, "flags", 0x21, NULL);
	g_signal_connect(v->pipe, "deep-element-added", G_CALLBACK(on_element_added), NULL);

	GstBus *bus = gst_element_get_bus(v->pipe);
	v->bus_watch = gst_bus_add_watch(bus, on_bus, v);
	gst_object_unref(bus);

	gst_element_set_state(v->pipe, GST_STATE_PLAYING);
	return v;
}

void video_free(Video *v) {
	if (!v)
		return;
	gst_element_set_state(v->pipe, GST_STATE_NULL);
	g_source_remove(v->bus_watch);
	gst_object_unref(v->sink);
	gst_object_unref(v->pipe);
	g_free(v);
}

GstSample *video_pull(Video *v) {
	GstSample *s = gst_app_sink_try_pull_sample(v->sink, 0);
	if (!s)
		return NULL;
	// appsink reuses its sample object, so it must not stay referenced: we keep frames around
	// (the one on screen, the loop cache). Same buffer and caps, our own sample.
	GstSample *own = gst_sample_new(gst_sample_get_buffer(s), gst_sample_get_caps(s), NULL, NULL);
	gst_sample_unref(s);
	return own;
}

void video_set_paused(Video *v, gboolean paused) {
	if (v->paused == paused || v->done)
		return;
	v->paused = paused;
	gst_element_set_state(v->pipe, paused ? GST_STATE_PAUSED : GST_STATE_PLAYING);
}

gboolean video_done(Video *v) {
	return v->done;
}

gboolean video_failed(Video *v) {
	return v->failed;
}

// ---- baking ---------------------------------------------------------------------------------

struct Bake {
	GstElement *pipe;
	guint bus_watch;
	char *tmp, *out;
	BakeDone done;
	gpointer data;
};

static void bake_finish(Bake *b, gboolean ok) {
	gst_element_set_state(b->pipe, GST_STATE_NULL);
	if (ok && g_rename(b->tmp, b->out) != 0)
		ok = FALSE;
	if (!ok)
		g_unlink(b->tmp);
	BakeDone done = b->done;
	gpointer data = b->data;
	g_source_remove(b->bus_watch);
	gst_object_unref(b->pipe);
	g_free(b->tmp);
	g_free(b->out);
	g_free(b);
	done(ok, data);
}

static gboolean on_bake_bus(GstBus *bus, GstMessage *msg, gpointer data) {
	Bake *b = data;
	if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
		bake_finish(b, TRUE);
		return G_SOURCE_REMOVE;
	}
	if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
		GError *e = NULL;
		gst_message_parse_error(msg, &e, NULL);
		g_warning("pre-rendering failed: %s", e ? e->message : "?");
		g_clear_error(&e);
		bake_finish(b, FALSE);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

Bake *video_bake(const char *uri, int w, int h, const char *out, BakeDone done, gpointer data) {
	Bake *b = g_new0(Bake, 1);
	b->out = g_strdup(out);
	b->tmp = g_strdup_printf("%s.part", out);
	b->done = done, b->data = data;
	g_autofree char *loc = g_strescape(b->tmp, NULL);
	// Decoded the same way as playback (playbin, video only). Runs once, as fast as the CPU allows
	// (filesink doesn't sync). Software VP8 decoding costs roughly in proportion to the bitrate:
	// near-lossless (cq 4, ~3.4 Mbit/s at 356×200) took 1.9 ms a frame to decode, cq 16 with
	// ~0.4 bit per pixel takes 0.86 ms and looks the same once scaled up (SSIM 0.935 → 0.921).
	int kbps = CLAMP(w * h * 12 / 1000, 200, 4000); // ≈ 0.4 bit per pixel at 30 fps
	g_autofree char *desc = g_strdup_printf(
		"videoconvertscale add-borders=false ! video/x-raw,width=%d,height=%d ! videoconvert ! "
		"vp8enc deadline=1 cpu-used=4 end-usage=cq cq-level=16 target-bitrate=%d keyframe-max-dist=120 threads=2 ! "
		"webmmux ! filesink location=\"%s\"",
		w, h, kbps * 1000, loc);
	GError *err = NULL;
	GstElement *sink = gst_parse_bin_from_description(desc, TRUE, &err);
	b->pipe = sink ? gst_element_factory_make("playbin", NULL) : NULL;
	if (!b->pipe) {
		g_warning("pre-render pipeline: %s", err ? err->message : "playbin is missing");
		g_clear_error(&err);
		if (sink)
			gst_object_unref(sink);
		g_free(b->tmp);
		g_free(b->out);
		g_free(b);
		return NULL;
	}
	add_retimer(sink);
	g_object_set(b->pipe, "uri", uri, "video-sink", sink, "flags", 0x21, NULL);
	GstBus *bus = gst_element_get_bus(b->pipe);
	b->bus_watch = gst_bus_add_watch(bus, on_bake_bus, b);
	gst_object_unref(bus);
	gst_element_set_state(b->pipe, GST_STATE_PLAYING);
	return b;
}

void video_bake_cancel(Bake *b) {
	if (!b)
		return;
	gst_element_set_state(b->pipe, GST_STATE_NULL);
	g_source_remove(b->bus_watch);
	g_unlink(b->tmp);
	gst_object_unref(b->pipe);
	g_free(b->tmp);
	g_free(b->out);
	g_free(b);
}
