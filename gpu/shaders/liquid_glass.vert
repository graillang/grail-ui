#version 450
#extension GL_EXT_nonuniform_qualifier : require

struct GlassInst {
    vec4 rect;      // x, y, w, h (physical px)
    vec4 clip;      // x, y, w, h (physical px)
    vec4 tint;      // linear r, g, b, tint_alpha
    vec4 optics;    // radius, squircle_n, bevel_px, refraction_px
    vec4 look;      // dispersion, vibrancy, blur_mix, rim_strength
    vec4 shadow;    // shadow_px, shadow_alpha, opacity, ior
    vec4 light;     // light_x, light_y, light_strength, _pad
};

layout(std430, set = 0, binding = 3) readonly buffer GlassBuf {
    GlassInst panels[];
} g_bufs[];

layout(push_constant) uniform Push {
    vec2 viewport;
    uint buf_idx;
    uint base_inst;
    uint scene_tex;
    uint fine_tex;
    uint mid_tex;
    uint blur_tex;
    uint panel_count;
    uint _pad0;
} pc;

layout(location = 0) out vec2 v_pos;
layout(location = 1) flat out uint v_idx;

void main() {
    uint idx = pc.base_inst + uint(gl_InstanceIndex);
    GlassInst g = g_bufs[nonuniformEXT(pc.buf_idx)].panels[idx];
    const vec2 corners[6] = vec2[](
        vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(1.0, 1.0),
        vec2(1.0, 1.0), vec2(0.0, 1.0), vec2(0.0, 0.0)
    );
    vec2 c = corners[gl_VertexIndex];
    vec2 bmin = g.rect.xy;
    vec2 bmax = g.rect.xy + g.rect.zw;
    float pad = max(g.shadow.x, 4.0) * 1.9 + 2.0;  // shadow reach in liquid_glass.frag
    vec2 p = bmin - vec2(pad) + c * ((bmax - bmin) + vec2(pad * 2.0));
    vec2 ndc = (p / pc.viewport) * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    v_pos = p;
    v_idx = idx;
}
