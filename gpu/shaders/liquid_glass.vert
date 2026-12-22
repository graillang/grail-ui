#version 450
#extension GL_EXT_nonuniform_qualifier : require

struct GlassInst {
    vec4 rect;      // x, y, w, h (physical px)
    vec4 clip;      // x, y, w, h (physical px)
    vec4 tint;      // linear r, g, b, tint_alpha
    vec4 optics;    // radius, squircle_n, bevel_px, refraction_px
    vec4 look;      // dispersion, vibrancy, blur_mix, rim_strength
    vec4 shadow;    // shadow_px, shadow_alpha, sheen_alpha, ior
    vec4 light;     // light_x, light_y, light_strength, morph_k
    vec4 partner;   // partner rect x, y, w, h (w<=0 if none)
};

layout(std430, set = 0, binding = 3) readonly buffer GlassBuf {
    GlassInst panels[];
} g_bufs[];

layout(push_constant) uniform Push {
    vec2 viewport;
    uint buf_idx;
    uint base_inst;
    uint scene_tex;
    uint blur_tight_tex;
    uint blur_frost_tex;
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
    if (g.partner.z > 0.5 && g.light.w > 0.5) {
        bmin = min(bmin, g.partner.xy);
        bmax = max(bmax, g.partner.xy + g.partner.zw);
    }
    float pad = max(g.shadow.x * 2.2, 6.0) + 6.0;
    vec2 p = bmin - vec2(pad) + c * ((bmax - bmin) + vec2(pad * 2.0));
    vec2 ndc = (p / pc.viewport) * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    v_pos = p;
    v_idx = idx;
}
