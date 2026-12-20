// Lava lamp: soft blobs that rise, sink and merge. param1: blob size, param2: how many.
vec3 scene(vec2 q) {
    vec2 p = q / elem_size.y;
    float aspect = elem_size.x / elem_size.y;
    float t = scene_time * 0.08;
    float field = 0.0;
    for (int i = 0; i < 8; i++) {
        float fi = float(i);
        if (fi >= param2)
            break;
        vec2 c = vec2(aspect * (0.5 + 0.38 * sin(t * (0.31 + 0.07 * fi) + fi * 2.1)),
                      0.5 + 0.42 * sin(t * (0.23 + 0.05 * fi) + fi * 1.3));
        float r = 0.11 * param1 * (0.8 + 0.4 * fract(fi * 0.618));
        vec2 d = p - c;
        field += r * r / max(dot(d, d), 1e-5);
    }
    vec3 col = scene_color();
    float inside = smoothstep(0.85, 1.15, field);
    float glow = clamp(field * 0.35, 0.0, 1.0);
    vec3 bg = col * (0.05 + 0.10 * glow) + vec3(0.02, 0.01, 0.03);
    vec3 blob = col * (0.65 + 0.35 * clamp(field - 1.0, 0.0, 1.0));
    return mix(bg, blob, inside);
}
