// See spectrum.h. PipeWire's thread only copies samples into a ring; the sums are done in
// spectrum_read, on the caller's thread, once for every frame drawn.
#include "spectrum.h"

#include <complex.h>
#include <math.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <stdatomic.h>
#include <string.h>

#define RATE 48000
#define N 2048 // samples looked at: 43 ms
#define RING 8192
#define LOW 45.0 // Hz
#define HIGH 13000.0

struct Spectrum {
	struct pw_thread_loop *loop;
	struct pw_stream *stream;
	struct spa_hook hook;
	_Atomic float ring[RING];
	atomic_uint head;
	guint seen;       // `head` at the last read
	gint64 seen_at;   // when it last moved
	float window[N];
	float complex twiddle[N / 2];
	float bars[SPECTRUM_MAX];
	float loud;       // the loudest lately: quiet music moves the bars too
	gint64 last;
};

static void on_process(void *data) {
	Spectrum *s = data;
	struct pw_buffer *b = pw_stream_dequeue_buffer(s->stream);
	if (!b)
		return;
	struct spa_data *d = &b->buffer->datas[0];
	if (d->data && d->chunk) {
		guint offset = SPA_MIN(d->chunk->offset, d->maxsize);
		guint n = SPA_MIN(d->chunk->size, d->maxsize - offset) / sizeof(float);
		const float *in = SPA_PTROFF(d->data, offset, const float);
		guint head = atomic_load_explicit(&s->head, memory_order_relaxed);
		for (guint i = 0; i < n; i++)
			atomic_store_explicit(&s->ring[(head + i) % RING], in[i], memory_order_relaxed);
		atomic_store_explicit(&s->head, head + n, memory_order_release);
	}
	pw_stream_queue_buffer(s->stream, b);
}

static const struct pw_stream_events EVENTS = {
	PW_VERSION_STREAM_EVENTS,
	.process = on_process,
};

Spectrum *spectrum_new(void) {
	static gboolean started;
	if (!started) {
		pw_init(NULL, NULL);
		started = TRUE;
	}
	Spectrum *s = g_new0(Spectrum, 1);
	for (int i = 0; i < N; i++)
		s->window[i] = 0.5f - 0.5f * cosf(2 * (float)G_PI * i / N);
	for (int i = 0; i < N / 2; i++)
		s->twiddle[i] = cexpf(-2 * (float)G_PI * I * i / N);
	s->loud = 0.02f;
	s->loop = pw_thread_loop_new("lnome-visualiser", NULL);
	if (!s->loop) {
		g_free(s);
		return NULL;
	}
	struct pw_properties *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
		PW_KEY_MEDIA_ROLE, "DSP", PW_KEY_NODE_NAME, "lnome-visualiser", PW_KEY_NODE_DESCRIPTION, "Visualiser",
		PW_KEY_STREAM_CAPTURE_SINK, "true", // the output, not the microphone
		PW_KEY_STREAM_MONITOR, "true",		// mixers leave it out
		PW_KEY_NODE_PASSIVE, "true",		// doesn't keep the sound card awake
		PW_KEY_NODE_LATENCY, "1024/48000", NULL);
	s->stream = pw_stream_new_simple(pw_thread_loop_get_loop(s->loop), "lnome-visualiser", props, &EVENTS, s);
	if (!s->stream) {
		pw_thread_loop_destroy(s->loop);
		g_free(s);
		return NULL;
	}
	uint8_t buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
	const struct spa_pod *params[] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
		&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32, .rate = RATE, .channels = 1,
			.position = {SPA_AUDIO_CHANNEL_MONO}))};
	if (pw_stream_connect(s->stream, PW_DIRECTION_INPUT, PW_ID_ANY, PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
			params, 1) < 0 ||
		pw_thread_loop_start(s->loop) < 0) {
		pw_stream_destroy(s->stream);
		pw_thread_loop_destroy(s->loop);
		g_free(s);
		return NULL;
	}
	return s;
}

void spectrum_free(Spectrum *s) {
	if (!s)
		return;
	pw_thread_loop_stop(s->loop);
	pw_stream_destroy(s->stream);
	pw_thread_loop_destroy(s->loop);
	g_free(s);
}

static void fft(const Spectrum *s, float complex *x) {
	for (int i = 1, j = 0; i < N; i++) {
		int bit = N >> 1;
		for (; j & bit; bit >>= 1)
			j ^= bit;
		j ^= bit;
		if (i < j) {
			float complex t = x[i];
			x[i] = x[j], x[j] = t;
		}
	}
	for (int len = 2; len <= N; len <<= 1) {
		int half = len / 2, step = N / len;
		for (int i = 0; i < N; i += len)
			for (int k = 0; k < half; k++) {
				float complex a = x[i + k], b = x[i + k + half] * s->twiddle[k * step];
				x[i + k] = a + b, x[i + k + half] = a - b;
			}
	}
}

gboolean spectrum_read(Spectrum *s, float *bars, int n) {
	n = CLAMP(n, 1, SPECTRUM_MAX);
	gint64 now = g_get_monotonic_time();
	float dt = s->last ? CLAMP((now - s->last) / 1e6f, 0.001f, 0.2f) : 0.016f;
	s->last = now;
	guint head = atomic_load_explicit(&s->head, memory_order_acquire);
	if (head != s->seen)
		s->seen = head, s->seen_at = now;
	gboolean sound = now - s->seen_at < 200000; // else the output is asleep
	float want[SPECTRUM_MAX] = {0};
	if (sound) {
		float complex x[N];
		for (int i = 0; i < N; i++)
			x[i] = atomic_load_explicit(&s->ring[(head - N + (guint)i) % RING], memory_order_relaxed) * s->window[i];
		fft(s, x);
		float mag[N / 2], top = 0;
		for (int i = 0; i < N / 2; i++)
			mag[i] = cabsf(x[i]) * (4.0f / N);
		for (int b = 0; b < n; b++) {
			double lo = LOW * pow(HIGH / LOW, (double)b / n) * N / RATE;
			double hi = LOW * pow(HIGH / LOW, (double)(b + 1) / n) * N / RATE;
			float v;
			if (hi - lo < 1.5) { // between two of the sums
				double at = (lo + hi) / 2;
				int i = (int)at;
				float f = (float)(at - i);
				v = mag[i] * (1 - f) + mag[i + 1] * f;
			} else {
				v = 0;
				for (int i = (int)lo; i <= (int)hi && i < N / 2; i++)
					v = fmaxf(v, mag[i]);
			}
			want[b] = v * powf((float)(b + 2) / 4, 0.75f); // music has much less up there
			top = fmaxf(top, want[b]);
		}
		s->loud = fmaxf(fmaxf(top, s->loud * expf(-dt / 6)), 0.004f);
		for (int b = 0; b < n; b++) {
			float db = 20 * log10f(want[b] / s->loud + 1e-6f); // 0: as loud as it got
			want[b] = CLAMP(1 + db / 34, 0, 1);
		}
	}
	gboolean any = FALSE;
	for (int b = 0; b < n; b++) {
		float k = want[b] > s->bars[b] ? 1 - expf(-dt / 0.022f) : 1 - expf(-dt / 0.13f);
		s->bars[b] += (want[b] - s->bars[b]) * k;
		if (s->bars[b] < 0.004f)
			s->bars[b] = 0;
		bars[b] = s->bars[b];
		any |= bars[b] > 0;
	}
	return any;
}
