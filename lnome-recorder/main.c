// lnome-recorder: lnome's screen recorder. Started by niri's screenshot UI in Record mode (Print,
// then Record) or with --toggle; stopped by the red dot next to the clock, Print, or --stop.
//
// Frames come from niri over wlr-screencopy (shared memory, only when the screen changed) and
// go through GStreamer: WebM (VP8 + Opus) by default, or MP4 / MKV / MOV (H.264 on the GPU when
// NVENC is there, else x264), with desktop sound and/or the microphone, scaled down and at the
// frame rate set in lnome Settings → Screen Recording (~/.config/lnome/settings.ini, [recording]).
//
//   lnome-recorder [--output NAME] [--area X,Y,W,H] [--pointer]   record (area in output pixels)
//   lnome-recorder --toggle                                       stop, or record the focused screen
//   lnome-recorder --stop                                         stop the running recording
//
// niri reports this process's capture as a recording (by its name), so lnome-shell shows the dot.

#define _GNU_SOURCE // memfd_create
#include <fcntl.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-screencopy-client.h"

typedef struct {
	struct wl_output *wl;
	char *name;
} Output;

typedef struct {
	char *format;  // webm | mp4 | mkv | mov
	char *audio;   // none | desktop | mic | both
	char *quality; // low | medium | high
	char *encoder; // auto | software
	int scale;     // percent
	int fps;
} Settings;

static struct {
	// Arguments.
	char *output_name;
	gboolean has_area;
	int area[4];
	gboolean pointer;

	Settings set;
	int attempt; // 0: as set; 1: software encoder; 2: and no sound

	struct wl_display *display;
	struct wl_shm *shm;
	struct zwlr_screencopy_manager_v1 *manager;
	uint32_t manager_version;
	GPtrArray *outputs;
	Output *target;

	// The shared-memory buffer niri copies into.
	struct wl_buffer *buffer;
	void *data;
	size_t size;
	uint32_t format, width, height, stride;
	gboolean y_invert;
	struct zwlr_screencopy_frame_v1 *frame;
	gboolean copied_once;
	gint64 last_request;
	guint wait_source;

	GstElement *pipeline;
	GstAppSrc *src;
	GstBuffer *last; // repeated at the end so a still screen still lasts until Stop
	gint64 start_us;
	guint64 frames;
	gint64 last_push;
	gboolean stopping;
	char *path;

	int lock_fd;
	char *lock_path;
	GMainLoop *loop;
	int status;
	guint32 note_id;
} R = {.lock_fd = -1};

static void stop(void);
static void finish(gboolean ok, const char *error);
static void push_again(void);

// ---------------------------------------------------------------- settings

static Settings load_settings(void) {
	Settings s = {g_strdup("webm"), g_strdup("desktop"), g_strdup("medium"), g_strdup("auto"), 100, 30};
	g_autofree char *path = g_build_filename(g_get_user_config_dir(), "lnome", "settings.ini", NULL);
	g_autoptr(GKeyFile) kf = g_key_file_new();
	if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL))
		return s;
	char *v;
#define STR(field, key)                                                                                \
	if ((v = g_key_file_get_string(kf, "recording", key, NULL)) && *v) {                               \
		g_free(s.field);                                                                               \
		s.field = g_strstrip(v);                                                                       \
	} else                                                                                             \
		g_free(v);
	STR(format, "format")
	STR(audio, "audio")
	STR(quality, "quality")
	STR(encoder, "encoder")
#undef STR
	GError *err = NULL;
	int n = g_key_file_get_integer(kf, "recording", "scale", &err);
	if (!err)
		s.scale = CLAMP(n, 10, 100);
	g_clear_error(&err);
	n = g_key_file_get_integer(kf, "recording", "frame-rate", &err);
	if (!err)
		s.fps = CLAMP(n, 5, 120);
	g_clear_error(&err);
	return s;
}

// ---------------------------------------------------------------- one recording at a time

static char *runtime_file(const char *name) {
	return g_build_filename(g_get_user_runtime_dir(), name, NULL);
}

// The running recorder's pid, or 0.
static pid_t running_pid(void) {
	g_autofree char *path = runtime_file("lnome-recorder.pid");
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	pid_t pid = 0;
	// Locked means a recorder holds it; free means a stale file.
	if (flock(fd, LOCK_SH | LOCK_NB) < 0) {
		char buf[32] = {0};
		if (read(fd, buf, sizeof buf - 1) > 0)
			pid = (pid_t)atoi(buf);
	}
	close(fd);
	return pid;
}

static gboolean take_lock(void) {
	R.lock_path = runtime_file("lnome-recorder.pid");
	R.lock_fd = open(R.lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (R.lock_fd < 0 || flock(R.lock_fd, LOCK_EX | LOCK_NB) < 0)
		return FALSE;
	g_autofree char *pid = g_strdup_printf("%d\n", getpid());
	if (ftruncate(R.lock_fd, 0) < 0 || write(R.lock_fd, pid, strlen(pid)) < 0)
		return FALSE;
	return TRUE;
}

static void drop_lock(void) {
	if (R.lock_fd < 0)
		return;
	unlink(R.lock_path);
	close(R.lock_fd);
	R.lock_fd = -1;
}

// niri's focused output, for --toggle.
static char *focused_output(void) {
	const char *sock = g_getenv("NIRI_SOCKET");
	if (!sock)
		return NULL;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	g_strlcpy(addr.sun_path, sock, sizeof addr.sun_path);
	if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
		if (fd >= 0)
			close(fd);
		return NULL;
	}
	const char *req = "\"FocusedOutput\"\n";
	char buf[4096] = {0};
	size_t got = 0;
	if (write(fd, req, strlen(req)) > 0) {
		ssize_t n;
		while (got < sizeof buf - 1 && (n = read(fd, buf + got, sizeof buf - 1 - got)) > 0) {
			got += (size_t)n;
			if (memchr(buf, '\n', got))
				break;
		}
	}
	close(fd);
	const char *k = strstr(buf, "\"name\":\"");
	if (!k)
		return NULL;
	k += 8;
	const char *e = strchr(k, '"');
	return e ? g_strndup(k, (gsize)(e - k)) : NULL;
}

// ---------------------------------------------------------------- GStreamer

static gboolean have(const char *factory) {
	g_autoptr(GstElementFactory) f = gst_element_factory_find(factory);
	return f != NULL;
}

static const char *caps_format(uint32_t shm) {
	switch (shm) {
	case WL_SHM_FORMAT_ARGB8888:
		return "BGRA";
	case WL_SHM_FORMAT_XRGB8888:
		return "BGRx";
	case WL_SHM_FORMAT_ABGR8888:
		return "RGBA";
	case WL_SHM_FORMAT_XBGR8888:
		return "RGBx";
	default:
		return NULL;
	}
}

static char *pipeline_text(int *crop, int out_w, int out_h) {
	Settings *s = &R.set;
	gboolean h264 = strcmp(s->format, "webm") != 0;
	gboolean aac = !strcmp(s->format, "mp4") || !strcmp(s->format, "mov");
	gboolean hw = R.attempt == 0 && strcmp(s->encoder, "software") != 0 && have("nvh264enc");
	const char *audio = R.attempt >= 2 ? "none" : s->audio;

	double bpp = !strcmp(s->quality, "low") ? 0.04 : !strcmp(s->quality, "high") ? 0.16 : 0.08;
	if (!h264)
		bpp *= 1.3;
	int kbps = CLAMP((int)((double)out_w * out_h * s->fps * bpp / 1000.), 500, 60000);
	int gop = s->fps * 2;
	int threads = CLAMP((int)g_get_num_processors(), 1, 16);

	GString *p = g_string_new(NULL);
	g_string_append_printf(p,
		"appsrc name=src is-live=true do-timestamp=true format=time block=false max-bytes=400000000 "
		"caps=video/x-raw,format=%s,width=%u,height=%u,framerate=0/1 "
		"! queue max-size-buffers=0 max-size-bytes=0 max-size-time=3000000000 ",
		caps_format(R.format), R.width, R.height);
	if (crop[0] || crop[1] || crop[2] || crop[3])
		g_string_append_printf(p, "! videocrop left=%d top=%d right=%d bottom=%d ", crop[0], crop[1], crop[2],
			crop[3]);
	if (R.y_invert)
		g_string_append(p, "! videoflip method=vertical-flip ");
	g_string_append_printf(p,
		"! videoconvert n-threads=%d ! videoscale n-threads=%d ! videorate "
		"! video/x-raw,format=I420,width=%d,height=%d,framerate=%d/1,pixel-aspect-ratio=1/1 ! queue ",
		MIN(threads, 4), MIN(threads, 4), out_w, out_h, s->fps);
	if (!h264)
		g_string_append_printf(p,
			"! vp8enc deadline=1 cpu-used=8 threads=%d token-partitions=2 end-usage=vbr target-bitrate=%d "
			"keyframe-max-dist=%d lag-in-frames=0 ",
			threads, kbps * 1000, gop);
	else if (hw)
		g_string_append_printf(p,
			"! nvh264enc preset=low-latency-hq rc-mode=vbr bitrate=%d max-bitrate=%d gop-size=%d zerolatency=true "
			"! h264parse ",
			kbps, kbps * 2, gop);
	else
		g_string_append_printf(p,
			"! x264enc speed-preset=veryfast tune=zerolatency bitrate=%d key-int-max=%d "
			"! video/x-h264,profile=high ! h264parse ",
			kbps, gop);
	const char *mux = !strcmp(s->format, "mp4")	  ? "mp4mux"
					  : !strcmp(s->format, "mov") ? "qtmux"
					  : !strcmp(s->format, "mkv") ? "matroskamux"
												  : "webmmux";
	g_string_append_printf(p, "! queue ! %s name=mux ! filesink name=sink ", mux);

	if (strcmp(audio, "none") != 0) {
		const char *enc = !aac					  ? "opusenc bitrate=128000"
						  : have("voaacenc")	  ? "voaacenc bitrate=160000"
						  : have("avenc_aac")	  ? "avenc_aac bitrate=160000"
												  : NULL;
		if (!enc)
			enc = "lamemp3enc target=bitrate bitrate=192"; // MP4 can carry MP3 too
		const char *fix = "audioconvert ! audioresample ! audio/x-raw,rate=48000,channels=2 "
						  "! queue max-size-buffers=0 max-size-bytes=0 max-size-time=5000000000";
		if (!strcmp(audio, "both"))
			g_string_append_printf(p,
				"audiomixer name=amix ! audioconvert ! %s ! queue ! mux. "
				"pulsesrc device=@DEFAULT_MONITOR@ ! %s ! amix. "
				"pulsesrc ! %s ! amix. ",
				enc, fix, fix);
		else
			g_string_append_printf(p, "pulsesrc %s ! %s ! %s ! queue ! mux. ",
				!strcmp(audio, "mic") ? "" : "device=@DEFAULT_MONITOR@", fix, enc);
	}
	return g_string_free(p, FALSE);
}

static gboolean on_bus(GstBus *bus, GstMessage *msg, gpointer data);

static gboolean build_pipeline(void) {
	// The area, made even-sized (I420), as crop margins.
	int crop[4] = {0, 0, 0, 0};
	int w = (int)R.width, h = (int)R.height;
	if (R.has_area) {
		int x = CLAMP(R.area[0], 0, w - 2), y = CLAMP(R.area[1], 0, h - 2);
		int aw = CLAMP(R.area[2], 2, w - x), ah = CLAMP(R.area[3], 2, h - y);
		crop[0] = x, crop[1] = y, crop[2] = w - x - aw, crop[3] = h - y - ah;
		w = aw, h = ah;
	}
	if (w & 1)
		crop[2]++, w--;
	if (h & 1)
		crop[3]++, h--;
	if (R.y_invert) { // cropping happens before the flip
		int t = crop[1];
		crop[1] = crop[3], crop[3] = t;
	}
	int out_w = MAX(2, (int)(w * R.set.scale / 100.0 + 0.5) & ~1);
	int out_h = MAX(2, (int)(h * R.set.scale / 100.0 + 0.5) & ~1);

	g_autofree char *text = pipeline_text(crop, out_w, out_h);
	GError *err = NULL;
	R.pipeline = gst_parse_launch(text, &err);
	if (!R.pipeline) {
		g_warning("pipeline: %s\n%s", err->message, text);
		g_error_free(err);
		return FALSE;
	}
	g_clear_error(&err); // a warning about something optional
	g_message("%s", text);

	GstElement *sink = gst_bin_get_by_name(GST_BIN(R.pipeline), "sink");
	g_object_set(sink, "location", R.path, NULL);
	gst_object_unref(sink);
	R.src = GST_APP_SRC(gst_bin_get_by_name(GST_BIN(R.pipeline), "src"));

	GstBus *bus = gst_element_get_bus(R.pipeline);
	gst_bus_add_watch(bus, on_bus, NULL);
	gst_object_unref(bus);

	// No waiting for PLAYING: a live pipeline gets there with its first frame, which is pushed
	// right after this (appsrc timestamps it once the clock runs).
	if (gst_element_set_state(R.pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
		return FALSE;
	R.start_us = g_get_monotonic_time();
	return TRUE;
}

static void drop_pipeline(void) {
	if (!R.pipeline)
		return;
	gst_element_set_state(R.pipeline, GST_STATE_NULL);
	GstBus *bus = gst_element_get_bus(R.pipeline);
	gst_bus_remove_watch(bus);
	gst_object_unref(bus);
	g_clear_object(&R.src);
	g_clear_object(&R.pipeline);
}

// Builds the pipeline, falling back to the software encoder and then to no sound.
static gboolean start_pipeline(void) {
	for (; R.attempt <= 2; R.attempt++) {
		if (build_pipeline())
			return TRUE;
		drop_pipeline();
		unlink(R.path);
	}
	return FALSE;
}

static gboolean on_bus(GstBus *bus, GstMessage *msg, gpointer data) {
	switch (GST_MESSAGE_TYPE(msg)) {
	case GST_MESSAGE_EOS:
		drop_pipeline();
		finish(TRUE, NULL);
		return G_SOURCE_REMOVE;
	case GST_MESSAGE_ERROR: {
		g_autoptr(GError) err = NULL;
		g_autofree char *dbg = NULL;
		gst_message_parse_error(msg, &err, &dbg);
		g_warning("%s: %s (%s)", GST_OBJECT_NAME(msg->src), err->message, dbg ? dbg : "");
		// Early (the encoder or the sound failing to start): try the next fallback.
		if (!R.stopping && R.attempt < 2 && g_get_monotonic_time() - R.start_us < 4 * G_USEC_PER_SEC) {
			drop_pipeline();
			unlink(R.path);
			R.attempt++;
			R.frames = 0;
			if (start_pipeline()) {
				push_again(); // the screen may stay still for a while
				return G_SOURCE_REMOVE;
			}
		}
		drop_pipeline();
		finish(FALSE, err->message);
		return G_SOURCE_REMOVE;
	}
	default:
		return G_SOURCE_CONTINUE;
	}
}

static void push_frame(void) {
	GstBuffer *buf = gst_buffer_new_allocate(NULL, (gsize)R.width * 4 * R.height, NULL);
	GstMapInfo map;
	gst_buffer_map(buf, &map, GST_MAP_WRITE);
	if (R.stride == R.width * 4)
		memcpy(map.data, R.data, map.size);
	else
		for (uint32_t y = 0; y < R.height; y++)
			memcpy(map.data + (gsize)y * R.width * 4, (char *)R.data + (gsize)y * R.stride, R.width * 4);
	gst_buffer_unmap(buf, &map);
	gst_buffer_replace(&R.last, buf);
	gst_app_src_push_buffer(R.src, buf); // takes buf
	R.frames++;
	R.last_push = g_get_monotonic_time();
}

// The last frame again (timestamped now).
static void push_again(void) {
	if (!R.last || !R.src)
		return;
	GstBuffer *again = gst_buffer_copy(R.last);
	GST_BUFFER_PTS(again) = GST_BUFFER_DTS(again) = GST_CLOCK_TIME_NONE;
	gst_app_src_push_buffer(R.src, again);
	R.frames++;
	R.last_push = g_get_monotonic_time();
}

// niri sends frames only when the screen changes. While it's still, keep the video flowing
// (videorate fills in the frame rate) so the muxer doesn't hold up the sound.
static gboolean keep_alive(gpointer data) {
	if (R.pipeline && !R.stopping && g_get_monotonic_time() - R.last_push > 200000)
		push_again();
	return G_SOURCE_CONTINUE;
}

// ---------------------------------------------------------------- screencopy

static void request_frame(void);

static gboolean on_wait(gpointer data) {
	R.wait_source = 0;
	request_frame();
	return G_SOURCE_REMOVE;
}

static void make_buffer(void) {
	if (R.buffer)
		wl_buffer_destroy(R.buffer);
	if (R.data)
		munmap(R.data, R.size);
	R.buffer = NULL, R.data = NULL;
	R.size = (size_t)R.stride * R.height;
	int fd = memfd_create("lnome-recorder", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, (off_t)R.size) < 0) {
		if (fd >= 0)
			close(fd);
		return;
	}
	R.data = mmap(NULL, R.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (R.data == MAP_FAILED) {
		R.data = NULL;
		close(fd);
		return;
	}
	struct wl_shm_pool *pool = wl_shm_create_pool(R.shm, fd, (int32_t)R.size);
	R.buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)R.width, (int32_t)R.height, (int32_t)R.stride, R.format);
	wl_shm_pool_destroy(pool);
	close(fd);
}

static void frame_buffer(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t format, uint32_t width,
	uint32_t height, uint32_t stride) {
	if (R.buffer && format == R.format && width == R.width && height == R.height && stride == R.stride)
		return;
	if (R.pipeline) { // the screen changed size or format mid-recording: end here
		stop();
		return;
	}
	R.format = format, R.width = width, R.height = height, R.stride = stride;
	make_buffer();
}

static void copy(void) {
	if (!R.buffer || !caps_format(R.format)) {
		finish(FALSE, R.buffer ? "The screen's pixel format isn't supported" : "Couldn't make the frame buffer");
		return;
	}
	// The first frame right away; then only when something changed.
	if (R.copied_once && R.manager_version >= 2)
		zwlr_screencopy_frame_v1_copy_with_damage(R.frame, R.buffer);
	else
		zwlr_screencopy_frame_v1_copy(R.frame, R.buffer);
	R.copied_once = TRUE;
	wl_display_flush(R.display);
}

static void frame_buffer_done(void *d, struct zwlr_screencopy_frame_v1 *f) {
	if (!R.stopping)
		copy();
}

static void frame_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t flags) {
	R.y_invert = (flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
}

static void frame_ready(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec) {
	zwlr_screencopy_frame_v1_destroy(R.frame);
	R.frame = NULL;
	if (R.stopping)
		return;
	if (!R.pipeline && !start_pipeline()) {
		finish(FALSE, "Couldn't start the encoder");
		return;
	}
	push_frame();
	// At most the set frame rate; videorate repeats frames while the screen is still.
	gint64 next = R.last_request + G_USEC_PER_SEC / R.set.fps, now = g_get_monotonic_time();
	if (now >= next)
		request_frame();
	else
		R.wait_source = g_timeout_add((guint)((next - now + 999) / 1000), on_wait, NULL);
}

static void frame_failed(void *d, struct zwlr_screencopy_frame_v1 *f) {
	zwlr_screencopy_frame_v1_destroy(R.frame);
	R.frame = NULL;
	if (R.pipeline)
		stop(); // the screen went away: keep what was recorded
	else
		finish(FALSE, "niri couldn't capture the screen");
}

static void frame_damage(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {}
static void frame_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t format, uint32_t w, uint32_t h) {}

static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
	.buffer = frame_buffer,
	.flags = frame_flags,
	.ready = frame_ready,
	.failed = frame_failed,
	.damage = frame_damage,
	.linux_dmabuf = frame_dmabuf,
	.buffer_done = frame_buffer_done,
};

static void request_frame(void) {
	if (R.stopping || R.frame)
		return;
	R.last_request = g_get_monotonic_time();
	R.frame = zwlr_screencopy_manager_v1_capture_output(R.manager, R.pointer, R.target->wl);
	zwlr_screencopy_frame_v1_add_listener(R.frame, &frame_listener, NULL);
	wl_display_flush(R.display);
	// Version 1 and 2 have no buffer_done: copy on the buffer event's round trip instead.
	if (R.manager_version < 3) {
		wl_display_roundtrip(R.display);
		if (R.frame && !R.stopping)
			copy();
	}
}

// ---------------------------------------------------------------- Wayland

static void output_name(void *d, struct wl_output *o, const char *name) {
	((Output *)d)->name = g_strdup(name);
}
static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp,
	const char *make, const char *model, int32_t t) {}
static void output_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {}
static void output_done(void *d, struct wl_output *o) {}
static void output_scale(void *d, struct wl_output *o, int32_t s) {}
static void output_description(void *d, struct wl_output *o, const char *desc) {}

static const struct wl_output_listener output_listener = {
	.geometry = output_geometry,
	.mode = output_mode,
	.done = output_done,
	.scale = output_scale,
	.name = output_name,
	.description = output_description,
};

static void global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version) {
	if (!strcmp(iface, wl_shm_interface.name))
		R.shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name)) {
		R.manager_version = MIN(version, 3);
		R.manager = wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface, R.manager_version);
	} else if (!strcmp(iface, wl_output_interface.name) && version >= 4) {
		Output *o = g_new0(Output, 1);
		o->wl = wl_registry_bind(reg, name, &wl_output_interface, 4);
		wl_output_add_listener(o->wl, &output_listener, o);
		g_ptr_array_add(R.outputs, o);
	}
}
static void global_remove(void *d, struct wl_registry *reg, uint32_t name) {}
static const struct wl_registry_listener registry_listener = {global, global_remove};

static gboolean on_wayland(int fd, GIOCondition cond, gpointer data) {
	if ((cond & (G_IO_ERR | G_IO_HUP)) || wl_display_dispatch(R.display) < 0) {
		g_warning("lost the Wayland connection");
		if (R.pipeline)
			stop();
		else
			finish(FALSE, "Lost the connection to niri");
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

// ---------------------------------------------------------------- the end

static gboolean force_quit(gpointer data) {
	g_warning("the encoder didn't finish in time");
	drop_pipeline();
	finish(TRUE, NULL);
	return G_SOURCE_REMOVE;
}

// Pad probe on a live source (pulsesrc): its next buffer becomes the end of its stream.
static GstPadProbeReturn end_source(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
	GstPad *peer = gst_pad_get_peer(pad);
	if (peer) {
		gst_pad_send_event(peer, gst_event_new_eos());
		gst_object_unref(peer);
	}
	return GST_PAD_PROBE_REMOVE;
}

static void stop(void) {
	if (R.stopping)
		return;
	R.stopping = TRUE;
	if (R.wait_source)
		g_source_remove(R.wait_source), R.wait_source = 0;
	if (!R.pipeline) {
		finish(FALSE, NULL);
		return;
	}
	// The screen may have been still since the last frame: show it until now.
	push_again();
	// End each source from its own streaming thread. (gst_element_send_event(pipeline, EOS)
	// deadlocks against pulsesrc on GStreamer 1.22.)
	GstIterator *it = gst_bin_iterate_sources(GST_BIN(R.pipeline));
	GValue v = G_VALUE_INIT;
	while (gst_iterator_next(it, &v) == GST_ITERATOR_OK) {
		GstElement *e = g_value_get_object(&v);
		if (GST_IS_APP_SRC(e))
			gst_app_src_end_of_stream(GST_APP_SRC(e));
		else {
			GstPad *pad = gst_element_get_static_pad(e, "src");
			if (pad) {
				gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, end_source, NULL, NULL);
				gst_object_unref(pad);
			}
		}
		g_value_reset(&v);
	}
	g_value_unset(&v);
	gst_iterator_free(it);
	g_timeout_add_seconds(15, force_quit, NULL);
}

static gboolean finished;

static gboolean on_signal(gpointer data) {
	if (finished) // already saved, only waiting for a click on the notification
		g_main_loop_quit(R.loop);
	else
		stop();
	return G_SOURCE_CONTINUE;
}

static char *duration_text(gint64 us) {
	gint64 s = us / G_USEC_PER_SEC;
	return s >= 3600 ? g_strdup_printf("%d:%02d:%02d", (int)(s / 3600), (int)(s / 60 % 60), (int)(s % 60))
					 : g_strdup_printf("%d:%02d", (int)(s / 60), (int)(s % 60));
}

static void on_note_signal(GDBusConnection *c, const char *sender, const char *path, const char *iface,
	const char *signal, GVariant *params, gpointer data) {
	guint32 id;
	if (!strcmp(signal, "ActionInvoked")) {
		const char *key;
		g_variant_get(params, "(u&s)", &id, &key);
		if (id != R.note_id)
			return;
		g_autoptr(GFile) file = g_file_new_for_path(R.path);
		g_autofree char *uri = g_file_get_uri(file);
		if (!strcmp(key, "folder")) {
			GVariantBuilder b;
			g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
			g_variant_builder_add(&b, "s", uri);
			g_autoptr(GVariant) r = g_dbus_connection_call_sync(c, "org.freedesktop.FileManager1",
				"/org/freedesktop/FileManager1", "org.freedesktop.FileManager1", "ShowItems",
				g_variant_new("(ass)", &b, ""), NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
			if (!r) {
				g_autoptr(GFile) dir = g_file_get_parent(file);
				g_autofree char *dir_uri = g_file_get_uri(dir);
				g_app_info_launch_default_for_uri(dir_uri, NULL, NULL);
			}
		} else
			g_app_info_launch_default_for_uri(uri, NULL, NULL);
	} else {
		g_variant_get(params, "(uu)", &id, NULL);
		if (id != R.note_id)
			return;
	}
	g_main_loop_quit(R.loop);
}

static gboolean quit_later(gpointer data) {
	g_main_loop_quit(R.loop);
	return G_SOURCE_REMOVE;
}

// Tells the user (and waits a while for them to open it), then quits.
static void finish(gboolean ok, const char *error) {
	if (finished)
		return;
	finished = TRUE;
	R.stopping = TRUE;
	drop_lock(); // a new recording can start now
	if (R.frame)
		zwlr_screencopy_frame_v1_destroy(R.frame), R.frame = NULL;
	if (R.display)
		wl_display_flush(R.display);

	ok = ok && R.frames > 0 && R.path && g_file_test(R.path, G_FILE_TEST_EXISTS);
	if (!ok && R.path && R.frames == 0)
		unlink(R.path);
	R.status = ok ? 0 : 1;
	if (!ok && !error) {
		g_main_loop_quit(R.loop);
		return;
	}

	GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	if (!bus) {
		g_main_loop_quit(R.loop);
		return;
	}
	g_autofree char *name = R.path ? g_path_get_basename(R.path) : NULL;
	g_autofree char *dur = duration_text(g_get_monotonic_time() - R.start_us);
	g_autofree char *body = ok ? g_markup_printf_escaped("%s · %s", name, dur)
							   : g_markup_printf_escaped("%s", error ? error : "Unknown error");
	GVariantBuilder actions, hints;
	g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
	if (ok) {
		g_variant_builder_add(&actions, "s", "default");
		g_variant_builder_add(&actions, "s", "Open");
		g_variant_builder_add(&actions, "s", "folder");
		g_variant_builder_add(&actions, "s", "Show in Files");
	}
	g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(ok ? 1 : 2));
	g_dbus_connection_signal_subscribe(bus, "org.freedesktop.Notifications", "org.freedesktop.Notifications", NULL,
		"/org/freedesktop/Notifications", NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_note_signal, NULL, NULL);
	g_autoptr(GVariant) r = g_dbus_connection_call_sync(bus, "org.freedesktop.Notifications",
		"/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify",
		g_variant_new("(susssasa{sv}i)", "Screen Recorder", 0, ok ? "media-record" : "dialog-error",
			ok ? "Screen recording saved" : "Screen recording failed", body, &actions, &hints, -1),
		G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
	if (!r || !ok) {
		g_main_loop_quit(R.loop);
		return;
	}
	g_variant_get(r, "(u)", &R.note_id);
	g_timeout_add_seconds(10 * 60, quit_later, NULL);
}

// ---------------------------------------------------------------- main

static char *new_path(void) {
	const char *videos = g_get_user_special_dir(G_USER_DIRECTORY_VIDEOS);
	g_autofree char *home_videos = g_build_filename(g_get_home_dir(), "Videos", NULL);
	g_autofree char *dir = g_build_filename(videos ? videos : home_videos, "Screencasts", NULL);
	g_mkdir_with_parents(dir, 0755);
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree char *stamp = g_date_time_format(now, "Screencast from %Y-%m-%d %H-%M-%S");
	const char *ext = R.set.format;
	char *path = g_strdup_printf("%s/%s.%s", dir, stamp, ext);
	for (int i = 2; g_file_test(path, G_FILE_TEST_EXISTS); i++) {
		g_free(path);
		path = g_strdup_printf("%s/%s (%d).%s", dir, stamp, i, ext);
	}
	return path;
}

int main(int argc, char **argv) {
	gboolean do_stop = FALSE, toggle = FALSE;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--stop"))
			do_stop = TRUE;
		else if (!strcmp(argv[i], "--toggle"))
			toggle = TRUE;
		else if (!strcmp(argv[i], "--pointer"))
			R.pointer = TRUE;
		else if (!strcmp(argv[i], "--output") && i + 1 < argc)
			R.output_name = g_strdup(argv[++i]);
		else if (!strcmp(argv[i], "--size") && i + 1 < argc)
			i++; // the screenshot UI passes it; the real size comes from niri
		else if (!strcmp(argv[i], "--area") && i + 1 < argc)
			R.has_area = sscanf(argv[++i], "%d,%d,%d,%d", &R.area[0], &R.area[1], &R.area[2], &R.area[3]) == 4;
		else {
			g_printerr("usage: lnome-recorder [--output NAME] [--area X,Y,W,H] [--pointer] | --toggle | --stop\n");
			return 2;
		}
	}

	pid_t running = running_pid();
	if (do_stop || (toggle && running)) {
		if (!running)
			return 1;
		return kill(running, SIGINT) == 0 ? 0 : 1;
	}
	if (toggle) {
		R.pointer = TRUE;
		if (!R.output_name)
			R.output_name = focused_output();
	}
	if (!take_lock()) {
		g_printerr("lnome-recorder: already recording\n");
		return 1;
	}

	gst_init(&argc, &argv);
	R.set = load_settings();
	if (strcmp(R.set.format, "mp4") && strcmp(R.set.format, "mkv") && strcmp(R.set.format, "mov")) {
		g_free(R.set.format);
		R.set.format = g_strdup("webm");
	}
	R.path = new_path();
	R.loop = g_main_loop_new(NULL, FALSE);
	R.outputs = g_ptr_array_new();

	R.display = wl_display_connect(NULL);
	if (!R.display) {
		g_printerr("lnome-recorder: no Wayland display\n");
		drop_lock();
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(R.display);
	wl_registry_add_listener(reg, &registry_listener, NULL);
	wl_display_roundtrip(R.display);
	wl_display_roundtrip(R.display); // output names
	for (guint i = 0; i < R.outputs->len; i++) {
		Output *o = R.outputs->pdata[i];
		if (!R.output_name || (o->name && !strcmp(o->name, R.output_name))) {
			R.target = o;
			break;
		}
	}
	if (!R.manager || !R.shm || !R.target) {
		g_printerr("lnome-recorder: %s\n", !R.target ? "no such output" : "niri doesn't offer wlr-screencopy");
		drop_lock();
		return 1;
	}
	g_message("recording %s to %s", R.target->name, R.path);

	g_unix_signal_add(SIGINT, on_signal, NULL);
	g_unix_signal_add(SIGTERM, on_signal, NULL);
	g_unix_fd_add(wl_display_get_fd(R.display), G_IO_IN | G_IO_ERR | G_IO_HUP, on_wayland, NULL);
	request_frame();
	g_timeout_add(100, keep_alive, NULL);
	g_main_loop_run(R.loop);

	drop_lock();
	return R.status;
}
