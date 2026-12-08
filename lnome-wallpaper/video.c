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
	} else {
		g_set_error(err, GST_STREAM_ERROR, GST_STREAM_ERROR_WRONG_TYPE, "no picture in this file");
	}
	gst_discoverer_stream_info_list_free(streams);
	gst_discoverer_info_unref(info);
	return ok;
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
	// flags: video only (no audio, no subtitles, no visualisations)
	g_object_set(v->pipe, "uri", uri, "video-sink", bin, "flags", 0x1, NULL);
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
	return gst_app_sink_try_pull_sample(v->sink, 0);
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
	// Decoded the same way as playback (playbin, video only); near-lossless VP8 at this size (a
	// few hundred kB per minute). Runs once, as fast as the CPU allows (filesink doesn't sync).
	g_autofree char *desc = g_strdup_printf(
		"videoconvertscale add-borders=false ! video/x-raw,width=%d,height=%d,pixel-aspect-ratio=1/1 ! videoconvert ! "
		"vp8enc deadline=1 cpu-used=4 end-usage=cq cq-level=4 target-bitrate=4000000 keyframe-max-dist=120 threads=2 ! "
		"webmmux ! filesink location=\"%s\"",
		w, h, loc);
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
	g_object_set(b->pipe, "uri", uri, "video-sink", sink, "flags", 0x1, NULL);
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
