#version 450

layout(set = 0, binding = 0) uniform sampler2D u_tex;

layout(push_constant) uniform PushConstants {
    vec4 rect;        // x, y, width, height in physical pixels
    vec2 viewport;    // output width, height in physical pixels
    vec2 radius_bw;   // x = corner radius (px), y = border width (px)
    vec4 color;       // RGBA color (mode 1) or tint (mode 0)
    vec4 uv_rect;     // u0, v0, du, dv
    uint mode;        // 0 = textured surface, 1 = SDF rect/ring
    uint opaque;      // 1 = force alpha=1.0 (XRGB/XBGR)
    uint pad0;
    uint pad1;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec2 v_local_px;

layout(location = 0) out vec4 out_color;

float sd_rounded_box(vec2 p, vec2 half_size, float r) {
    vec2 q = abs(p) - half_size + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

void main() {
    float outer_mask = 1.0;
    float d = 0.0;
    float aa = 0.75;

    if (pc.radius_bw.x > 0.0 || pc.mode != 0u) {
        vec2 half_size = pc.rect.zw * 0.5;
        vec2 p = v_local_px - half_size;
        float r = min(pc.radius_bw.x, min(half_size.x, half_size.y));
        d = sd_rounded_box(p, half_size, r);

        // 1px analytical anti-aliasing around signed distance boundary
        outer_mask = 1.0 - smoothstep(-aa, aa, d);
    }

    if (pc.mode == 0u) {
        vec4 tex = texture(u_tex, v_uv);
        if (pc.opaque != 0u) {
            tex.a = 1.0;
        }
        // Premultiplied alpha output
        float a = tex.a * pc.color.a * outer_mask;
        out_color = vec4(tex.rgb * pc.color.rgb * outer_mask, a);
    } else {
        float bw = pc.radius_bw.y;
        float mask = outer_mask;
        if (bw > 0.0) {
            // Hollow focus ring: mask out interior inside border width
            float inner_mask = 1.0 - smoothstep(-aa, aa, d + bw);
            mask = clamp(outer_mask - inner_mask, 0.0, 1.0);
        }
        float a = pc.color.a * mask;
        out_color = vec4(pc.color.rgb * a, a);
    }
}
