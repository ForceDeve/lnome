// lnome-wallpaper: pixel effects. Everything works on BGRx (byte 0 = blue).
#include "wallpaper.h"

#include <cairo.h>
#include <math.h>
#include <string.h>

static inline uint8_t luma(const uint8_t *p) {
	return (uint8_t)((p[2] * 54 + p[1] * 183 + p[0] * 19) >> 8);
}

// ---- palettes -------------------------------------------------------------------------------

struct Palette {
	int n;
	uint32_t colors[PALETTE_MAX]; // 0xRRGGBB
	uint16_t lut[32768];          // 5-bit RGB → nearest colour
	int spread;                   // typical distance between colours (ordered dither strength)
};

static inline int cdist(int r1, int g1, int b1, int r2, int g2, int b2) {
	int dr = r1 - r2, dg = g1 - g2, db = b1 - b2;
	return 2 * dr * dr + 4 * dg * dg + 3 * db * db; // roughly how the eye weighs them
}

Palette *palette_new(const uint32_t *colors, int n) {
	if (n < 1)
		return NULL;
	Palette *p = g_new0(Palette, 1);
	p->n = MIN(n, PALETTE_MAX);
	memcpy(p->colors, colors, sizeof(uint32_t) * p->n);
	for (int i = 0; i < 32768; i++) {
		int r = (i >> 10) * 255 / 31, g = ((i >> 5) & 31) * 255 / 31, b = (i & 31) * 255 / 31;
		int best = 0, bd = INT32_MAX;
		for (int k = 0; k < p->n; k++) {
			uint32_t c = p->colors[k];
			int d = cdist(r, g, b, c >> 16, (c >> 8) & 0xff, c & 0xff);
			if (d < bd)
				bd = d, best = k;
		}
		p->lut[i] = (uint16_t)best;
	}
	// Ordered dither moves each pixel by up to half the gap between neighbouring colours.
	long sum = 0;
	for (int k = 0; k < p->n; k++) {
		int bd = INT32_MAX;
		uint32_t a = p->colors[k];
		for (int j = 0; j < p->n; j++) {
			if (j == k)
				continue;
			uint32_t c = p->colors[j];
			int dr = (int)(a >> 16) - (int)(c >> 16), dg = (int)((a >> 8) & 0xff) - (int)((c >> 8) & 0xff),
			    db = (int)(a & 0xff) - (int)(c & 0xff);
			bd = MIN(bd, dr * dr + dg * dg + db * db);
		}
		sum += p->n > 1 ? (long)sqrt((double)bd) : 0;
	}
	p->spread = p->n > 1 ? (int)(sum / p->n) : 0;
	return p;
}

void palette_free(Palette *p) {
	g_free(p);
}

int palette_spread(const Palette *p) {
	return p->spread;
}

int palette_colors(const Palette *p, const uint32_t **colors) {
	*colors = p->colors;
	return p->n;
}

static const uint32_t P_MONO[] = {0x000000, 0xffffff};
static const uint32_t P_GRAY4[] = {0x000000, 0x555555, 0xaaaaaa, 0xffffff};
static const uint32_t P_GAMEBOY[] = {0x0f380f, 0x306230, 0x8bac0f, 0x9bbc0f};
static const uint32_t P_CGA[] = {0x000000, 0x55ffff, 0xff55ff, 0xffffff};
static const uint32_t P_PICO8[] = {0x000000, 0x1d2b53, 0x7e2553, 0x008751, 0xab5236, 0x5f574f, 0xc2c3c7, 0xfff1e8,
	0xff004d, 0xffa300, 0xffec27, 0x00e436, 0x29adff, 0x83769c, 0xff77a8, 0xffccaa};
static const uint32_t P_EGA[] = {0x000000, 0x0000aa, 0x00aa00, 0x00aaaa, 0xaa0000, 0xaa00aa, 0xaa5500, 0xaaaaaa,
	0x555555, 0x5555ff, 0x55ff55, 0x55ffff, 0xff5555, 0xff55ff, 0xffff55, 0xffffff};
static const uint32_t P_SEPIA[] = {0x1b1209, 0x3d2a17, 0x63472a, 0x8c6a43, 0xb5925f, 0xdcc08a, 0xf6e7c1};

// RGB cube with `levels` steps per channel.
static int cube(int levels, uint32_t *out) {
	int n = 0;
	for (int r = 0; r < levels; r++)
		for (int g = 0; g < levels; g++)
			for (int b = 0; b < levels; b++)
				out[n++] = (uint32_t)(r * 255 / (levels - 1)) << 16 | (uint32_t)(g * 255 / (levels - 1)) << 8 |
					   (uint32_t)(b * 255 / (levels - 1));
	return n;
}

Palette *palette_preset(const char *name) {
	static const struct {
		const char *name;
		const uint32_t *c;
		int n;
	} fixed[] = {
		{"mono", P_MONO, 2},   {"gray4", P_GRAY4, 4},	 {"gameboy", P_GAMEBOY, 4}, {"cga", P_CGA, 4},
		{"pico8", P_PICO8, 16}, {"ega", P_EGA, 16},	 {"sepia", P_SEPIA, 7},
	};
	for (size_t i = 0; i < G_N_ELEMENTS(fixed); i++)
		if (!g_strcmp0(fixed[i].name, name))
			return palette_new(fixed[i].c, fixed[i].n);
	uint32_t c[PALETTE_MAX];
	int levels = !g_strcmp0(name, "rgb8") ? 2 : !g_strcmp0(name, "rgb512") ? 8 : 4;
	return palette_new(c, cube(levels, c));
}

Palette *palette_parse(const char *list) {
	if (!list)
		return NULL;
	uint32_t c[PALETTE_MAX];
	int n = 0;
	g_auto(GStrv) parts = g_strsplit_set(list, ";, \n", -1);
	for (char **p = parts; *p && n < PALETTE_MAX; p++) {
		const char *s = *p + (**p == '#');
		if (strlen(s) == 6 && g_ascii_isxdigit(s[0]))
			c[n++] = (uint32_t)g_ascii_strtoull(s, NULL, 16);
	}
	return n ? palette_new(c, n) : NULL;
}

// ---- building a palette from the picture (median cut) ---------------------------------------

struct Hist {
	uint32_t count[32768]; // 5-bit RGB
};

Hist *hist_new(void) {
	return g_new0(Hist, 1);
}

void hist_free(Hist *h) {
	g_free(h);
}

void hist_add(Hist *h, const Image *img) {
	// Every pixel of a small frame, every 2nd/4th of a big one: plenty for a palette.
	int step = img->w * img->h > 400000 ? 4 : img->w * img->h > 100000 ? 2 : 1;
	for (int y = 0; y < img->h; y += step) {
		const uint8_t *row = img->data + (size_t)y * img->stride;
		for (int x = 0; x < img->w; x += step) {
			const uint8_t *p = row + 4 * x;
			h->count[(p[2] >> 3) << 10 | (p[1] >> 3) << 5 | (p[0] >> 3)]++;
		}
	}
}

typedef struct {
	uint16_t bin;
	uint32_t count;
} Bin;

static int sort_ch;
static int bin_cmp(const void *a, const void *b) {
	int ba = ((const Bin *)a)->bin, bb = ((const Bin *)b)->bin;
	int va = (ba >> (10 - 5 * sort_ch)) & 31, vb = (bb >> (10 - 5 * sort_ch)) & 31;
	return va - vb;
}

int hist_palette(const Hist *h, int n, uint32_t *out) {
	Bin *bins = g_new(Bin, 32768);
	int nb = 0;
	for (int i = 0; i < 32768; i++)
		if (h->count[i])
			bins[nb++] = (Bin){(uint16_t)i, h->count[i]};
	if (nb == 0) {
		g_free(bins);
		return 0;
	}
	// Boxes are ranges of `bins`. Split the box with the widest colour range (weighted by how
	// many pixels it has) at its median, until there are n boxes or nothing left to split.
	typedef struct {
		int lo, hi; // [lo, hi)
	} Box;
	Box *boxes = g_new(Box, MAX(n, 1));
	int nboxes = 1;
	boxes[0] = (Box){0, nb};
	while (nboxes < n) {
		int best = -1, best_ch = 0;
		double best_score = 0;
		for (int i = 0; i < nboxes; i++) {
			if (boxes[i].hi - boxes[i].lo < 2)
				continue;
			int mn[3] = {31, 31, 31}, mx[3] = {0, 0, 0};
			uint64_t total = 0;
			for (int k = boxes[i].lo; k < boxes[i].hi; k++) {
				for (int c = 0; c < 3; c++) {
					int v = (bins[k].bin >> (10 - 5 * c)) & 31;
					mn[c] = MIN(mn[c], v), mx[c] = MAX(mx[c], v);
				}
				total += bins[k].count;
			}
			int ch = 0;
			for (int c = 1; c < 3; c++)
				if (mx[c] - mn[c] > mx[ch] - mn[ch])
					ch = c;
			double score = (double)(mx[ch] - mn[ch]) * sqrt((double)total);
			if (score > best_score)
				best_score = score, best = i, best_ch = ch;
		}
		if (best < 0)
			break;
		Box b = boxes[best];
		sort_ch = best_ch;
		qsort(bins + b.lo, (size_t)(b.hi - b.lo), sizeof(Bin), bin_cmp);
		uint64_t total = 0, acc = 0;
		for (int k = b.lo; k < b.hi; k++)
			total += bins[k].count;
		int mid = b.lo + 1;
		for (int k = b.lo; k < b.hi - 1; k++) {
			acc += bins[k].count;
			if (acc * 2 >= total) {
				mid = k + 1;
				break;
			}
		}
		boxes[best] = (Box){b.lo, mid};
		boxes[nboxes++] = (Box){mid, b.hi};
	}
	for (int i = 0; i < nboxes; i++) {
		double r = 0, g = 0, bl = 0, total = 0;
		for (int k = boxes[i].lo; k < boxes[i].hi; k++) {
			double w = bins[k].count;
			r += w * (bins[k].bin >> 10), g += w * ((bins[k].bin >> 5) & 31), bl += w * (bins[k].bin & 31);
			total += w;
		}
		int R = (int)(r / total * 255 / 31 + 0.5), G = (int)(g / total * 255 / 31 + 0.5),
		    B = (int)(bl / total * 255 / 31 + 0.5);
		out[i] = (uint32_t)R << 16 | (uint32_t)G << 8 | (uint32_t)B;
	}
	// Darkest first: stable, readable order for the palette editor.
	for (int i = 1; i < nboxes; i++)
		for (int j = i; j > 0; j--) {
			uint32_t a = out[j - 1], c = out[j];
			int la = (int)(a >> 16) * 2 + (int)((a >> 8) & 0xff) * 5 + (int)(a & 0xff);
			int lc = (int)(c >> 16) * 2 + (int)((c >> 8) & 0xff) * 5 + (int)(c & 0xff);
			if (lc >= la)
				break;
			out[j - 1] = c, out[j] = a;
		}
	g_free(boxes);
	g_free(bins);
	return nboxes;
}

// ---- dithering ------------------------------------------------------------------------------

static const uint8_t BAYER8[8][8] = {
	{0, 32, 8, 40, 2, 34, 10, 42},  {48, 16, 56, 24, 50, 18, 58, 26}, {12, 44, 4, 36, 14, 46, 6, 38},
	{60, 28, 52, 20, 62, 30, 54, 22}, {3, 35, 11, 43, 1, 33, 9, 41},  {51, 19, 59, 27, 49, 17, 57, 25},
	{15, 47, 7, 39, 13, 45, 5, 37},  {63, 31, 55, 23, 61, 29, 53, 21},
};
static const uint8_t BAYER4[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};

static inline uint8_t clamp8(int v) {
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

static inline uint32_t nearest(const Palette *p, int r, int g, int b) {
	return p->colors[p->lut[(clamp8(r) >> 3) << 10 | (clamp8(g) >> 3) << 5 | (clamp8(b) >> 3)]];
}

uint32_t palette_snap(const Palette *p, int r, int g, int b) {
	return nearest(p, r, g, b);
}

static inline void put(uint8_t *px, uint32_t c) {
	px[0] = c & 0xff, px[1] = (c >> 8) & 0xff, px[2] = (c >> 16) & 0xff, px[3] = 255;
}

static void dither_ordered(Image *img, const Palette *p, int n) {
	// Offset per matrix cell, in [-spread/2, spread/2).
	int off[64];
	int cells = n * n;
	for (int t = 0; t < cells; t++)
		off[t] = n == 1 ? 0 : (int)(((t + 0.5) / cells - 0.5) * p->spread);
	for (int y = 0; y < img->h; y++) {
		uint8_t *row = img->data + (size_t)y * img->stride;
		for (int x = 0; x < img->w; x++) {
			int o = n == 8 ? off[BAYER8[y & 7][x & 7]] : n == 4 ? off[BAYER4[y & 3][x & 3]] : 0;
			uint8_t *px = row + 4 * x;
			put(px, nearest(p, px[2] + o, px[1] + o, px[0] + o));
		}
	}
}

// Floyd–Steinberg. Looks best on still pictures (in video the pattern crawls).
static void dither_diffusion(Image *img, const Palette *p) {
	int w = img->w;
	int *cur = g_new0(int, (size_t)(w + 2) * 3), *next = g_new0(int, (size_t)(w + 2) * 3);
	for (int y = 0; y < img->h; y++) {
		uint8_t *row = img->data + (size_t)y * img->stride;
		memset(next, 0, sizeof(int) * (size_t)(w + 2) * 3);
		for (int x = 0; x < w; x++) {
			uint8_t *px = row + 4 * x;
			int v[3] = {px[2] + cur[(x + 1) * 3] / 16, px[1] + cur[(x + 1) * 3 + 1] / 16, px[0] + cur[(x + 1) * 3 + 2] / 16};
			uint32_t c = nearest(p, v[0], v[1], v[2]);
			int q[3] = {(int)(c >> 16), (int)((c >> 8) & 0xff), (int)(c & 0xff)};
			for (int k = 0; k < 3; k++) {
				int err = CLAMP(v[k], -64, 320) - q[k];
				cur[(x + 2) * 3 + k] += err * 7;
				next[x * 3 + k] += err * 3;
				next[(x + 1) * 3 + k] += err * 5;
				next[(x + 2) * 3 + k] += err;
			}
			put(px, c);
		}
		int *t = cur;
		cur = next, next = t;
	}
	g_free(cur);
	g_free(next);
}

void effect_dither(Image *img, const Palette *p, const char *method) {
	if (!p)
		return;
	if (!g_strcmp0(method, "diffusion"))
		dither_diffusion(img, p);
	else
		dither_ordered(img, p, !g_strcmp0(method, "none") ? 1 : !g_strcmp0(method, "bayer4") ? 4 : 8);
}

// ---- scaling / placing ----------------------------------------------------------------------

void effect_upscale_nearest(const Image *src, Image *dst) {
	uint32_t *xmap = g_new(uint32_t, dst->w);
	for (int x = 0; x < dst->w; x++)
		xmap[x] = (uint32_t)((int64_t)x * src->w / dst->w);
	int prev_sy = -1;
	for (int y = 0; y < dst->h; y++) {
		int sy = (int)((int64_t)y * src->h / dst->h);
		uint32_t *d = (uint32_t *)(dst->data + (size_t)y * dst->stride);
		if (sy == prev_sy) { // same source row: copy the row above
			memcpy(d, dst->data + (size_t)(y - 1) * dst->stride, (size_t)dst->w * 4);
			continue;
		}
		const uint32_t *s = (const uint32_t *)(src->data + (size_t)sy * src->stride);
		for (int x = 0; x < dst->w; x++)
			d[x] = s[xmap[x]];
		prev_sy = sy;
	}
	g_free(xmap);
}

void effect_upscale_int(const Image *src, Image *dst, int k) {
	for (int y = 0; y < dst->h; y++) {
		uint32_t *d = (uint32_t *)(dst->data + (size_t)y * dst->stride);
		if (y % k) { // same source row: copy the row above
			memcpy(d, dst->data + (size_t)(y - 1) * dst->stride, (size_t)dst->w * 4);
			continue;
		}
		const uint32_t *s = (const uint32_t *)(src->data + (size_t)MIN(y / k, src->h - 1) * src->stride);
		for (int x = 0, sx = 0; x < dst->w; sx++)
			for (int i = 0; i < k && x < dst->w; i++)
				d[x++] = s[MIN(sx, src->w - 1)];
	}
}

void effect_place(const Image *src, Image *dst, Fit fit) {
	(void)fit; // centred either way: bigger (fill) gets cropped, smaller (fit) gets black bars
	int ox = (src->w - dst->w) / 2, oy = (src->h - dst->h) / 2;
	if (src->w < dst->w || src->h < dst->h)
		for (int y = 0; y < dst->h; y++)
			memset(dst->data + (size_t)y * dst->stride, 0, (size_t)dst->w * 4);
	int x0 = MAX(0, -ox), y0 = MAX(0, -oy);
	int w = MIN(dst->w - x0, src->w - MAX(ox, 0)), h = MIN(dst->h - y0, src->h - MAX(oy, 0));
	for (int y = 0; y < h; y++)
		memcpy(dst->data + (size_t)(y0 + y) * dst->stride + 4 * (size_t)x0,
			src->data + (size_t)(MAX(oy, 0) + y) * src->stride + 4 * (size_t)MAX(ox, 0), (size_t)w * 4);
}

// ---- ASCII ----------------------------------------------------------------------------------

struct Ascii {
	int cw, ch, n;
	uint8_t *glyphs; // n × (cw*ch) coverage, darkest glyph first
};

static const char *ramp_for(const char *charset) {
	if (!g_strcmp0(charset, "detailed"))
		return " .'`^\",:;Il!i><~+_-?][}{1)(|\\/tfjrxnuvczXYUJCLQ0OZmwqpdbkhao*#MW&8%B@$";
	if (!g_strcmp0(charset, "binary"))
		return " 01";
	return " .:-=+*#%@";
}

// Shaded blocks drawn as patterns (crisp at any size, no font needed): ' ' ░ ▒ ▓ █.
static void block_glyph(uint8_t *g, int cw, int ch, int level) {
	for (int y = 0; y < ch; y++)
		for (int x = 0; x < cw; x++) {
			gboolean on;
			switch (level) {
			case 0: on = FALSE; break;
			case 1: on = (x % 2 == 0) && (y % 2 == 0); break;
			case 2: on = (x + y) % 2 == 0; break;
			case 3: on = !((x % 2 == 1) && (y % 2 == 1)); break;
			default: on = TRUE;
			}
			g[y * cw + x] = on ? 255 : 0;
		}
}

Ascii *ascii_new(int cell_h, const char *charset) {
	Ascii *a = g_new0(Ascii, 1);
	a->ch = MAX(cell_h, 4);
	a->cw = MAX(a->ch / 2, 2);
	size_t gsize = (size_t)a->cw * a->ch;

	if (!g_strcmp0(charset, "blocks")) {
		a->n = 5;
		a->glyphs = g_malloc0(gsize * a->n);
		for (int i = 0; i < a->n; i++)
			block_glyph(a->glyphs + gsize * i, a->cw, a->ch, i);
		return a;
	}

	const char *ramp = ramp_for(charset);
	a->n = (int)g_utf8_strlen(ramp, -1);
	a->glyphs = g_malloc0(gsize * a->n);
	int stride = cairo_format_stride_for_width(CAIRO_FORMAT_A8, a->cw);
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_A8, a->cw, a->ch);
	cairo_t *cr = cairo_create(s);
	cairo_select_font_face(cr, "monospace", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, a->ch * 0.92);
	cairo_font_extents_t fe;
	cairo_font_extents(cr, &fe);
	const char *p = ramp;
	for (int i = 0; i < a->n; i++, p = g_utf8_next_char(p)) {
		char ch[8] = {0};
		memcpy(ch, p, g_utf8_next_char(p) - p);
		cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
		cairo_paint(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
		cairo_text_extents_t te;
		cairo_text_extents(cr, ch, &te);
		cairo_move_to(cr, (a->cw - te.x_advance) / 2, (a->ch - (fe.ascent + fe.descent)) / 2 + fe.ascent);
		cairo_show_text(cr, ch);
		cairo_surface_flush(s);
		const uint8_t *src = cairo_image_surface_get_data(s);
		for (int y = 0; y < a->ch; y++)
			memcpy(a->glyphs + gsize * i + (size_t)y * a->cw, src + (size_t)y * stride, a->cw);
	}
	cairo_destroy(cr);
	cairo_surface_destroy(s);
	return a;
}

void ascii_free(Ascii *a) {
	if (a) {
		g_free(a->glyphs);
		g_free(a);
	}
}

int ascii_cell_w(const Ascii *a) {
	return a->cw;
}

int ascii_cell_h(const Ascii *a) {
	return a->ch;
}

static void draw_cell(const Ascii *a, Image *dst, int x0, int y0, uint32_t key, uint32_t mono, gboolean colored_bg) {
	int gi = (int)(key >> 15);
	// Colour from the key (5 bits per channel), so equal keys draw identical pixels.
	int r = (int)((key >> 10) & 31) * 255 / 31, gc = (int)((key >> 5) & 31) * 255 / 31, b = (int)(key & 31) * 255 / 31;
	const uint8_t *g = a->glyphs + (size_t)a->cw * a->ch * gi;
	int l = gi * 255 / MAX(a->n - 1, 1);

	// Foreground: the colour at full brightness (the glyph already says how bright), or a fixed
	// phosphor colour.
	int fr, fg, fb;
	if (mono) {
		fr = mono >> 16, fg = (mono >> 8) & 0xff, fb = mono & 0xff;
	} else {
		int m = MAX(MAX(r, gc), MAX(b, 8));
		fr = r * 255 / m, fg = gc * 255 / m, fb = b * 255 / m;
	}
	int br = 0, bgc = 0, bb = 0;
	if (colored_bg) {
		if (mono)
			br = fr * l / 900, bgc = fg * l / 900, bb = fb * l / 900;
		else
			br = r * 3 / 10, bgc = gc * 3 / 10, bb = b * 3 / 10;
	}

	int ys = MAX(0, -y0), ye = MIN(a->ch, dst->h - y0);
	int xs = MAX(0, -x0), xe = MIN(a->cw, dst->w - x0);
	for (int y = ys; y < ye; y++) {
		uint8_t *d = dst->data + (size_t)(y0 + y) * dst->stride + 4 * (size_t)(x0 + xs);
		const uint8_t *gr = g + (size_t)y * a->cw + xs;
		for (int x = xs; x < xe; x++, d += 4, gr++) {
			int al = *gr;
			d[0] = (uint8_t)(bb + ((fb - bb) * al >> 8));
			d[1] = (uint8_t)(bgc + ((fg - bgc) * al >> 8));
			d[2] = (uint8_t)(br + ((fr - br) * al >> 8));
			d[3] = 255;
		}
	}
}

uint32_t ascii_cell_key(const Ascii *a, const uint8_t *c) {
#define Q(v) ((uint32_t)(((v) >> 4) << 1 | ((v) >> 7)))
	uint32_t gi = (uint32_t)(luma(c) * a->n / 256);
	return gi << 15 | Q(c[2]) << 10 | Q(c[1]) << 5 | Q(c[0]);
#undef Q
}

int ascii_glyph_count(const Ascii *a) {
	return a->n;
}

const uint8_t *ascii_glyph(const Ascii *a, int i) {
	return a->glyphs + (size_t)a->cw * a->ch * i;
}

void ascii_keys(const Ascii *a, const Image *grid, uint32_t *keys) {
	for (int y = 0; y < grid->h; y++) {
		const uint8_t *row = grid->data + (size_t)y * grid->stride;
		for (int x = 0; x < grid->w; x++)
			*keys++ = ascii_cell_key(a, row + 4 * x);
	}
}

int ascii_render(const Ascii *a, const uint32_t *keys, int cols, int rows, Image *dst, int off_x, int off_y,
	const char *color, gboolean colored_bg, uint32_t *drawn, uint32_t *shown, DamageFn damage, void *data) {
	uint32_t mono = 0;
	if (!g_strcmp0(color, "green"))
		mono = 0x33ff66;
	else if (!g_strcmp0(color, "amber"))
		mono = 0xffb000;
	else if (!g_strcmp0(color, "white"))
		mono = 0xe8e8e8;

	// A fresh buffer: clear the parts no cell covers (fit, or sizes not a multiple of the cell).
	if (drawn[0] == ASCII_UNKNOWN)
		for (int y = 0; y < dst->h; y++)
			memset(dst->data + (size_t)y * dst->stride, 0, (size_t)dst->w * 4);

	int changed = 0;
	for (int gy = 0; gy < rows; gy++) {
		int y0 = off_y + gy * a->ch;
		if (y0 + a->ch <= 0 || y0 >= dst->h)
			continue;
		// One damage rectangle per text row (first to last changed cell): a few dozen rectangles a
		// frame instead of hundreds, which is what the compositor's damage tracking likes.
		int first = -1, last = -1;
		for (int gx = 0; gx < cols; gx++) {
			gboolean differs = FALSE;
			int x0 = off_x + gx * a->cw;
			if (x0 + a->cw > 0 && x0 < dst->w) {
				size_t i = (size_t)gy * cols + gx;
				uint32_t key = keys[i];
				// Damage what changes on screen, and what changed in this buffer since it was last
				// on screen (the compositor may keep a texture per buffer and update only damage).
				if (drawn[i] != key) {
					draw_cell(a, dst, x0, y0, key, mono, colored_bg);
					drawn[i] = key;
					differs = TRUE;
				}
				if (shown[i] != key) {
					shown[i] = key;
					differs = TRUE;
				}
				changed += differs;
			}
			if (differs) {
				if (first < 0)
					first = gx;
				last = gx;
			}
		}
		if (first >= 0 && damage) {
			int x = MAX(off_x + first * a->cw, 0), xe = MIN(off_x + (last + 1) * a->cw, dst->w);
			int ya = MAX(y0, 0), yb = MIN(y0 + a->ch, dst->h);
			if (xe > x && yb > ya)
				damage(data, x, ya, xe - x, yb - ya);
		}
	}
	return changed;
}
