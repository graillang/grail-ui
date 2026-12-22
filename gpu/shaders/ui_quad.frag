#version 450
#extension GL_EXT_nonuniform_qualifier : require

struct UiPrim {
    vec4 rect;
    vec4 clip;
    vec4 uv;
    vec4 top_col;   // linear r, g, b, straight a
    vec4 bot_col;   // linear r, g, b, straight a
    vec4 brd_col;   // linear r, g, b, straight a
    vec4 params;    // radius, squircle_n, border_px, kind (0=rect, 1=glyph, 2=glow)
    vec4 extra;
};

layout(set = 0, binding = 0) uniform texture2D g_textures[];
layout(set = 0, binding = 2) uniform sampler g_samplers[];
layout(std430, set = 0, binding = 3) readonly buffer PrimBuf {
    UiPrim prims[];
} g_bufs[];

layout(push_constant) uniform Push {
    vec2 viewport;
    uint buf_idx;
    uint base_inst;
    uint encode_srgb; // 0 = linear HDR scene target, 1 = sRGB swapchain target
} pc;

layout(location = 0) in vec2 v_pos;
layout(location = 1) in vec2 v_uv;
layout(location = 2) flat in uint v_idx;
layout(location = 0) out vec4 o_color;

float ign_dither(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))) - 0.5;
}

vec3 srgb_to_lin(vec3 c) {
    vec3 lo = c / 12.92;
    vec3 hi = pow(max((c + 0.055) / 1.055, vec3(0.0)), vec3(2.4));
    return mix(lo, hi, step(vec3(0.04045), c));
}

vec3 lin_to_srgb(vec3 c) {
    c = max(c, vec3(0.0));
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return clamp(mix(lo, hi, step(vec3(0.0031308), c)), vec3(0.0), vec3(1.0));
}

// Normalized G2 squircle SDF in true Euclidean pixels
float sd_squircle_raw(vec2 p, vec2 half_sz, float r, float n) {
    float expand = (n > 2.5) ? 1.38 : 1.0;
    float rc = clamp(r * expand, 0.0, min(half_sz.x, half_sz.y));
    vec2 q = abs(p) - (half_sz - vec2(rc));
    if (rc <= 0.001) {
        return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);
    }
    vec2 qp = max(q, 0.0);
    float d_out = (n <= 2.05) ? length(qp) : pow(pow(qp.x, n) + pow(qp.y, n), 1.0 / n);
    return d_out + min(max(q.x, q.y), 0.0) - rc;
}

float sd_squircle_px(vec2 p, vec2 half_sz, float r, float n) {
    float d = sd_squircle_raw(p, half_sz, r, n);
    if (n <= 2.05) return d;
    float eps = 0.5;
    vec2 g = vec2(
        sd_squircle_raw(p + vec2(eps, 0.0), half_sz, r, n) - sd_squircle_raw(p - vec2(eps, 0.0), half_sz, r, n),
        sd_squircle_raw(p + vec2(0.0, eps), half_sz, r, n) - sd_squircle_raw(p - vec2(0.0, eps), half_sz, r, n)
    ) / (2.0 * eps);
    return d / max(length(g), 0.72);
}

void main() {
    UiPrim pr = g_bufs[nonuniformEXT(pc.buf_idx)].prims[v_idx];
    if (v_pos.x < pr.clip.x || v_pos.y < pr.clip.y ||
        v_pos.x > pr.clip.x + pr.clip.z || v_pos.y > pr.clip.y + pr.clip.w) {
        discard;
    }

    int kind = int(pr.params.w + 0.5);

    if (kind == 1) {
        uint tid = uint(pr.extra.x + 0.5);
        uint sid = uint(pr.extra.z + 0.5);
        vec4 tex = texture(sampler2D(g_textures[nonuniformEXT(tid)], g_samplers[nonuniformEXT(sid)]), v_uv);
        if (pr.extra.y > 0.5) {
            vec3 rgb = (pc.encode_srgb == 0u) ? srgb_to_lin(tex.rgb) * pr.top_col.rgb : tex.rgb * lin_to_srgb(pr.top_col.rgb);
            float a = tex.a * pr.top_col.a;
            o_color = vec4(rgb * a, a);
        } else {
            // Monochrome glyph coverage: blend in sRGB when encoding directly to swapchain
            // (preserving crisp glyph weight on dark ink), or linear into scene_tex.
            float cov = tex.a;
            float a = cov * pr.top_col.a;
            vec3 rgb = (pc.encode_srgb != 0u) ? lin_to_srgb(pr.top_col.rgb) : pr.top_col.rgb;
            o_color = vec4(rgb * a, a);
        }
        return;
    }

    if (kind == 2) {
        // Calm architectural elliptical aurora mode glow (linear HDR, zero white laser clip!)
        vec2 local = (v_pos - pr.rect.xy) / max(pr.rect.zw, vec2(1.0));
        float from_bottom = clamp(1.0 - local.y, 0.0, 1.0);
        float hfrac = max(pr.extra.x, 0.001);
        float rim_k = pr.extra.y;
        float focus_x = pr.extra.z;
        float intensity = pr.extra.w;

        // Elliptical aurora tightly focused under composer dock; corners return cleanly to #120f10
        float dx = local.x - focus_x;
        float h_focus = exp(-dx * dx * 11.5);
        float h_env = h_focus * smoothstep(0.50, 0.20, abs(dx));
        vec3 col_lin = mix(pr.bot_col.rgb, pr.top_col.rgb, clamp(0.30 + 0.70 * h_focus, 0.0, 1.0));

        // Smooth exponential vertical rise respecting hfrac (no muddy wall-to-wall wash)
        float t = clamp(from_bottom / hfrac, 0.0, 1.0);
        float aurora = pow(1.0 - t, 3.0) * h_env * intensity * 0.22;
        float pool = exp(-from_bottom / max(hfrac * 0.36, 0.01)) * h_env * intensity * 0.16;

        // Subtle colored horizon kiss along bottom edge (tinted, NEVER white!)
        float dist_px = (pr.rect.y + pr.rect.w) - v_pos.y;
        float edge_h = exp(-(dist_px * dist_px) / 4.0);
        float edge_x = pow(h_focus, 1.35) * smoothstep(0.06, 0.26, local.x) * smoothstep(0.94, 0.74, local.x);
        float horizon = edge_h * edge_x * rim_k * 0.15;

        vec3 lit_lin = col_lin * (aurora + pool) + mix(col_lin, col_lin * 1.22 + vec3(0.025), 0.22) * horizon;
        if (pc.encode_srgb != 0u) {
            float alpha = clamp(aurora * 1.4 + pool * 1.2 + horizon * 1.5, 0.0, 0.85);
            vec3 s = lin_to_srgb(lit_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(s, vec3(0.0), vec3(1.0)), alpha);
        } else {
            // In GR_BLEND_PREMULTIPLIED (out = src.rgb + dst.rgb * (1 - src.a)), alpha = 0.0 is pure physical additive HDR light!
            o_color = vec4(max(lit_lin, vec3(0.0)), 0.0);
        }
        return;
    }

    // kind == 0: Euclidean-normalized G2 squircle / rounded rect
    vec2 half_sz = pr.rect.zw * 0.5;
    vec2 center = pr.rect.xy + half_sz;
    float d = sd_squircle_px(v_pos - center, half_sz, pr.params.x, pr.params.y);
    float aa = 0.7;
    float cov = 1.0 - smoothstep(-aa, aa, d);
    if (cov <= 0.001) discard;

    float ty = clamp((v_pos.y - pr.rect.y) / max(pr.rect.w, 1.0), 0.0, 1.0);
    vec4 fill = mix(pr.top_col, pr.bot_col, ty);

    vec4 col = fill;
    float bw = pr.params.z;
    if (bw > 0.01 && pr.brd_col.a > 0.001) {
        float inner_cov = 1.0 - smoothstep(-aa, aa, d + bw);
        float rim_w = clamp(1.0 - inner_cov, 0.0, 1.0);
        float ba = pr.brd_col.a * rim_w;
        float out_a = ba + col.a * (1.0 - ba);
        vec3 out_rgb = (out_a > 0.0001)
            ? (pr.brd_col.rgb * ba + col.rgb * col.a * (1.0 - ba)) / out_a
            : vec3(0.0);
        col = vec4(out_rgb, out_a);
    }

    float a = col.a * cov;
    if (pc.encode_srgb != 0u) {
        vec3 s = lin_to_srgb(col.rgb) + ign_dither(gl_FragCoord.xy) / 255.0;
        o_color = vec4(clamp(s, vec3(0.0), vec3(1.0)) * a, a);
    } else {
        o_color = vec4(col.rgb * a, a);
    }
}
