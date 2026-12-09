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

void main() {
    vec4 color;
    if (mode > 1.5) {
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
