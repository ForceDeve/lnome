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
uniform vec4 g0; // program (1 black hole, 2 aurora, 3 nebula, 4 starfield, 5 plasma), time (s), drift (px), style (0 normal, 1 dithered, 2 ASCII)
uniform vec4 g1; // black hole: disk inner, outer radius; speed; Doppler beaming
uniform vec4 g2; // exposure, colour variant, stars, scale
uniform vec4 g3; // pixel size, dither matrix (0, 4, 8), palette size, glyphs
uniform vec4 g4; // ASCII: cell w, h; grid origin x, y
uniform vec4 g5; // ASCII: flags (1 tinted, 2 palette colours), fixed colour rgb (0 = own)
uniform vec4 g6; // ASCII: columns, rows; dither spread (0..255)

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
float stars(vec2 q, float density) {
    vec2 c = floor(q / 7.0);
    float h = hash2(c + 0.37);
    if (h > density * 0.035)
        return 0.0;
    vec2 o = vec2(hash2(c + 1.3), hash2(c + 2.9)) * 7.0;
    float d = length(q - c * 7.0 - o);
    float tw = 0.75 + 0.25 * sin(g0.y * (0.8 + h * 20.0) + h * 300.0);
    return exp(-d * d * 0.9) * (0.25 + 0.75 * hash2(c + 5.1)) * tw;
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
    vec2 m = clamp(floor(q / elem_size * grid), vec2(0.0), grid - 1.0);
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
            float size = mix(0.9, 3.2, depth);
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

vec3 generate(vec2 q) {
    if (g0.x < 1.5)
        return gen_black_hole(q);
    if (g0.x < 2.5)
        return gen_aurora(q);
    if (g0.x < 3.5)
        return gen_nebula(q);
    if (g0.x < 4.5)
        return gen_starfield(q);
    return gen_plasma(q);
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

    if (g0.w > 1.5) {
        vec2 pp = p - g4.zw;
        vec2 c = floor(pp / g4.xy);
        if (pp.x < 0.0 || pp.y < 0.0 || c.x >= g6.x || c.y >= g6.y)
            return vec3(0.0);
        vec3 col = clamp(generate(g4.zw + (c + 0.5) * g4.xy), 0.0, 1.0);
        float flags = g5.x;
        if (flags > 1.5 && g3.z > 0.5)
            col = nearest(col);
        // Generated scenes are mostly dark: a brightness curve that lifts the dim parts, so
        // they get real characters instead of the faintest ones.
        float gi = min(floor(pow(luma3(col), 0.55) * g3.w), g3.w - 1.0);
        vec2 ip = pp - c * g4.xy;
        float cov = texel(vec2(gi * g4.x + ip.x, 1.0 + grid.y + ip.y)).r;
        vec3 fg;
        vec3 bg = vec3(0.0);
        bool tint_bg = mod(flags, 2.0) > 0.5;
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
        float k = max(g3.x, 1.0);
        vec2 b = floor(p / k);
        vec3 col = generate((b + 0.5) * k);
        if (g3.y > 6.0)
            col += (bayer8(b) - 0.5) * g6.z / 255.0;
        else if (g3.y > 2.0)
            col += (bayer4(b) - 0.5) * g6.z / 255.0;
        return nearest(clamp(col, 0.0, 1.0));
    }
    return generate(p + 0.5);
}

void main() {
    vec4 color;
    if (mode > 2.5) {
        color = vec4(generated(), 1.0);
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
