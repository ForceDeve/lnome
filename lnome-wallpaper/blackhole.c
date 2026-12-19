// Generated wallpaper: a black hole with a thin, glowing accretion disk, its light bent by gravity.
//
// The expensive part, following each pixel's light ray through curved space, depends only on
// the camera, so it's done once (bh_trace): each pixel learns where its ray ends, either a spot
// on the disk (radius, angle, and the Doppler factor of the gas there) or the lensed starfield.
// Every frame then only spins the disk: on the GPU (niri's shader, lnome_wallpaper_v1
// "generated"), or on the CPU here (bh_shade) for other compositors. Same maths in both; keep
// them in step with src/render_helpers/shaders/scaled_surface.frag.
//
// Units: Schwarzschild radius = 1. Light bending uses the exact Schwarzschild photon orbit,
// written as an acceleration in flat 3D space: x'' = -1.5 h² x / |x|⁵, h = |x × x'|.
#include "wallpaper.h"

#include <math.h>
#include <string.h>

#define CAM_DIST 26.0
#define CAM_ROLL (-7.0 * G_PI / 180.0)
#define FOV_Y (30.0 * G_PI / 180.0) // at size 1

typedef struct {
	double x, y, z;
} V3;

static inline V3 v3(double x, double y, double z) {
	return (V3){x, y, z};
}
static inline V3 add(V3 a, V3 b) {
	return v3(a.x + b.x, a.y + b.y, a.z + b.z);
}
static inline V3 mul(V3 a, double s) {
	return v3(a.x * s, a.y * s, a.z * s);
}
static inline double dot(V3 a, V3 b) {
	return a.x * b.x + a.y * b.y + a.z * b.z;
}
static inline V3 cross(V3 a, V3 b) {
	return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline V3 norm(V3 a) {
	return mul(a, 1.0 / sqrt(dot(a, a)));
}

static inline uint32_t hash32(uint32_t x) {
	x ^= x >> 16;
	x *= 0x7feb352d;
	x ^= x >> 15;
	x *= 0x846ca68b;
	x ^= x >> 16;
	return x;
}

// The stars behind the hole, for a ray leaving in direction d: a grid of cells on the sky, some
// holding a star (a small disc at a random spot in the cell); plus a faint band of the galaxy.
static uint32_t sky(V3 d, double density) {
	const double k = 260.0, radius = 1.1e-3;
	int cx = (int)floor(d.x * k), cy = (int)floor(d.y * k), cz = (int)floor(d.z * k);
	uint32_t h = hash32((uint32_t)cx * 73856093u ^ (uint32_t)cy * 19349663u ^ (uint32_t)cz * 83492791u);
	double r = 0, g = 0, b = 0;
	if (h % 1000 < (uint32_t)(90 * density)) {
		uint32_t h2 = hash32(h), h3 = hash32(h2);
		V3 c = norm(v3((cx + 0.2 + 0.6 * (h2 & 1023) / 1023.0) / k, (cy + 0.2 + 0.6 * (h2 >> 10 & 1023) / 1023.0) / k,
			(cz + 0.2 + 0.6 * (h2 >> 20 & 1023) / 1023.0) / k));
		double ang = acos(CLAMP(dot(d, c), -1.0, 1.0));
		double m = pow((h3 & 1023) / 1023.0, 5.0) * 0.85 + 0.1;
		m *= exp(-pow(ang / radius, 2.0) * 2.0);
		int tint = h3 >> 12 & 3;
		r = m * (tint == 0 ? 0.75 : 1.0), g = m * (tint == 3 ? 0.85 : 0.95), b = m * (tint == 1 ? 0.75 : 1.0);
	}
	// Galactic band: a great circle tilted against the disk.
	V3 pole = norm(v3(0.35, 0.8, 0.5));
	double band = exp(-pow(dot(d, pole) / 0.18, 2.0)) * 0.035 * MIN(density, 1.0);
	r += band * 0.9, g += band * 0.85, b += band;
	int R = (int)fmin(255, r * 255 + 0.5), G = (int)fmin(255, g * 255 + 0.5), B = (int)fmin(255, b * 255 + 0.5);
	return (uint32_t)R << 16 | (uint32_t)G << 8 | (uint32_t)B; // alpha 0 = sky
}

static inline V3 accel(V3 x, double h2) {
	double r2 = dot(x, x);
	return mul(x, -1.5 * h2 / (r2 * r2 * sqrt(r2)));
}

// One ray from the camera. Returns its map texel (see wallpaper.h).
static uint32_t trace(V3 pos, V3 dir, double stars) {
	V3 hv = cross(pos, dir);
	double h2 = dot(hv, hv);
	for (int i = 0; i < 4000; i++) {
		double r = sqrt(dot(pos, pos));
		if (r < 1.0)
			return 0; // fell in: black
		if (r > CAM_DIST * 1.6 && dot(pos, dir) > 0)
			return sky(norm(dir), stars);
		// Smaller steps near the hole, where paths bend hard.
		double dt = CLAMP(0.06 * (r - 0.9) * r / 2.0, 0.004, 1.5);
		// RK4.
		V3 k1v = accel(pos, h2), k1x = dir;
		V3 k2v = accel(add(pos, mul(k1x, dt / 2)), h2), k2x = add(dir, mul(k1v, dt / 2));
		V3 k3v = accel(add(pos, mul(k2x, dt / 2)), h2), k3x = add(dir, mul(k2v, dt / 2));
		V3 k4v = accel(add(pos, mul(k3x, dt)), h2), k4x = add(dir, mul(k3v, dt));
		V3 npos = add(pos, mul(add(add(k1x, mul(k2x, 2)), add(mul(k3x, 2), k4x)), dt / 6));
		V3 ndir = add(dir, mul(add(add(k1v, mul(k2v, 2)), add(mul(k3v, 2), k4v)), dt / 6));
		if ((pos.y > 0) != (npos.y > 0)) { // crossed the disk plane
			double f = pos.y / (pos.y - npos.y);
			V3 p = add(pos, mul(add(npos, mul(pos, -1)), f));
			double rr = sqrt(p.x * p.x + p.z * p.z);
			if (rr >= BH_R_IN && rr <= BH_R_OUT) {
				// The gas orbits anticlockwise seen from above, at the circular-orbit speed.
				V3 vel = v3(-p.z / rr, 0, p.x / rr);
				double beta = sqrt(0.5 / (rr - 1.0)), gamma = 1.0 / sqrt(1.0 - beta * beta);
				V3 toward_cam = mul(norm(add(mul(ndir, 1 - f), mul(dir, f))), -1);
				double g = sqrt(1.0 - 1.0 / rr) / (gamma * (1.0 - beta * dot(vel, toward_cam)));
				g = CLAMP(g, BH_G_MIN, BH_G_MAX);
				uint32_t rc = 1 + (uint32_t)lround((rr - BH_R_IN) / (BH_R_OUT - BH_R_IN) * 4094.0);
				double phi = atan2(p.z, p.x) / (2 * G_PI);
				phi -= floor(phi);
				uint32_t ac = (uint32_t)(phi * 4096.0) & 4095;
				uint32_t gc = 1 + (uint32_t)lround((g - BH_G_MIN) / (BH_G_MAX - BH_G_MIN) * 254.0);
				return gc << 24 | rc << 12 | ac;
			}
		}
		pos = npos, dir = ndir;
	}
	return 0;
}

typedef struct {
	uint32_t *map;
	int w, h;       // the screen
	BhGrid g;       // what's worked out: every pixel is a 1 × 1 character
	gint next_row;
	V3 cam, fwd, right, up;
	double tan_half, px, py, stars;
} Job;

static gpointer worker(gpointer data) {
	Job *j = data;
	int y;
	while ((y = g_atomic_int_add(&j->next_row, 1)) < j->g.rows) {
		for (int x = 0; x < j->g.cols; x++) {
			int px = j->g.ox + x * j->g.cw + j->g.cw / 2, py = j->g.oy + y * j->g.ch + j->g.ch / 2;
			// Off-centre projection: the hole lands at (px, py) on the screen.
			double sx = (2.0 * (px + 0.5) / j->w - 2.0 * j->px) * j->tan_half * j->w / j->h;
			double sy = (2.0 * j->py - 2.0 * (py + 0.5) / j->h) * j->tan_half;
			V3 dir = norm(add(j->fwd, add(mul(j->right, sx), mul(j->up, sy))));
			j->map[(size_t)y * j->g.cols + x] = trace(j->cam, dir, j->stars);
		}
	}
	return NULL;
}

uint32_t *bh_trace(int w, int h, const BhParams *p, const BhGrid *grid) {
	Job j = {.w = w, .h = h, .g = grid->cols > 0 ? *grid : (BhGrid){w, h, 1, 1, 0, 0}};
	j.map = g_new(uint32_t, (size_t)j.g.cols * j.g.rows);
	double elev = CLAMP(p->tilt, 0.5, 80.0) * G_PI / 180.0;
	j.cam = v3(0, CAM_DIST * sin(elev), -CAM_DIST * cos(elev));
	j.px = p->x, j.py = p->y, j.stars = MAX(p->stars, 0.0);
	j.fwd = norm(mul(j.cam, -1));
	V3 right = norm(cross(v3(0, 1, 0), j.fwd));
	V3 up = cross(j.fwd, right);
	j.right = add(mul(right, cos(CAM_ROLL)), mul(up, sin(CAM_ROLL)));
	j.up = add(mul(up, cos(CAM_ROLL)), mul(right, -sin(CAM_ROLL)));
	j.tan_half = tan(FOV_Y / 2) / CLAMP(p->size, 0.1, 10.0);
	int n = CLAMP((int)g_get_num_processors(), 1, 16);
	GThread *t[16];
	for (int i = 0; i < n; i++)
		t[i] = g_thread_new("lnome-bh", worker, &j);
	for (int i = 0; i < n; i++)
		g_thread_join(t[i]);
	return j.map;
}

// ---- shading (CPU copy of the shader) --------------------------------------------------------

static inline double fract(double x) {
	return x - floor(x);
}
static inline double mixd(double a, double b, double t) {
	return a + (b - a) * t;
}
static inline double smooth(double e0, double e1, double x) {
	double t = CLAMP((x - e0) / (e1 - e0), 0.0, 1.0);
	return t * t * (3 - 2 * t);
}
static inline double hash2(double x, double y) {
	return fract(sin(x * 12.9898 + y * 78.233) * 43758.5453);
}
// Value noise, periodic in x with period `per`.
static double vnoise(double x, double y, double per) {
	double ix = floor(x), iy = floor(y), fx = x - ix, fy = y - iy;
	double ux = fx * fx * (3 - 2 * fx), uy = fy * fy * (3 - 2 * fy);
	double x0 = fmod(ix, per), x1 = fmod(ix + 1, per);
	double a = hash2(x0, iy), b = hash2(x1, iy), c = hash2(x0, iy + 1), d = hash2(x1, iy + 1);
	return mixd(mixd(a, b, ux), mixd(c, d, ux), uy);
}

static double disk_tex(double a, double r) {
	double n = 0.5 * vnoise(a * 24.0, r * 1.6, 24.0) + 0.3 * vnoise(a * 64.0, r * 4.0, 64.0) +
		   0.2 * vnoise(a * 160.0, r * 9.0, 160.0);
	double clumps = vnoise(a * 9.0, r * 0.7, 9.0);
	double rings = 0.7 + 0.3 * vnoise(0.5, r * 3.1, 1e4);
	return (0.35 + 0.65 * n * n * 1.8) * rings * (0.2 + 1.9 * clumps * clumps * clumps);
}

static void hot_ramp(double t, int variant, double out[3]) {
	static const double stops[4][3][3] = {
		{{0.55, 0.12, 0.03}, {1.0, 0.45, 0.1}, {1.0, 0.9, 0.68}},  // gold
		{{0.6, 0.35, 0.2}, {1.0, 0.8, 0.6}, {1.0, 0.98, 0.95}},    // white-hot
		{{0.05, 0.1, 0.45}, {0.25, 0.5, 1.0}, {0.85, 0.93, 1.0}},  // blue
		{{0.35, 0.02, 0.01}, {0.9, 0.18, 0.04}, {1.0, 0.6, 0.25}}, // ember
	};
	const double(*s)[3] = stops[CLAMP(variant, 0, 3)];
	for (int i = 0; i < 3; i++)
		out[i] = t < 0.5 ? mixd(s[0][i], s[1][i], CLAMP(t / 0.5, 0.0, 1.0)) : mixd(s[1][i], s[2][i], CLAMP((t - 0.5) / 0.6, 0.0, 1.0));
}

// Same as gen_black_hole in niri's shader.
static void bh_disk_color(double r, double phi, double g, double t, int variant, double speed, double rgb[3]) {
	// The whole disk turns at the speed of its middle; the faster inner part runs in two layers
	// that take turns, so the pattern never winds up into rings.
	double wref = speed * pow(6.0, -1.5), dw = speed * pow(r, -1.5) - wref;
	double base = phi - fract(t * wref);
	const double P = 24.0;
	double c0 = fract(t / P), c1 = fract(t / P + 0.5);
	double d0 = disk_tex(fract(base - dw * c0 * P), r), d1 = disk_tex(fract(base - dw * c1 * P), r);
	double dens = mixd(d1, d0, 1.0 - fabs(2.0 * c0 - 1.0));
	double x = r / BH_R_IN;
	double prof = pow(x, -3.0) * (1.0 - 1.0 / sqrt(x)) / 0.0566;
	prof *= 1.0 - smooth(BH_R_OUT * 0.7, BH_R_OUT, r);
	double gb = mixd(1.0, g, BH_BEAMING);
	double I = prof * dens * gb * gb * gb;
	double temp = CLAMP(0.28 + 0.62 * pow(prof, 0.45) * gb, 0.0, 1.2);
	double c[3];
	hot_ramp(temp, variant, c);
	double e = 1.0 - exp(-I * BH_EXPOSURE);
	for (int i = 0; i < 3; i++)
		rgb[i] = c[i] * e;
}

void bh_shade(const uint32_t *map, int mw, int mh, double t, int variant, double speed, Image *dst) {
	for (int y = 0; y < dst->h; y++) {
		uint32_t *row = (uint32_t *)(dst->data + (size_t)y * dst->stride);
		const uint32_t *src = map + (size_t)(y * mh / dst->h) * mw;
		for (int x = 0; x < dst->w; x++) {
			uint32_t v = src[x * mw / dst->w];
			uint32_t gc = v >> 24;
			if (!gc) {
				row[x] = 0xff000000 | v;
				continue;
			}
			double r = BH_R_IN + ((v >> 12 & 4095) - 1) / 4094.0 * (BH_R_OUT - BH_R_IN);
			double phi = (v & 4095) / 4096.0;
			double g = BH_G_MIN + (gc - 1) / 254.0 * (BH_G_MAX - BH_G_MIN);
			double c[3];
			bh_disk_color(r, phi, g, t, variant, speed, c);
			row[x] = 0xff000000 | (uint32_t)lround(fmin(c[0], 1) * 255) << 16 |
				 (uint32_t)lround(fmin(c[1], 1) * 255) << 8 | (uint32_t)lround(fmin(c[2], 1) * 255);
		}
	}
}
