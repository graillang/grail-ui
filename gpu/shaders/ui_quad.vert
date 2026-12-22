#version 450
#extension GL_EXT_nonuniform_qualifier : require

struct UiPrim {
    vec4 rect;      // x, y, w, h (physical px)
    vec4 clip;      // x, y, w, h (physical px)
    vec4 uv;        // u0, v0, u1, v1
    vec4 top_col;   // straight r, g, b, a
    vec4 bot_col;   // straight r, g, b, a
    vec4 brd_col;   // straight r, g, b, a
    vec4 params;    // radius, squircle_n, border_px, kind (0=rect, 1=glyph, 2=glow)
    vec4 extra;     // kind=1: (tex_idx, is_color, sampler_idx, 0); kind=2: (height_frac, rim_strength, focus_x, intensity)
};

layout(std430, set = 0, binding = 3) readonly buffer PrimBuf {
    UiPrim prims[];
} g_bufs[];

layout(push_constant) uniform Push {
    vec2 viewport;
    uint buf_idx;
    uint base_inst;
} pc;

layout(location = 0) out vec2 v_pos;
layout(location = 1) out vec2 v_uv;
layout(location = 2) flat out uint v_idx;

void main() {
    uint idx = pc.base_inst + uint(gl_InstanceIndex);
    UiPrim pr = g_bufs[nonuniformEXT(pc.buf_idx)].prims[idx];

    // 2 triangles (6 verts) per quad, padded 1.5 px for analytical AA fringe.
    const vec2 corners[6] = vec2[](
        vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(1.0, 1.0),
        vec2(1.0, 1.0), vec2(0.0, 1.0), vec2(0.0, 0.0)
    );
    vec2 c = corners[gl_VertexIndex];
    float pad = (pr.params.w < 0.5) ? 1.5 : 0.0;
    vec2 p = pr.rect.xy - vec2(pad) + c * (pr.rect.zw + vec2(pad * 2.0));
    vec2 ndc = (p / pc.viewport) * 2.0 - 1.0;

    gl_Position = vec4(ndc, 0.0, 1.0);
    v_pos = p;
    v_uv = mix(pr.uv.xy, pr.uv.zw, c);
    v_idx = idx;
}
