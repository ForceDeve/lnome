// Closing: shrinks a little towards the middle and fades out.
vec4 close_color(vec3 coords_geo, vec3 size_geo) {
    float t = niri_clamped_progress;
    float s = 1.0 - 0.08 * t;
    vec2 p = (coords_geo.xy - 0.5) / s + 0.5;
    if (p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0)
        return vec4(0.0);
    vec3 tex = niri_geo_to_tex * vec3(p, 1.0);
    return texture2D(niri_tex, tex.st) * (1.0 - t);
}
