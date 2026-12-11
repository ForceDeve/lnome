// lnome-wallpaper: the desktop background. Plays an image, animated GIF or video in one of a few
// looks (normal, dithered, true-colour ASCII), at a chosen frame rate and render resolution.
//
// How the cost stays low:
//   - GStreamer decodes video only (never audio) and scales each frame straight to the size we
//     draw at, so everything after the decoder works on small frames;
//   - smooth upscaling is the compositor's GPU (wp_viewporter), not the CPU;
//   - ASCII decodes one pixel per character cell (e.g. 160×90);
//   - still images are decoded once, then the pipeline is torn down;
//   - decoding pauses when niri stops asking for frames (and, optionally, on battery).
//
// Settings: [wallpaper] in ~/.config/lnome/settings.ini (written by lnome Settings), watched and
// applied live. No file set = GNOME's wallpaper (org.gnome.desktop.background).
#pragma once

#include <glib.h>
#include <stdint.h>

typedef enum { FIT_FILL, FIT_FIT, FIT_STRETCH } Fit;
typedef enum { STYLE_NORMAL, STYLE_DITHER, STYLE_ASCII } Style;

typedef struct {
	char *file; // path; NULL = GNOME's wallpaper
	char *generated; // instead of a file: blackhole aurora nebula starfield plasma meadow hands
	int gen_program; // 1..7 (the shader's numbering), 0 = off
	int gen_variant; // the program's colour choice (<program>-color)
	int gen_speed;   // % of normal
	int gen_stars;   // % of normal, 0 = none
	int gen_scale;   // % (nebula, plasma: size of the shapes)
	double meadow_hour; // time of day, 0..24
	gboolean meadow_clock; // the real time instead
	int meadow_wind, meadow_clouds; // % of normal, 0 = none
	uint32_t meadow_grass; // 0xRRGGBB
	int hands_angle; // degrees
	gboolean hands_random, hands_picture; // another angle each time; over the picture
	uint32_t hands_color; // else over this, 0xRRGGBB
	gboolean gen_drift; // move the whole picture a few pixels, slowly (OLED care)
	int bh_size, bh_x, bh_y, bh_tilt; // black hole: %, % across, % down, degrees
	Fit fit;
	Style style;
	int resolution; // % of the screen's pixels (normal, dither)
	gboolean sharp; // nearest-neighbour upscaling (pixel art) instead of smooth
	int fps;        // 0 = the video's own rate
	char *palette_source; // dither: auto (built from the picture), preset, custom
	int colors;           // dither, auto: how many colours
	char *palette;        // dither, preset: mono gray4 gameboy cga pico8 ega sepia rgb8 rgb64 rgb512
	char *custom_palette; // dither, custom: "#rrggbb;#rrggbb;…"
	char *dither;         // dither: bayer4 bayer8 diffusion none
	int columns;    // ASCII: characters across the screen (a character is twice as tall as wide)
	int pixel_size; // dither: screen pixels per dithered pixel (always crisp)
	char *charset;  // ASCII: classic detailed blocks binary
	char *ascii_color; // ASCII: true green amber white
	gboolean ascii_bg; // ASCII: tint the cell background with the colour
	gboolean pause_on_battery, slow_in_saver;
	int stop_below; // battery %, unplugged: paused below it (0: never)
	gboolean hw_decode; // GPU video decoders (NVDEC, VA-API): less CPU, ~80 MB more memory
} Config;

void config_load(Config *c);
void config_clear(Config *c);
gboolean config_equal(const Config *a, const Config *b);

// A frame: 32-bit BGRx pixels (= wl_shm XRGB8888 on little-endian), `stride` bytes per row.
typedef struct {
	uint8_t *data;
	int w, h, stride;
} Image;

// ---- effects.c ----

// Palettes: any list of colours, with a nearest-colour lookup table (5-bit RGB), so dithering
// costs the same for 2 colours or 256.
#define PALETTE_MAX 512
typedef struct Palette Palette;
Palette *palette_new(const uint32_t *colors, int n); // 0xRRGGBB
Palette *palette_preset(const char *name);
Palette *palette_parse(const char *list); // "#rrggbb;#rrggbb;…", NULL if empty
void palette_free(Palette *p);
int palette_colors(const Palette *p, const uint32_t **colors);
int palette_spread(const Palette *p); // ordered dither strength (0..255)

// Colour histogram of frames, for building a palette from the picture (median cut).
typedef struct Hist Hist;
Hist *hist_new(void);
void hist_free(Hist *h);
void hist_add(Hist *h, const Image *img);
// Up to n colours (darkest first) into `out`; returns how many.
int hist_palette(const Hist *h, int n, uint32_t *out);

// Dither `img` in place to `p`. method: bayer8 bayer4 diffusion none.
void effect_dither(Image *img, const Palette *p, const char *method);

// Each source pixel becomes a k×k block, from the top-left; whatever overflows `dst` is cut.
void effect_upscale_int(const Image *src, Image *dst, int k);

// Nearest-neighbour scale `src` to fill all of `dst`.
void effect_upscale_nearest(const Image *src, Image *dst);

// Copy `src` into `dst` according to fit: fill = centred crop, fit = centred with black bars,
// stretch = same size (the decoder already stretched it).
void effect_place(const Image *src, Image *dst, Fit fit);

typedef struct Ascii Ascii;
// Glyph atlas for cells `cell_h` px tall.
Ascii *ascii_new(int cell_h, const char *charset);
void ascii_free(Ascii *a);
int ascii_cell_w(const Ascii *a);
// A cell's key: glyph << 15 | rgb555 (the colour quantized to 4 bits per channel so noise and
// compression wobble don't redraw cells, stored as 5-bit fields). This is all a character needs:
// the GPU path (lnome_wallpaper_v1 text cells) sends exactly these, and the frame cache keeps them.
uint32_t ascii_cell_key(const Ascii *a, const uint8_t *bgrx);
// Keys for every pixel of `grid` (row by row, grid->w × grid->h).
void ascii_keys(const Ascii *a, const Image *grid, uint32_t *keys);
// The number of glyphs, and glyph i's coverage (cell_w × cell_h bytes).
int ascii_glyph_count(const Ascii *a);
const uint8_t *ascii_glyph(const Ascii *a, int i);
int ascii_cell_h(const Ascii *a);
// Per-cell state, to redraw only what changed: one key (glyph + colour) per cell.
#define ASCII_UNKNOWN 0xffffffffu
typedef void (*DamageFn)(void *data, int x, int y, int w, int h);

// One character per key of `keys` (cols × rows), drawn into `dst`. `off_x/off_y`: where the
// grid starts in `dst` (negative = cropped, positive = centred with black around).
// `drawn`: what `dst` currently holds (cols*rows keys, ASCII_UNKNOWN = redraw); only cells whose
// key changed are drawn. `shown`: the frame on screen now; cells that differ from it are passed
// to `damage` (merged into runs per row) along with cells redrawn in `dst`, and `shown` is
// updated. Returns how many cells were damaged (0 = nothing to commit).
int ascii_render(const Ascii *a, const uint32_t *keys, int cols, int rows, Image *dst, int off_x, int off_y,
	const char *color,
	gboolean colored_bg, uint32_t *drawn, uint32_t *shown, DamageFn damage, void *data);

// ---- blackhole.c ----

// The disk (in Schwarzschild radii) and its look; the same numbers are in niri's shader
// (src/render_helpers/shaders/scaled_surface.frag, via the lnome_wallpaper_v1 header).
#define BH_R_IN 3.0
#define BH_R_OUT 14.0
#define BH_G_MIN 0.2 // Doppler factor range stored in the map
#define BH_G_MAX 1.8
#define BH_SPEED 1.0    // turns per second at r = 1 (Keplerian: ∝ r^-1.5); ~15 s a turn mid-disk
#define BH_BEAMING 0.6  // how much of the Doppler brightening to show (1 = physical)
#define BH_EXPOSURE 4.2

// Where every pixel's light ray ends, w × h texels (0xAARRGGBB): alpha 0 = sky, RGB its colour
// (black = the hole); otherwise the disk: alpha = 1 + Doppler factor in 254 steps, RGB =
// (1 + radius in 4094 steps) << 12 | angle in 4096 steps. Takes a second or so (all cores).
typedef struct {
	double size;  // 1 = normal; bigger = closer
	double x, y;  // where the hole is, 0..1 across / down the screen
	double tilt;  // degrees the camera sits above the disk
	double stars; // 0 = none, 1 = normal
} BhParams;
uint32_t *bh_trace(int w, int h, const BhParams *p);
// The picture at time t (seconds), on the CPU: `map` (mw × mh) scaled to `dst`. variant: 0 gold,
// 1 white-hot, 2 blue, 3 ember.
void bh_shade(const uint32_t *map, int mw, int mh, double t, int variant, double speed, Image *dst);
