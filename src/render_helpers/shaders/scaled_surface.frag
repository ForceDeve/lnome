#version 100

//_DEFINES_

#if defined(EXTERNAL)
#extension GL_OES_EGL_image_external : require
#endif

precision highp float;
#if defined(EXTERNAL)
uniform samplerExternalOES tex;
#else
uniform sampler2D tex;
#endif

uniform float alpha;
varying vec2 v_coords;

#if defined(DEBUG_FLAGS)
uniform float tint;
#endif

// lnome_wallpaper_v1 scaling. mode 1 = sharp: every buffer pixel a crisp block. mode 2 = text
// cells: the buffer is a header row, a grid of character cells (glyph << 15 | rgb555, one texel
// each) and the font; this expands it into characters, like a text-mode video card's character
// generator. mode 3 = generated: a picture computed here (see below). Texels are always read at
// their centres, so the texture filter doesn't matter.
uniform float mode;
uniform vec2 tex_size;     // buffer size in texels
uniform vec2 elem_size;    // the surface on screen, physical px
uniform mat3 input_to_geo; // v_coords -> 0..1 across the surface
uniform vec2 grid;         // text cells: columns, rows. generated: the map's size (0 = none)
uniform vec2 cell;         // cell size, physical px
uniform vec2 origin;       // top-left of the grid on the surface, physical px
uniform float tinted;      // 1 = cell background is a dark shade of its colour
uniform vec3 mono;         // fixed foreground colour, (0,0,0) = the cell's own
uniform float nglyph;

// Generated (resources/lnome-wallpaper-v1.xml has the header these come from):
uniform vec4 g0; // program (1 black hole, 2 aurora, 3 nebula, 4 starfield, 5 plasma, 6 meadow, 7 hands), time (s), drift (px), style (0 normal, 1 dithered, 2 ASCII)
uniform vec4 g1; // black hole: disk inner, outer radius; speed; Doppler beaming
uniform vec4 g2; // exposure, colour variant, stars, scale
uniform vec4 g3; // pixel size, dither matrix (0, 4, 8), palette size, glyphs
uniform vec4 g4; // ASCII: cell w, h; grid origin x, y
uniform vec4 g5; // ASCII: flags (1 tinted, 2 palette colours), fixed colour rgb (0 = own)
uniform vec4 g6; // ASCII: columns, rows; dither spread (0..255)

// lnome: ASCII and dithered are worked out once per character or block, only when the wallpaper
// sends a new frame, into a small texture (render_helpers/gen_cells.rs, the CELL_PASS build of
// this file); on screen they're then just looked up.
uniform sampler2D cells;
uniform float cells_on;   // 0 = work it out here, 1 = ASCII keys (rgb5 / 31, glyph / 255), 2 = dithered colours
uniform vec2 cells_size;  // that texture's size in texels
uniform float cells_base; // dithered: texel of block 0 (blocks move a little with the drift)

vec4 texel(vec2 t) {
    return texture2D(tex, (t + 0.5) / tex_size);
}

vec3 text_cells() {
    vec2 g = (input_to_geo * vec3(v_coords, 1.0)).xy;
    vec2 p = floor(g * elem_size) - origin;
    vec2 c = floor(p / cell);
    if (p.x < 0.0 || p.y < 0.0 || c.x >= grid.x || c.y >= grid.y)
        return vec3(0.0);

    vec3 k = floor(texel(vec2(c.x, 1.0 + c.y)).rgb * 255.0 + 0.5);
    float key = k.r * 65536.0 + k.g * 256.0 + k.b;
    float gi = floor(key / 32768.0);
    float rest = key - gi * 32768.0;
    vec3 raw = vec3(floor(rest / 1024.0), floor(mod(rest, 1024.0) / 32.0), mod(rest, 32.0)) / 31.0;

    vec2 ip = p - c * cell;
    float cov = texel(vec2(gi * cell.x + ip.x, 1.0 + grid.y + ip.y)).r;

    vec3 fg;
    vec3 bg = vec3(0.0);
    if (mono.r + mono.g + mono.b > 0.0) {
        fg = mono;
        if (tinted > 0.5)
            bg = fg * (gi / max(nglyph - 1.0, 1.0)) * (255.0 / 900.0);
    } else {
        // The colour at full brightness: the glyph already says how bright the cell is.
        float m = max(max(raw.r, raw.g), max(raw.b, 8.0 / 255.0));
        fg = raw / m;
        if (tinted > 0.5)
            bg = raw * 0.3;
    }
    return mix(bg, fg, cov);
}

// This file is compiled once per kind of texture. Generated pictures only come in ARGB buffers, so
// only that one gets them: they take the driver a second or two each time.
#if !defined(EXTERNAL) && !defined(NO_ALPHA) && !defined(DEBUG_FLAGS)
#define GENERATED
#endif

#if defined(GENERATED)
// ---- generated pictures ------------------------------------------------------------------------

// No sin(): GPUs lose precision on sin of big numbers, and neighbouring noise cells then disagree
// on their shared edge (hard seams). This one only needs fract.
float hash2(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

// Value noise, periodic in x with period `per` (0 = not periodic).
float vnoise(vec2 p, float per) {
    vec2 i = floor(p);
    vec2 f = p - i;
    vec2 u = f * f * (3.0 - 2.0 * f);
    float x0 = per > 0.0 ? mod(i.x, per) : i.x;
    float x1 = per > 0.0 ? mod(i.x + 1.0, per) : i.x + 1.0;
    float a = hash2(vec2(x0, i.y));
    float b = hash2(vec2(x1, i.y));
    float c = hash2(vec2(x0, i.y + 1.0));
    float d = hash2(vec2(x1, i.y + 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

float fbm(vec2 p) {
    float v = 0.0;
    float a = 0.5;
    for (int i = 0; i < 4; i++) {
        v += a * vnoise(p, 0.0);
        p = p * 2.03 + vec2(1.7, 9.2);
        a *= 0.5;
    }
    return v;
}

// Scattered twinkling stars, `density` 1 = normal. q in screen px.
float stars_px(vec2 q, float density) {
    vec2 c = floor(q / 7.0);
    float h = hash2(c + 0.37);
    if (h > density * 0.035)
        return 0.0;
    vec2 o = vec2(hash2(c + 1.3), hash2(c + 2.9)) * 7.0;
    float d = length(q - c * 7.0 - o);
    float tw = 0.75 + 0.25 * sin(g0.y * (0.8 + h * 20.0) + h * 300.0);
    return exp(-d * d * 0.9) * (0.25 + 0.75 * hash2(c + 5.1)) * tw;
}

// ASCII: a star is much smaller than a character and would fall between the points the scene
// is worked out at, so a character shows the brightest star inside it. q = its centre.
float stars(vec2 q, float density) {
    if (g0.w < 1.5)
        return stars_px(q, density);
    float best = 0.0;
    vec2 c0 = floor((q - 0.5 * g4.xy) / 7.0);
    for (int j = 0; j < 8; j++) {
        for (int i = 0; i < 8; i++) {
            vec2 c = c0 + vec2(float(i), float(j));
            if (c.x * 7.0 > q.x + 0.5 * g4.x || c.y * 7.0 > q.y + 0.5 * g4.y)
                continue;
            float h = hash2(c + 0.37);
            if (h > density * 0.035)
                continue;
            float tw = 0.75 + 0.25 * sin(g0.y * (0.8 + h * 20.0) + h * 300.0);
            best = max(best, (0.25 + 0.75 * hash2(c + 5.1)) * tw);
        }
    }
    return best;
}

// Black hole disk texture at angle a (0..1) and radius r: streaks, rings, and big bright clumps
// you can follow round.
float disk_tex(float a, float r) {
    float n = 0.5 * vnoise(vec2(a * 24.0, r * 1.6), 24.0)
        + 0.3 * vnoise(vec2(a * 64.0, r * 4.0), 64.0)
        + 0.2 * vnoise(vec2(a * 160.0, r * 9.0), 160.0);
    float clumps = vnoise(vec2(a * 9.0, r * 0.7), 9.0);
    float rings = 0.7 + 0.3 * vnoise(vec2(0.5, r * 3.1), 0.0);
    return (0.35 + 0.65 * n * n * 1.8) * rings * (0.2 + 1.9 * clumps * clumps * clumps);
}

// Hot colours for temperature t (about 0.3..1.1): gold, white-hot, blue, ember.
vec3 hot_ramp(float t, float variant) {
    vec3 lo, mid, hi;
    if (variant < 0.5) {
        lo = vec3(0.55, 0.12, 0.03); mid = vec3(1.0, 0.45, 0.1); hi = vec3(1.0, 0.9, 0.68);
    } else if (variant < 1.5) {
        lo = vec3(0.6, 0.35, 0.2); mid = vec3(1.0, 0.8, 0.6); hi = vec3(1.0, 0.98, 0.95);
    } else if (variant < 2.5) {
        lo = vec3(0.05, 0.1, 0.45); mid = vec3(0.25, 0.5, 1.0); hi = vec3(0.85, 0.93, 1.0);
    } else {
        lo = vec3(0.35, 0.02, 0.01); mid = vec3(0.9, 0.18, 0.04); hi = vec3(1.0, 0.6, 0.25);
    }
    if (t < 0.5)
        return mix(lo, mid, clamp(t / 0.5, 0.0, 1.0));
    return mix(mid, hi, clamp((t - 0.5) / 0.6, 0.0, 1.0));
}

// The black hole: the map (traced once by lnome-wallpaper, lnome-wallpaper/blackhole.c) says
// where each pixel's light ray ends; this spins the disk. Keep in step with bh_disk_color there.
vec3 gen_black_hole(vec2 q) {
    vec2 m = floor(q / elem_size * grid);
    if (g0.w > 1.5 && grid == g6.xy)
        m = floor((q - g4.zw) / g4.xy); // ASCII: the map has one texel per character
    m = clamp(m, vec2(0.0), grid - 1.0);
    vec4 t = texel(vec2(m.x, 1.0 + m.y));
    float gc = floor(t.a * 255.0 + 0.5);
    if (gc < 0.5)
        return t.rgb; // the sky (or the hole: black)

    vec3 k = floor(t.rgb * 255.0 + 0.5);
    float v = k.r * 65536.0 + k.g * 256.0 + k.b;
    float rc = floor(v / 4096.0);
    float r = mix(g1.x, g1.y, (rc - 1.0) / 4094.0);
    float phi = (v - rc * 4096.0) / 4096.0;
    float dop = mix(0.2, 1.8, (gc - 1.0) / 254.0);
    float time = g0.y;

    // The whole disk turns together at the speed of its middle (r = 6), so it reads as spinning.
    // Inner gas is faster (Kepler: ∝ r^-1.5); that difference would wind the pattern into ever
    // tighter rings, so it runs in two layers that take turns, each restarting while unseen.
    float wref = g1.z * pow(6.0, -1.5);
    float dw = g1.z * pow(r, -1.5) - wref;
    float base = phi - fract(time * wref);
    const float P = 24.0;
    float c0 = fract(time / P);
    float c1 = fract(time / P + 0.5);
    float d0 = disk_tex(fract(base - dw * c0 * P), r);
    float d1 = disk_tex(fract(base - dw * c1 * P), r);
    float dens = mix(d1, d0, 1.0 - abs(2.0 * c0 - 1.0));

    // Brightness of a thin disk, ∝ r⁻³ (1 - √(r_in/r)), 1 at its peak; fade out at the rim.
    float x = r / g1.x;
    float prof = pow(x, -3.0) * (1.0 - 1.0 / sqrt(x)) / 0.0566;
    prof *= 1.0 - smoothstep(g1.y * 0.7, g1.y, r);
    float gb = mix(1.0, dop, g1.w);
    float bright = prof * dens * gb * gb * gb;
    float temp = clamp(0.28 + 0.62 * pow(prof, 0.45) * gb, 0.0, 1.2);
    return hot_ramp(temp, g2.y) * (1.0 - exp(-bright * g2.x));
}

// Aurora: curtains of light over a night sky, drifting sideways.
vec3 gen_aurora(vec2 q) {
    vec2 uv = q / elem_size;
    float aspect = elem_size.x / elem_size.y;
    float up = 1.0 - uv.y;
    float time = g0.y * g1.z;
    vec3 col = mix(vec3(0.0, 0.006, 0.02), vec3(0.01, 0.025, 0.06), up);
    col += vec3(stars(q, g2.z)) * (0.3 + 0.7 * up);
    vec3 low, high;
    if (g2.y < 0.5) {
        low = vec3(0.1, 1.0, 0.45); high = vec3(0.55, 0.2, 0.9);
    } else if (g2.y < 1.5) {
        low = vec3(0.1, 0.85, 0.9); high = vec3(0.15, 0.3, 1.0);
    } else if (g2.y < 2.5) {
        low = vec3(1.0, 0.35, 0.75); high = vec3(0.45, 0.2, 1.0);
    } else {
        low = vec3(1.0, 0.75, 0.2); high = vec3(0.9, 0.1, 0.15);
    }
    for (int i = 0; i < 3; i++) {
        float fi = float(i);
        float x = uv.x * aspect * (0.9 + fi * 0.45) + time * 0.02 * (1.0 + fi * 0.5) + fi * 3.7;
        float base = 0.42 + 0.2 * (vnoise(vec2(x * 1.1, fi * 7.0), 0.0) - 0.5)
            + 0.04 * sin(x * 2.3 + time * 0.07) - fi * 0.07;
        float above = up - base;
        float curtain = smoothstep(-0.012, 0.0, above) * exp(-max(above, 0.0) * (5.0 + fi * 2.0));
        float rays = 0.45 + 0.55 * vnoise(vec2(x * 30.0 + time * 0.25, fi), 0.0);
        vec3 c = mix(low, high, clamp(above * 3.5, 0.0, 1.0));
        col += c * curtain * rays * (0.6 - fi * 0.14);
    }
    return col;
}

// Nebula: slowly churning clouds of gas (domain-warped noise) with stars.
vec3 gen_nebula(vec2 q) {
    float time = g0.y * g1.z;
    vec2 p = q / elem_size.y * 2.6 / max(g2.w, 0.05) + vec2(time * 0.012, 0.0);
    vec2 w = vec2(fbm(p + vec2(0.0, time * 0.008)), fbm(p + vec2(5.2, 1.3) - vec2(time * 0.006, 0.0)));
    float f = fbm(p + 2.6 * w);
    vec3 a, b, c;
    if (g2.y < 0.5) {
        a = vec3(0.25, 0.05, 0.45); b = vec3(0.9, 0.3, 0.7); c = vec3(0.3, 0.6, 1.0);
    } else if (g2.y < 1.5) {
        a = vec3(0.0, 0.2, 0.3); b = vec3(0.1, 0.75, 0.7); c = vec3(0.7, 0.95, 0.6);
    } else if (g2.y < 2.5) {
        a = vec3(0.35, 0.0, 0.05); b = vec3(0.95, 0.2, 0.15); c = vec3(1.0, 0.7, 0.4);
    } else {
        a = vec3(0.3, 0.15, 0.0); b = vec3(0.95, 0.6, 0.15); c = vec3(1.0, 0.95, 0.75);
    }
    vec3 gas = mix(a, b, clamp(w.x * 1.6 - 0.2, 0.0, 1.0));
    gas = mix(gas, c, clamp(w.y * f * 2.2 - 0.4, 0.0, 1.0));
    float dens = smoothstep(0.3, 0.95, f);
    return gas * dens * 0.85 + vec3(stars(q, g2.z)) * (1.0 - dens * 0.8);
}

// Starfield: flying through layers of stars.
vec3 gen_starfield(vec2 q) {
    vec2 uv = (q - 0.5 * elem_size) / elem_size.y;
    float t = g0.y * g1.z * 0.035;
    vec3 col = vec3(0.0);
    for (int i = 0; i < 5; i++) {
        float depth = fract(float(i) / 5.0 + t);
        float scale = mix(22.0, 0.8, depth);
        float fade = depth * (1.0 - smoothstep(0.85, 1.0, depth));
        vec2 sv = uv * scale + float(i) * 17.31;
        vec2 id = floor(sv);
        vec2 gv = sv - id - 0.5;
        float h = hash2(id);
        if (h < 0.35 * g2.z) {
            vec2 o = (vec2(hash2(id + 3.1), hash2(id + 7.7)) - 0.5) * 0.7;
            float d = length(gv - o) / scale * elem_size.y; // in px
            // ASCII: at least half a character, or it falls between the characters.
            float size = max(mix(0.9, 3.2, depth), g0.w > 1.5 ? 0.5 * g4.y : 0.0);
            float b = fade * (1.4 * exp(-d * d / (size * size)) + 0.25 * exp(-d / (size * 2.5)));
            vec3 tint = mix(vec3(0.75, 0.85, 1.0), vec3(1.0, 0.85, 0.7), hash2(id + 1.9));
            col += tint * b;
        }
    }
    return col;
}

// Plasma: soft, slowly folding colour fields.
vec3 gen_plasma(vec2 q) {
    vec2 p = q / elem_size.y * 3.0 / max(g2.w, 0.05);
    float t = g0.y * g1.z * 0.15;
    float v = sin(p.x + t) + sin((p.y + t) * 0.7) + sin((p.x + p.y + t) * 0.6)
        + sin(length(p - vec2(2.0 + sin(t * 0.3), 1.5 + cos(t * 0.4))) * 1.5);
    vec3 off;
    if (g2.y < 0.5)
        off = vec3(0.0, 0.15, 0.3);  // sunset
    else if (g2.y < 1.5)
        off = vec3(0.5, 0.6, 0.7);   // ocean
    else if (g2.y < 2.5)
        off = vec3(0.8, 0.9, 0.3);   // neon
    else
        off = vec3(0.0, 0.33, 0.67); // candy
    return (0.5 + 0.5 * cos(6.2832 * (v * 0.12 + off))) * 0.6;
}

// Meadow: long grass in the wind under a blue sky with a few fluffy clouds.
// g1: hour of the day (0..24), wind (1 = normal), speed, clouds (1 = normal); g2.y: the grass's
// colour, 0xRRGGBB. Lengths are in screen heights; x from the middle, up from the bottom.

// The wind at a place in the field (across, away): 0 calm .. 1 a gust. The gusts roll to the right.
float gust(vec2 w, float t) {
    return 0.65 * vnoise(vec2(w.x * 0.5 - t * 0.8, w.y * 0.4), 0.0)
        + 0.35 * vnoise(vec2(w.x * 1.4 - t * 1.5, w.y * 1.1 + 7.0), 0.0);
}

// Round bumps packed together, 0..1: what makes the clouds billow.
float puffs(vec2 p) {
    vec2 i = floor(p);
    vec2 f = p - i;
    float d = 1.0;
    for (int y = -1; y <= 1; y++) {
        for (int x = -1; x <= 1; x++) {
            vec2 c = vec2(float(x), float(y));
            vec2 o = c + vec2(hash2(i + c), hash2(i + c + 41.7)) - f;
            d = min(d, dot(o, o));
        }
    }
    return 1.0 - d;
}

// How far a cloud bulges towards you at p (its own coordinates, about -1..1); below 0 = none.
// fine: with the small curls.
float cloud_bulge(vec2 p, float seed, float t, bool fine) {
    vec2 s = p + seed * 17.0 + vec2(t * 0.006, -t * 0.004);
    // Wide and flat below, heaped up above: a few heaps of different heights.
    float heap = 0.55 + 0.75 * vnoise(vec2(p.x * 2.3 + seed * 31.0, seed * 5.0), 0.0);
    vec2 e = vec2(p.x * 0.62, p.y < 0.0 ? p.y * 2.7 : p.y / heap);
    float env = 1.0 - abs(e.x * e.x * e.x) - e.y * e.y;
    if (env < -0.25)
        return -1.0;
    s += 0.22 * (vec2(vnoise(s * 2.6, 0.0), vnoise(s * 2.6 + 9.0, 0.0)) - 0.5);
    float b = env * 0.95 - 0.86 + 0.52 * puffs(s * 1.7) + 0.21 * puffs(s * 3.9);
    if (fine)
        b += 0.5 * (fbm(s * 6.0) - 0.47);
    return b;
}

struct Light {
    vec3 zenith, horizon; // the sky
    vec3 sun;             // the sun's or the moon's light
    vec3 shade;           // what lights the shadows
    vec2 at;              // where the sun or the moon is
    float night;          // 0 day .. 1 night
    float low;            // 1 = sunrise or sunset
};

Light meadow_light(float hour, float aspect) {
    Light l;
    float day = (hour - 6.0) / 12.0;
    float e = sin(day * 3.14159); // the sun's height, 1 at noon, below 0 at night
    l.night = 1.0 - smoothstep(-0.32, -0.02, e);
    float high = smoothstep(0.02, 0.45, e);
    l.low = (1.0 - high) * (1.0 - l.night);
    l.zenith = mix(mix(vec3(0.20, 0.25, 0.50), vec3(0.17, 0.42, 0.78), high), vec3(0.016, 0.030, 0.085), l.night);
    l.horizon = mix(mix(vec3(1.0, 0.56, 0.30), vec3(0.66, 0.85, 0.97), high), vec3(0.085, 0.14, 0.26), l.night);
    l.sun = mix(mix(vec3(1.0, 0.56, 0.28), vec3(1.0, 0.97, 0.88), high), vec3(0.30, 0.40, 0.60), l.night);
    l.shade = mix(mix(vec3(0.34, 0.29, 0.42), vec3(0.50, 0.62, 0.78), high), vec3(0.11, 0.16, 0.28), l.night);
    float a = e > -0.17 ? day : fract((hour - 18.0) / 12.0 + 2.0);
    float up = e > -0.17 ? e : sin(a * 3.14159);
    l.at = vec2((a - 0.5) * aspect * 0.86, 0.40 + 0.50 * up);
    return l;
}

vec3 meadow_sky(vec2 p, vec2 q, Light l, float t) {
    float up = clamp((p.y - 0.38) / 0.62, 0.0, 1.0);
    vec3 col = mix(l.horizon, l.zenith, 1.0 - pow(1.0 - up, 2.2));
    float d = length(p - l.at);
    // Near a low sun the horizon glows; on the other side it's dull.
    col += l.sun * l.low * 0.35 * exp(-d * 2.2);
    if (l.night > 0.01)
        col += vec3(stars(q, g2.z)) * l.night * (0.3 + 0.7 * up);
    if (l.night < 0.5) {
        col += l.sun * (0.30 * exp(-d * 5.0) + 0.5 * exp(-d * 22.0));
        col = mix(col, vec3(1.0, 0.98, 0.90), 1.0 - smoothstep(0.030, 0.036, d));
    } else {
        col += vec3(0.5, 0.6, 0.8) * 0.16 * exp(-d * 9.0);
        float moon = 1.0 - smoothstep(0.029, 0.032, d);
        col = mix(col, vec3(0.86, 0.89, 0.95) * (0.82 + 0.18 * vnoise(p * 70.0, 0.0)), moon);
    }

    // The cloud here, if any: found first and drawn once (in the loop, the driver would compile
    // the drawing once per cloud, for seconds).
    float aspect = elem_size.x / elem_size.y;
    float span = aspect + 1.3;
    float best = 0.0;
    float seed, size;
    vec2 c, at;
    for (int i = 0; i < 7; i++) {
        float fi = float(i);
        if (fi >= 4.0 * g1.w)
            break;
        float sd = hash2(vec2(fi + 2.0, 8.0));
        float sz = mix(0.10, 0.22, fract(fi * 0.618 + 0.45));
        // The smaller the further: lower in the sky, and slower.
        vec2 m = vec2(mod(fi * 0.382 * span + 0.35 + t * sz * 0.030, span) - 0.5 * span, 0.44 + sz * 1.25 + 0.07 * sd);
        vec2 k = (p - m) / sz;
        vec2 o = vec2(k.x, k.y - 0.4) / vec2(2.0, 1.35);
        float in_it = (1.0 - dot(o, o)) * sz;
        if (in_it > best) {
            best = in_it;
            seed = sd;
            size = sz;
            c = k;
            at = m;
        }
    }
    if (best > 0.0) {
        float b = cloud_bulge(c, seed, t, false);
        float edge = b < -0.3 ? -1.0 : cloud_bulge(c, seed, t, true);
        float cover = smoothstep(-0.02, 0.24, edge);
        // Which way its surface faces, from how the bulge changes.
        const float E = 0.09;
        vec2 n = vec2(b - cloud_bulge(c + vec2(E, 0.0), seed, t, false), b - cloud_bulge(c + vec2(0.0, E), seed, t, false)) / E;
        n /= sqrt(1.0 + dot(n, n));
        vec2 to = normalize(l.at - at + vec2(0.0, 0.25));
        float lit = 0.50 + 0.30 * dot(n, to) + 0.42 * clamp(c.y + 0.1, -0.7, 0.8) + 0.45 * (edge - b);
        lit = clamp(lit, 0.0, 1.0);
        vec3 dark = mix(l.shade, l.horizon, 0.35 - 0.3 * l.low) * mix(1.02, 0.6, l.night);
        vec3 bright = mix(l.sun * 1.03, vec3(1.0), 0.35 * (1.0 - l.night)) * mix(1.0, 0.62, l.night);
        vec3 cc = mix(dark, bright, lit * lit * (3.0 - 2.0 * lit));
        // The sun through its thin edges.
        cc += l.sun * (1.0 - smoothstep(0.0, 0.35, b)) * 0.5 * exp(-d * 3.5) * (1.0 - l.night);
        // The far ones melt into the air.
        cc = mix(cc, l.horizon, 0.22 * (1.0 - smoothstep(0.13, 0.26, size)));
        col = mix(col, cc, cover);
    }
    return col;
}

vec3 grass_tone(vec3 grass, float h, float r1, float r2, float sheen, Light l) {
    vec3 c = mix(grass, grass * vec3(1.22, 1.06, 0.55), r2 * 0.6) * (0.78 + 0.44 * r1);
    // Dark down between the blades, light at the tips, paler where the wind lays them over.
    float depth = 0.14 + 0.86 * h * sqrt(h);
    vec3 light = l.shade * 0.55 * (0.35 + 0.65 * h) + l.sun * 0.86 * depth;
    c *= light;
    c += (grass * 0.55 + 0.25) * l.sun * sheen * h;
    return c;
}

vec3 gen_meadow(vec2 q) {
    float aspect = elem_size.x / elem_size.y;
    vec2 p = vec2((q.x - 0.5 * elem_size.x) / elem_size.y, 1.0 - q.y / elem_size.y);
    float px = (g0.w > 1.5 ? g4.y : g0.w > 0.5 ? g3.x : 1.0) / elem_size.y; // one drawn pixel
    float wind = g1.y;
    float t = g0.y * g1.z;
    float wt = t * (0.45 + 0.55 * wind); // the wind's own time
    vec3 grass = vec3(floor(g2.y / 65536.0), floor(mod(g2.y, 65536.0) / 256.0), mod(g2.y, 256.0)) / 255.0;
    Light l = meadow_light(g1.x, aspect);

    vec3 col = vec3(0.0);
    float left = 1.0; // how much of what's behind still shows

    // A few tall stalks close by, up against the sky.
    for (int k = 0; k < 3; k++) {
        float fk = float(k);
        float s = 0.085 - fk * 0.017;
        float top = 0.60 - fk * 0.07;
        if (p.y > top || p.y < 0.12)
            continue;
        float y = p.y + 0.04;
        float gu = gust(vec2(p.x * (1.0 + fk * 0.4) + fk * 3.0, fk), wt);
        float lean = wind * (0.05 + 0.30 * gu * gu) * y * y / 0.36;
        float X = p.x + fk * 5.13 - lean;
        float id = floor(X / s);
        for (int j = -1; j <= 1; j++) {
            float c = id + float(j);
            float r1 = hash2(vec2(c, fk + 3.0));
            float r2 = hash2(vec2(c, fk + 13.0));
            if (r1 > 0.62)
                continue;
            float h = top * (0.55 + 0.45 * r2) + 0.04;
            float tt = y / h;
            if (tt > 1.0)
                continue;
            float bx = (c + 0.5 + (hash2(vec2(c, fk + 23.0)) - 0.5) * 0.8) * s + (r2 - 0.4) * s * 1.2 * tt * tt
                + (0.002 + 0.006 * wind) * sin(wt * (2.5 + 2.0 * r1) + r2 * 40.0) * tt * tt;
            float dx = X - bx;
            float w = 0.0030 * (1.0 - 0.75 * tt);
            // Two stalks in three carry an ear.
            float ear = 0.0;
            if (r2 > 0.33) {
                float along = (tt - 0.83) / 0.17;
                if (along > 0.0) {
                    float grain = abs(fract(along * 8.0) - 0.5) * 2.0;
                    ear = 0.0048 * sqrt(max(along * (1.0 - along), 0.0)) * 2.0 * (0.72 + 0.28 * grain);
                }
            } else {
                w = 0.0065 * (1.0 - tt) + 0.0004; // the rest are blades
            }
            w = max(w, ear);
            float a = 1.0 - smoothstep(w - 0.7 * px, w + 0.7 * px, abs(dx));
            a *= smoothstep(0.12, 0.22, p.y); // lost in the grass
            vec3 g = mix(grass, vec3(0.86, 0.74, 0.42), ear > 0.0 ? 0.55 : 0.12);
            vec3 c3 = grass_tone(g, 0.35 + 0.6 * min(tt, 1.0), r1, r2, 0.10 * gu * wind, l);
            c3 *= 0.86 + 0.3 * smoothstep(-w, w, dx * sign(l.at.x - p.x + 0.001));
            c3 += l.sun * grass * 0.35 * tt * exp(-length(p - l.at) * 3.0);
            col += left * a * c3;
            left *= 1.0 - a;
        }
    }
    if (left < 0.02)
        return col;

    // The field: seen from just above the grass, which is G tall and C below the eye.
    const float C = 1.0;
    const float G = 0.62;
    float hz = 0.385 + 0.020 * sin(p.x * 1.5 + 0.6) + 0.008 * sin(p.x * 3.7 + 2.0);
    float fringe = 0.004 * vnoise(vec2((p.x - 0.004 * sin(wt * 2.0 + p.x * 30.0)) * 170.0, 3.0), 0.0);
    float v = hz + fringe - p.y;
    if (v < 0.0) {
        // Hills in the distance, then the sky.
        float ridge = 0.415 + 0.045 * vnoise(vec2(p.x * 1.6 + 4.0, 0.0), 0.0) - 0.020 * abs(p.x);
        vec3 back = meadow_sky(p, q, l, t) + (hash2(q) - 0.5) / 160.0; // (no bands)
        vec3 hill = mix(grass * vec3(0.55, 0.75, 0.75) * (l.shade * 0.5 + l.sun * 0.6), l.horizon, 0.38 + 0.25 * smoothstep(-0.03, 0.03, p.y - hz));
        hill *= 0.94 + 0.12 * vnoise(vec2(p.x * 9.0, p.y * 40.0), 0.0);
        back = mix(back, hill, smoothstep(0.7 * px, -0.7 * px, p.y - ridge));
        return col + left * back;
    }
    float z0 = (C - G) / max(v, 0.002); // where the line of sight meets the tips
    float cell_px = 0.045 / (z0 * px);  // a blade's room there, in pixels
    vec3 haze = mix(l.horizon, l.sun, 0.1);

    float far = 1.0 - smoothstep(1.4, 3.6, cell_px);
    vec3 fcol = vec3(0.0);
    if (far > 0.0) {
        // Too far to tell blades apart.
        vec2 w = vec2(p.x * z0, z0);
        float gu = gust(w, wt);
        float n = vnoise(vec2(p.x / px * 0.35, log(z0) * 46.0), 0.0);
        float m = vnoise(vec2(w.x * 1.1, z0 * 0.9), 0.0);
        fcol = grass_tone(grass, 0.72 + 0.22 * n * (1.0 - smoothstep(20.0, 80.0, z0)), m, n, 0.55 * gu * gu * gu * min(wind, 1.6), l);
        fcol = mix(fcol, haze, 0.45 * (1.0 - exp(-z0 * 0.02)));
    }
    vec3 ncol = vec3(0.0);
    float nleft = 1.0;
    if (far < 1.0) {
        // Rows of blades, near to far, until nothing shows between them.
        const float L = 0.085; // log of one row's distance over the last's
        const float s = 0.045;
        float row = ceil(log(z0) / L);
        for (int k = 0; k < 12; k++) {
            float z = exp(L * row);
            float y = C - v * z; // how high above the ground
            if (y <= 0.0 || nleft < 0.03)
                break;
            float yt = y / G;
            float gu = gust(vec2(p.x * z, z), wt);
            float bend = wind * (0.05 + 0.50 * gu * gu);
            bend /= 1.0 + 2.1 * bend; // it can't lie flatter than flat
            float X = p.x * z + hash2(vec2(row, 91.0)) * 37.0 - bend * yt * yt;
            float id = floor(X / s);
            float soft = 0.7 * px * z;
            float sheen = 0.55 * gu * gu * gu * min(wind, 1.6);
            float fog = 1.0 - 0.45 * (1.0 - exp(-z * 0.02));
            for (int j = -1; j <= 1; j++) {
                vec2 c = vec2(id + float(j), row);
                float r1 = hash2(c);
                float h = G * (0.50 + 0.50 * r1);
                float tt = y / h;
                if (tt > 1.0)
                    continue;
                float r2 = hash2(c + 57.3);
                float r3 = hash2(c + 113.9);
                float bx = (c.x + 0.5 + (r2 - 0.5) * 0.9) * s + (r3 - 0.5) * 0.075 * tt * tt
                    + (0.002 + 0.008 * wind) * sin(wt * (3.0 + 3.0 * r1) + r2 * 40.0) * tt * tt;
                float w = s * (0.20 + 0.12 * r3) * (1.0 - tt * tt);
                float dx = X - bx;
                float a = 1.0 - smoothstep(w - soft, w + soft, abs(dx));
                if (a <= 0.0)
                    continue;
                vec3 c3 = grass_tone(grass, yt, r1, r2, sheen, l);
                // A blade folds along its middle: one half catches more light.
                c3 *= 0.88 + 0.24 * smoothstep(-0.3 * w - soft, 0.3 * w + soft, dx);
                c3 = mix(haze, c3, fog);
                ncol += nleft * a * c3;
                nleft *= 1.0 - a;
            }
            row += 1.0;
        }
        ncol += nleft * grass_tone(grass, 0.12, 0.5, 0.2, 0.0, l);
    }
    vec3 field = mix(ncol, fcol, far);
    // A low sun lights the tips from behind.
    field += l.sun * grass * l.low * 0.5 * exp(-abs(p.x - l.at.x) * 1.8) * exp(-v * 7.0);
    return col + left * field;
}

// Hands: the two from Michelangelo's Creation of Adam come in from opposite edges; Adam's finger
// stretches out, they touch, hold on, and leave again.
// g1: angle they come in at (degrees), 1 = another angle each time, speed; g2: height and colour
// (0xRRGGBB) of what's behind, its width: 0 high = the colour, else the picture in the map's first
// rows. The map's last rows are resources/hands.png, premultiplied: Adam's hand without its
// finger, the finger in the corner above his arm, God's hand below.
const vec2 ADAM = vec2(1370.0, 474.0);  // size
const vec2 GOD = vec2(1248.0, 560.0);
const vec2 FINGER = vec2(142.0, 142.0);
const vec2 FINGER_AT = vec2(1228.0, 72.0); // its place on the hand
const vec2 KNUCKLE = vec2(1281.0, 119.0);  // what it bends around
const vec2 ADAM_TIP = vec2(1386.0, 153.0); // where they touch, with the finger stretched
const vec2 GOD_TIP = vec2(9.0, 355.0);

// The part at `at` of the hands' picture, at p in it; nothing around it.
vec4 hand_part(vec2 p, vec2 at, vec2 size) {
    if (p.x < 0.5 || p.y < 0.5 || p.x > size.x - 0.5 || p.y > size.y - 0.5)
        return vec4(0.0);
    vec2 t = at + p - 0.5 + vec2(0.0, 1.0 + g2.x);
    vec2 i = floor(t);
    vec2 f = t - i;
    return mix(mix(texel(i), texel(i + vec2(1.0, 0.0)), f.x),
        mix(texel(i + vec2(0.0, 1.0)), texel(i + vec2(1.0, 1.0)), f.x), f.y);
}

vec3 gen_hands(vec2 q) {
    const float T = 24.0; // one time round, in seconds
    float aspect = elem_size.x / elem_size.y;
    vec2 p = vec2((q.x - 0.5 * elem_size.x) / elem_size.y, 0.5 - q.y / elem_size.y);
    vec3 bg = vec3(floor(g2.y / 65536.0), floor(mod(g2.y, 65536.0) / 256.0), mod(g2.y, 256.0)) / 255.0;
    if (g2.x > 0.5)
        bg = texel(vec2(0.0, 1.0) + clamp(floor(q / elem_size * g2.zx), vec2(0.0), g2.zx - 1.0)).rgb;

    float around = g0.y * g1.z / T;
    float s = fract(around) * T;
    float turn = (g1.y > 0.5 ? 360.0 * hash2(vec2(floor(around), 7.0)) : g1.x) * 0.0174533;
    vec2 ex = vec2(cos(turn), sin(turn)); // the way Adam's hand points
    vec2 ey = (ex.x < -0.001 ? -1.0 : 1.0) * vec2(-ex.y, ex.x); // neither hand upside down

    // In, closer, the finger, touch, let go, out, and a while of nothing.
    float come = clamp(s / 8.0, 0.0, 1.0);
    float go = smoothstep(15.8, 21.8, s);
    float away = (1.0 - come) * (1.0 - come) * (1.0 - come) + go * go;
    float reach = smoothstep(9.0, 11.6, s) - smoothstep(14.4, 16.6, s);
    float edge = min(0.5 * aspect / max(abs(ex.x), 0.001), 0.5 / max(abs(ex.y), 0.001)) + 0.32;
    float off = away * edge + 0.012 * (1.0 - reach);
    // A pixel of the hands' picture, in screen heights: the arms have to reach the corners.
    float size = max(0.00095, (0.5 * sqrt(1.0 + aspect * aspect) + 0.06) / 1140.0);

    vec2 at = vec2(dot(p, ex), dot(p, ey));
    float still = 1.0 - reach;
    vec2 a = at + vec2(off, 0.0) + still * 0.005 * vec2(sin(s * 0.9), sin(s * 1.3));
    vec2 g = at - vec2(off, 0.0) + still * 0.005 * vec2(sin(s * 0.8 + 2.0), sin(s * 1.1 + 0.7));
    a = ADAM_TIP + vec2(a.x, -a.y) / size;
    g = GOD_TIP + vec2(g.x, -g.y) / size;

    vec4 c = vec4(0.0);
    if (a.x > 150.0 || a.y > 150.0)
        c = hand_part(a, vec2(0.0), ADAM);
    // The finger: which point of the picture has been bent to here. The further past the
    // knuckle, the more it turns.
    float bend = radians(30.0) * reach + radians(2.5) * still * sin(s * 1.7);
    vec2 d = a - KNUCKLE;
    if (dot(d, d) < 150.0 * 150.0) {
        vec2 o = d;
        for (int i = 0; i < 5; i++) {
            float w = bend * smoothstep(-30.0, 34.0, dot(o, vec2(0.85, 0.53)));
            o = vec2(cos(w) * d.x - sin(w) * d.y, sin(w) * d.x + cos(w) * d.y);
        }
        vec4 f = hand_part(o + KNUCKLE - FINGER_AT, vec2(0.0), FINGER);
        c = f + c * (1.0 - f.a);
    }
    vec4 h = hand_part(g, vec2(0.0, ADAM.y), GOD);
    c = h + c * (1.0 - h.a);
    return c.rgb + bg * (1.0 - c.a);
}

vec3 generate(vec2 q) {
    if (g0.x < 1.5)
        return gen_black_hole(q);
    if (g0.x < 2.5)
        return gen_aurora(q);
    if (g0.x < 3.5)
        return gen_nebula(q);
    if (g0.x < 4.5)
        return gen_starfield(q);
    if (g0.x < 5.5)
        return gen_plasma(q);
    if (g0.x < 6.5)
        return gen_meadow(q);
    return gen_hands(q);
}

float luma3(vec3 c) {
    return dot(c, vec3(54.0, 183.0, 19.0) / 256.0);
}

// The palette (in header texels 32..) colour nearest to c.
vec3 nearest(vec3 c) {
    vec3 best = vec3(0.0);
    float bd = 1e9;
    for (int i = 0; i < 256; i++) {
        if (float(i) >= g3.z)
            break;
        vec3 p = texel(vec2(32.0 + float(i), 0.0)).rgb;
        vec3 d = c - p;
        float e = dot(d * d, vec3(0.3, 0.59, 0.11));
        if (e < bd) {
            bd = e;
            best = p;
        }
    }
    return best;
}

float bayer2(vec2 a) {
    a = floor(a);
    return fract(a.x / 2.0 + a.y * a.y * 0.75);
}

float bayer4(vec2 a) {
    return bayer2(0.5 * a) * 0.25 + bayer2(a);
}

float bayer8(vec2 a) {
    return bayer4(0.5 * a) * 0.25 + bayer2(a);
}

// The picture is worked out once per character or dithered pixel (at its centre), never per
// screen pixel: the text-mode trick, on the GPU.
vec3 generated() {
    vec2 g = (input_to_geo * vec3(v_coords, 1.0)).xy;
    vec2 p = floor(g * elem_size);
    float time = g0.y;
    if (g0.z > 0.0)
        p += floor(g0.z * vec2(sin(time * 0.011), sin(time * 0.017 + 1.3)) + 0.5);

    // Where to work it out. (generate() is called from one place only: every call is compiled
    // again, and it's big.)
    vec2 pp = p - g4.zw;
    vec2 c = floor(pp / g4.xy);
    float k = max(g3.x, 1.0);
    vec2 b = floor(p / k);
    vec2 at = p + 0.5;
    if (g0.w > 1.5) {
        if (pp.x < 0.0 || pp.y < 0.0 || c.x >= g6.x || c.y >= g6.y)
            return vec3(0.0);
        at = g4.zw + (c + 0.5) * g4.xy;
    } else if (g0.w > 0.5) {
        at = (b + 0.5) * k;
    }
    if (cells_on > 1.5)
        return texture2D(cells, (b + cells_base + 0.5) / cells_size).rgb;
    vec3 col;
    float gi = 0.0;
    if (cells_on > 0.5) {
        vec4 key = texture2D(cells, (c + 0.5) / cells_size);
        gi = floor(key.a * 255.0 + 0.5);
        col = floor(key.rgb * 31.0 + 0.5) / 31.0;
    } else {
        col = generate(at);
        if (g0.w > 1.5) {
            col = clamp(col, 0.0, 1.0);
            if (g5.x > 1.5 && g3.z > 0.5)
                col = nearest(col);
            // Generated scenes are mostly dark: a brightness curve that lifts the dim parts, so
            // they get real characters instead of the faintest ones.
            gi = min(floor(pow(luma3(col), 0.55) * g3.w), g3.w - 1.0);
        }
    }

    if (g0.w > 1.5) {
        vec2 ip = pp - c * g4.xy;
        float cov = texel(vec2(gi * g4.x + ip.x, 1.0 + grid.y + ip.y)).r;
        vec3 fg;
        vec3 bg = vec3(0.0);
        bool tint_bg = mod(g5.x, 2.0) > 0.5;
        if (g5.y + g5.z + g5.w > 0.0) {
            fg = g5.yzw;
            if (tint_bg)
                bg = fg * (gi / max(g3.w - 1.0, 1.0)) * (255.0 / 900.0);
        } else {
            float m = max(max(col.r, col.g), max(col.b, 8.0 / 255.0));
            fg = col / m;
            if (tint_bg)
                bg = col * 0.3;
        }
        return mix(bg, fg, cov);
    }
    if (g0.w > 0.5) {
        if (g3.y > 6.0)
            col += (bayer8(b) - 0.5) * g6.z / 255.0;
        else if (g3.y > 2.0)
            col += (bayer4(b) - 0.5) * g6.z / 255.0;
        return nearest(clamp(col, 0.0, 1.0));
    }
    return col;
}
#endif

#if defined(CELL_PASS)
// One texel per character (ASCII) or block (dithered), rendered by gen_cells.rs. ASCII chooses
// the character like a text terminal would (lnome-wallpaper/cells.c, text_grid_update): a
// brightness level, held back by the steadiness so edges don't flicker, never held when the
// cell goes dark.
uniform sampler2D prev; // last frame's keys
uniform float fresh;    // 1 = there's no last frame
uniform float steady;   // 0..0.5 of a level

void main() {
    vec2 c = floor(gl_FragCoord.xy);
    bool ascii = g0.w > 1.5;
    float k = max(g3.x, 1.0);
    vec2 b = c - cells_base;
    vec3 col = clamp(generate(ascii ? g4.zw + (c + 0.5) * g4.xy : (b + 0.5) * k), 0.0, 1.0);
    if (!ascii) {
        if (g3.y > 6.0)
            col += (bayer8(b) - 0.5) * g6.z / 255.0;
        else if (g3.y > 2.0)
            col += (bayer4(b) - 0.5) * g6.z / 255.0;
        gl_FragColor = vec4(nearest(clamp(col, 0.0, 1.0)), 1.0);
        return;
    }
    vec3 c8 = floor(col * 255.0 + 0.5);
    if (g5.x > 1.5 && g3.z > 0.5)
        c8 = floor(nearest(c8 / 255.0) * 255.0 + 0.5);
    float n = g3.w;
    float v = pow(floor(dot(c8, vec3(54.0, 183.0, 19.0)) / 64.0) / 1020.0, 0.55) * n;
    float gi = min(floor(v), n - 1.0);
    vec3 c5 = floor(c8 / 8.0);
    bool dark = gi < 0.5 || c5.r + c5.g + c5.b < 0.5;
    if (fresh < 0.5 && !dark && steady > 0.0) {
        vec4 old = texture2D(prev, (c + 0.5) / cells_size);
        float ogi = floor(old.a * 255.0 + 0.5);
        vec3 o5 = floor(old.rgb * 31.0 + 0.5);
        if (ogi != gi && abs(v - (ogi + 0.5)) < 0.5 + steady)
            gi = ogi;
        vec3 d = abs(c5 - o5);
        if (max(d.r, max(d.g, d.b)) < 1.5)
            c5 = o5; // the same colour, give or take a step
    }
    if (g5.y + g5.z + g5.w > 0.0)
        c5 = vec3(0.0); // one fixed colour: only the character matters
    gl_FragColor = vec4(c5 / 31.0, gi / 255.0);
}
#else
void main() {
    vec4 color;
    if (mode > 2.5) {
#if defined(GENERATED)
        color = vec4(generated(), 1.0);
#else
        color = vec4(0.0, 0.0, 0.0, 1.0);
#endif
    } else if (mode > 1.5) {
        color = vec4(text_cells(), 1.0);
    } else {
        color = texel(floor(v_coords * tex_size));
#if defined(NO_ALPHA)
        color = vec4(color.rgb, 1.0);
#endif
    }

    color = color * alpha;

#if defined(DEBUG_FLAGS)
    if (tint == 1.0)
        color = vec4(0.0, 0.2, 0.0, 0.2) + color * 0.8;
#endif

    gl_FragColor = color;
}
#endif
