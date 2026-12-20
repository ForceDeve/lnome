// Genie: the window pours into its dock icon, the edge nearest the icon first.
// niri_target: the icon (x, y, width, height) where 0..1 is the window.
vec4 minimize_color(vec3 coords_geo, vec3 size_geo) {
    float t = niri_clamped_progress;
    vec2 p = coords_geo.xy;
    vec4 tg = niri_target;
    // Work as if the icon were below the window.
    bool up = tg.y + tg.w * 0.5 < 0.5;
    if (up) {
        p.y = 1.0 - p.y;
        tg.y = 1.0 - tg.y - tg.w;
    }
    float to = tg.y + tg.w * 0.5;
    // The near edge goes first, the far edge follows.
    float near = mix(1.0, to, clamp(t * 1.7, 0.0, 1.0));
    float far = mix(0.0, to, clamp((t - 0.25) / 0.75, 0.0, 1.0));
    float v = (p.y - far) / max(near - far, 1e-4);
    // The nearer a row is to the icon, the narrower it is.
    float d = clamp((p.y - far) / max(to - far, 1e-4), 0.0, 1.0);
    // ... and by the end every row is as narrow as the icon.
    float pinch = clamp(smoothstep(0.0, 1.0, d) * clamp(t * 2.2, 0.0, 1.0) + smoothstep(0.35, 0.9, t), 0.0, 1.0);
    float left = mix(0.0, tg.x, pinch);
    float right = mix(1.0, tg.x + tg.z, pinch);
    float u = (p.x - left) / max(right - left, 1e-4);
    if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0)
        return vec4(0.0);
    if (up)
        v = 1.0 - v;
    vec3 tex = niri_geo_to_tex * vec3(u, v, 1.0);
    return texture2D(niri_tex, tex.st) * (1.0 - smoothstep(0.85, 1.0, t));
}
