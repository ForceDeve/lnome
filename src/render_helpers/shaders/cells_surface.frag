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

// lnome: a generated ASCII wallpaper on screen. gen_cells.rs has worked out every character
// already; this looks up which one is here and what it looks like, nothing else. The same picture
// as scaled_surface.frag draws from those cells, for about half the work: that one can do
// everything, and the GPU pays for it at every pixel.
uniform vec2 tex_size;     // the client's buffer (the font is in it), texels
uniform vec2 elem_size;    // the surface on screen, physical px
uniform mat3 input_to_geo; // v_coords -> 0..1 across the surface
uniform vec2 cell;         // cell size, physical px
uniform vec2 origin;       // where the grid starts, the drift included
uniform float font_at;     // the buffer's row the font starts at
uniform sampler2D cells;   // per character: rgb5 / 31, glyph / 255
uniform vec2 cells_size;   // columns, rows
uniform float tinted;      // 1 = the cell's background is a dark shade of its colour
uniform vec4 mono;         // one colour for all (a = 1), its background per glyph number (a)
uniform float mono_bg;

void main() {
    vec2 p = floor((input_to_geo * vec3(v_coords, 1.0)).xy * elem_size) - origin;
    vec2 c = floor(p / cell);
    vec3 color = vec3(0.0);
    if (c.x >= 0.0 && c.y >= 0.0 && c.x < cells_size.x && c.y < cells_size.y) {
        vec4 key = texture2D(cells, (c + 0.5) / cells_size);
        float glyph = floor(key.a * 255.0 + 0.5);
        vec2 at = vec2(glyph * cell.x, font_at) + p - c * cell;
        float cov = texture2D(tex, (at + 0.5) / tex_size).r;
        vec3 col = floor(key.rgb * 31.0 + 0.5) / 31.0; // what the 8 bits rounded off
        // The colour at full brightness: the character already says how bright the cell is.
        float m = max(max(col.r, col.g), max(col.b, 8.0 / 255.0));
        vec3 fg = mix(col / m, mono.rgb, mono.a);
        vec3 bg = mix(col * 0.3, mono.rgb * glyph * mono_bg, mono.a) * tinted;
        color = mix(bg, fg, cov);
    }
    gl_FragColor = vec4(color, 1.0) * alpha;

#if defined(DEBUG_FLAGS)
    if (tint == 1.0)
        gl_FragColor = vec4(0.0, 0.2, 0.0, 0.2) + gl_FragColor * 0.8;
#endif
}
