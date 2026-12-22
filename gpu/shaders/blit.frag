#version 450
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform texture2D g_textures[];
layout(set = 0, binding = 2) uniform sampler g_samplers[];

layout(push_constant) uniform Push {
    uint src_tex;
    uint _p0;
    uint _p1;
    uint _p2;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

float ign_dither(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))) - 0.5;
}

vec3 lin_to_srgb(vec3 c) {
    c = max(c, vec3(0.0));
    // Soft highlight shoulder prevents harsh RGB channel clipping on emissive peaks
    c = c / (1.0 + max(c - vec3(0.85), vec3(0.0)) * 0.65);
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return clamp(mix(lo, hi, step(vec3(0.0031308), c)), vec3(0.0), vec3(1.0));
}

void main() {
    vec4 lin = texture(sampler2D(g_textures[nonuniformEXT(pc.src_tex)], g_samplers[2]), v_uv);
    float a = clamp(lin.a, 0.0, 1.0);
    vec3 straight = (a > 1e-4) ? (lin.rgb / a) : vec3(0.0);
    vec3 srgb = lin_to_srgb(straight) + ign_dither(gl_FragCoord.xy) / 255.0;
    o_color = vec4(clamp(srgb, vec3(0.0), vec3(1.0)) * a, a);
}
