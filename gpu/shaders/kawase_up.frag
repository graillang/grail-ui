#version 450
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform texture2D g_textures[];
layout(set = 0, binding = 2) uniform sampler g_samplers[];

layout(push_constant) uniform Push {
    vec2 inv_src_size;
    float offset;
    uint src_tex;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

void main() {
    vec2 hp = pc.inv_src_size * pc.offset;
    vec4 c = vec4(0.0);
    c += texture(sampler2D(g_textures[nonuniformEXT(pc.src_tex)], g_samplers[0]), v_uv + vec2(-hp.x * 2.0, 0.0));
    c += texture(sampler2D(g_textures[nonuniformEXT(pc.src_tex)], g_samplers[0]), v_uv + vec2(-hp.x,  hp.y)) * 2.0;
    c += texture(sampler2D(g_textures[nonuniformEXT(pc.src_tex)], g_samplers[0]), v_uv + vec2(0.0,   hp.y * 2.0));
    c += texture(sampler2D(g_textures[nonuniformEXT(pc.src_tex)], g_samplers[0]), v_uv + vec2( hp.x,  hp.y)) * 2.0;
    c += texture(sampler2D(g_textures[nonuniformEXT(pc.src_tex)], g_samplers[0]), v_uv + vec2( hp.x * 2.0, 0.0));
    c += texture(sampler2D(g_textures[nonuniformEXT(pc.src_tex)], g_samplers[0]), v_uv + vec2( hp.x, -hp.y)) * 2.0;
    c += texture(sampler2D(g_textures[nonuniformEXT(pc.src_tex)], g_samplers[0]), v_uv + vec2(0.0,  -hp.y * 2.0));
    c += texture(sampler2D(g_textures[nonuniformEXT(pc.src_tex)], g_samplers[0]), v_uv + vec2(-hp.x, -hp.y)) * 2.0;
    o_color = c / 12.0;
}
