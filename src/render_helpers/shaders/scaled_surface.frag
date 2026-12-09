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
// generator. Texels are always read at their centres, so the texture filter doesn't matter.
uniform float mode;
uniform vec2 tex_size;     // buffer size in texels
uniform vec2 elem_size;    // the surface on screen, physical px
uniform mat3 input_to_geo; // v_coords -> 0..1 across the surface
uniform vec2 grid;         // columns, rows
uniform vec2 cell;         // cell size, physical px
uniform vec2 origin;       // top-left of the grid on the surface, physical px
uniform float tinted;      // 1 = cell background is a dark shade of its colour
uniform vec3 mono;         // fixed foreground colour, (0,0,0) = the cell's own
uniform float nglyph;
// mode 3 = generated, the black hole: the buffer is a header row and a map of where each
// pixel's light ray ends (lnome-wallpaper traced it once, bending it around the hole); this
// spins the disk. Same maths as lnome-wallpaper/blackhole.c (bh_disk_color): keep in step.
uniform float time;        // seconds
uniform vec2 disk;         // inner, outer radius (Schwarzschild radii)
uniform vec3 look;         // rotation speed, Doppler beaming, exposure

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

float hash2(vec2 p) {
    return fract(sin(p.x * 12.9898 + p.y * 78.233) * 43758.5453);
}

// Value noise, periodic in x with period `per`.
float vnoise(vec2 p, float per) {
    vec2 i = floor(p);
    vec2 f = p - i;
    vec2 u = f * f * (3.0 - 2.0 * f);
    float x0 = mod(i.x, per);
    float x1 = mod(i.x + 1.0, per);
    float a = hash2(vec2(x0, i.y));
    float b = hash2(vec2(x1, i.y));
    float c = hash2(vec2(x0, i.y + 1.0));
    float d = hash2(vec2(x1, i.y + 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

vec3 black_hole() {
    vec2 g = (input_to_geo * vec3(v_coords, 1.0)).xy;
    vec2 m = clamp(floor(g * grid), vec2(0.0), grid - 1.0);
    vec4 t = texel(vec2(m.x, 1.0 + m.y));
    float gc = floor(t.a * 255.0 + 0.5);
    if (gc < 0.5)
        return t.rgb; // the sky (or the hole: black)

    vec3 k = floor(t.rgb * 255.0 + 0.5);
    float v = k.r * 65536.0 + k.g * 256.0 + k.b;
    float rc = floor(v / 4096.0);
    float r = mix(disk.x, disk.y, (rc - 1.0) / 4094.0);
    float phi = (v - rc * 4096.0) / 4096.0;
    float dop = mix(0.2, 1.8, (gc - 1.0) / 254.0);

    // Keplerian: inner rings turn faster (period ∝ r^1.5).
    float turns = fract(time * look.x * pow(r, -1.5));
    float a = fract(phi - turns);
    float n = 0.55 * vnoise(vec2(a * 48.0, r * 2.2), 48.0)
        + 0.3 * vnoise(vec2(a * 128.0, r * 6.0), 128.0)
        + 0.15 * vnoise(vec2(a * 300.0, r * 13.0), 300.0);
    float rings = 0.65 + 0.35 * vnoise(vec2(0.5, r * 3.1), 1e9);
    float dens = (0.5 + 0.5 * n * n * 1.8) * rings;
    // Brightness of a thin disk, ∝ r⁻³ (1 - √(r_in/r)), 1 at its peak; fade out at the rim.
    float x = r / disk.x;
    float prof = pow(x, -3.0) * (1.0 - 1.0 / sqrt(x)) / 0.0566;
    prof *= 1.0 - smoothstep(disk.y * 0.7, disk.y, r);
    float gb = mix(1.0, dop, look.y);
    float bright = prof * dens * gb * gb * gb;
    float temp = clamp(0.28 + 0.62 * pow(prof, 0.45) * gb, 0.0, 1.2);
    vec3 col;
    if (temp < 0.5) {
        float q = temp / 0.5;
        col = vec3(mix(0.55, 1.0, q), mix(0.12, 0.45, q), mix(0.03, 0.1, q));
    } else {
        float q = clamp((temp - 0.5) / 0.6, 0.0, 1.0);
        col = vec3(1.0, mix(0.45, 0.9, q), mix(0.1, 0.68, q));
    }
    return col * (1.0 - exp(-bright * look.z));
}

void main() {
    vec4 color;
    if (mode > 2.5) {
        color = vec4(black_hole(), 1.0);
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
