#version 450

layout(push_constant) uniform PushConstants {
    vec4 rect;        // x, y, width, height in physical pixels
    vec2 viewport;    // output width, height in physical pixels
    vec2 radius_bw;   // x = corner radius (px), y = border width (px, 0 = filled/textured)
    vec4 color;       // RGBA color (mode 1) or tint/alpha (mode 0)
    vec4 uv_rect;     // u0, v0, du, dv (supports CSD window_geometry crop & Y_INVERT)
    uint mode;        // 0 = textured surface, 1 = SDF rect/ring
    uint opaque;      // 1 = force alpha=1.0 (XRGB/XBGR formats)
    uint pad0;
    uint pad1;
} pc;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec2 v_local_px;

void main() {
    // Two triangles forming [0,1]^2 from 6 vertices (no vertex buffer needed)
    const vec2 corners[6] = vec2[6](
        vec2(0.0, 0.0),
        vec2(1.0, 0.0),
        vec2(0.0, 1.0),
        vec2(1.0, 0.0),
        vec2(1.0, 1.0),
        vec2(0.0, 1.0)
    );

    vec2 uv = corners[gl_VertexIndex];
    vec2 pos_px = pc.rect.xy + uv * pc.rect.zw;
    vec2 ndc = (pos_px / pc.viewport) * 2.0 - 1.0;

    gl_Position = vec4(ndc, 0.0, 1.0);
    v_uv = pc.uv_rect.xy + uv * pc.uv_rect.zw;
    v_local_px = uv * pc.rect.zw;
}
