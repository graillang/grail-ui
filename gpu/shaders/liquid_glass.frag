#version 450
#extension GL_EXT_nonuniform_qualifier : require

struct GlassInst {
    vec4 rect;      // x, y, w, h (physical px)
    vec4 clip;      // x, y, w, h
    vec4 tint;      // linear r, g, b, tint_alpha
    vec4 optics;    // radius, squircle_n, bevel_px, refraction_px
    vec4 look;      // dispersion, vibrancy, blur_mix, rim_strength
    vec4 shadow;    // shadow_px, shadow_alpha, opacity, ior
    vec4 light;     // light_x, light_y, light_strength, _pad
};

layout(set = 0, binding = 0) uniform texture2D g_textures[];
layout(set = 0, binding = 2) uniform sampler g_samplers[];
layout(std430, set = 0, binding = 3) readonly buffer GlassBuf {
    GlassInst panels[];
} g_bufs[];

layout(push_constant) uniform Push {
    vec2 viewport;
    uint buf_idx;
    uint base_inst;
    uint scene_tex;    // full-res crisp scene (σ = 0 px)
    uint blur_tex;     // half-res 4-level Dual-Kawase creamy frost (σ ≈ 18 px)
    uint panel_count;
    uint _pad0;
} pc;

layout(location = 0) in vec2 v_pos;
layout(location = 1) flat in uint v_idx;
layout(location = 0) out vec4 o_color;

float ign_dither(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))) - 0.5;
}

vec3 lin_to_srgb(vec3 c) {
    c = max(c, vec3(0.0));
    c = c / (1.0 + max(c - vec3(0.85), vec3(0.0)) * 0.65);
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return clamp(mix(lo, hi, step(vec3(0.0031308), c)), vec3(0.0), vec3(1.0));
}

// Apple continuous-curvature G2 squircle (expanded corner radius for natural roundness)
float sd_squircle(vec2 p, vec2 half_sz, float r, float n) {
    // Full capsules (r >= min_half * 0.95) stay exact circular stadiums
    float min_h = min(half_sz.x, half_sz.y);
    bool is_capsule = (r >= min_h * 0.94);
    float eff_n = is_capsule ? 2.0 : n;
    float expand = (!is_capsule && eff_n > 2.5) ? 1.40 : 1.0;
    float rc = clamp(r * expand, 0.0, min_h);
    vec2 q = abs(p) - (half_sz - vec2(rc));
    if (rc <= 0.001) {
        return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);
    }
    vec2 qp = max(q, 0.0);
    float d_out = (eff_n <= 2.05) ? length(qp) : pow(pow(qp.x, eff_n) + pow(qp.y, eff_n), 1.0 / eff_n);
    return d_out + min(max(q.x, q.y), 0.0) - rc;
}

float eval_sdf_raw(GlassInst g, vec2 p) {
    vec2 hs = g.rect.zw * 0.5;
    return sd_squircle(p - (g.rect.xy + hs), hs, g.optics.x, g.optics.y);
}

vec4 tex_at(uint t, vec2 px) {
    return texture(sampler2D(g_textures[nonuniformEXT(t)], g_samplers[0]), clamp(px / pc.viewport, vec2(0.001), vec2(0.999)));
}

vec3 unpremul_lin(vec4 rgba) {
    return (rgba.a > 1e-4) ? (rgba.rgb / rgba.a) : vec3(0.0);
}

const vec3 LUMA = vec3(0.2126, 0.7152, 0.0722);

float band(float d, float c, float w) {
    float x = (d - c) / w;
    return exp(-x * x);
}

// One height field: liquid meniscus climbing the rim + shallow dome. Returns the ray shift (px) along the
// outward normal: > 0 looks outside the rim (upright, compressed), < 0 magnifies the body. Never folds.
float lens_shift(float d, float rl, float amp, float eta) {
    float e = 0.39 * rl * amp * exp(-d / (0.19 * rl));
    float t = clamp(1.0 - d / rl, 0.0, 1.0);
    float q = 1.0 - t * t;
    float slope = -e / (0.19 * rl) + 1.28 * amp * t * q;
    vec3 ray = refract(vec3(0.0, 0.0, -1.0), normalize(vec3(slope, 0.0, 1.0)), eta);
    return ray.x / -ray.z * (rl * (0.77 + 0.32 * amp * q * q) + e);
}

void main() {
    GlassInst g = g_bufs[nonuniformEXT(pc.buf_idx)].panels[v_idx];
    if (v_pos.x < g.clip.x || v_pos.y < g.clip.y ||
        v_pos.x > g.clip.x + g.clip.z || v_pos.y > g.clip.y + g.clip.w) {
        discard;
    }

    float d_raw = eval_sdf_raw(g, v_pos);
    float eps = 0.75;
    vec2 grad = vec2(
        eval_sdf_raw(g, v_pos + vec2(eps, 0.0)) - eval_sdf_raw(g, v_pos - vec2(eps, 0.0)),
        eval_sdf_raw(g, v_pos + vec2(0.0, eps)) - eval_sdf_raw(g, v_pos - vec2(0.0, eps))
    );
    float glen_unit = length(grad) / (2.0 * eps);
    vec2 n2d = grad / max(length(grad), 1e-4);

    // True Euclidean pixel distance — uniform rim & bevel width around all corners!
    float d_px = d_raw / max(glen_unit, 0.74);

    // Downward contact shadow
    float cov = (1.0 - smoothstep(-0.7, 0.7, d_px)) * g.shadow.z;
    float sh_r = max(g.shadow.x, 4.0);
    float d_sh = max(eval_sdf_raw(g, v_pos - vec2(0.0, sh_r * 0.34)) / max(glen_unit, 0.74), 0.0) / sh_r;
    float sh_a = g.shadow.y * exp(-1.6 * d_sh * d_sh) * (1.0 - smoothstep(0.9, 1.55, d_sh))
               * mix(0.22, 1.0, smoothstep(-0.55, 0.45, n2d.y)) * g.shadow.z;
    if (cov <= 0.001 && sh_a <= 0.002) discard;

    float dither = ign_dither(gl_FragCoord.xy) / 255.0;
    vec4 under = vec4(0.0);
    if (cov < 0.999) {
        vec4 s0 = texture(sampler2D(g_textures[nonuniformEXT(pc.scene_tex)], g_samplers[2]), clamp(v_pos / pc.viewport, 0.001, 0.999));
        float da = clamp(s0.a, 0.0, 1.0);
        vec3 under_lin = unpremul_lin(s0);
        // Coloured light (aurora) is spared, neutral text is not
        float chroma = max(under_lin.r, max(under_lin.g, under_lin.b)) - min(under_lin.r, min(under_lin.g, under_lin.b));
        sh_a *= 1.0 - 0.9 * smoothstep(0.004, 0.05, chroma);
        under = vec4(clamp(lin_to_srgb(under_lin) + dither, vec3(0.0), vec3(1.0)) * da * (1.0 - sh_a), clamp(sh_a + da * (1.0 - sh_a), 0.0, 1.0));
    }
    if (cov <= 0.001) {
        // The glass pass overwrites, so a shadow must not repaint a neighbouring panel with bare scene
        for (uint i = 0u; i < pc.panel_count; ++i) {
            vec4 r = g_bufs[nonuniformEXT(pc.buf_idx)].panels[i].rect;
            vec2 q = abs(v_pos - r.xy - r.zw * 0.5) - r.zw * 0.5;
            if (i != v_idx && max(q.x, q.y) < 0.7) discard;
        }
        o_color = under;
        return;
    }

    float d = max(-d_px, 0.0);
    // Sleek sculpted glass bevel (tight optical meniscus instead of a fat border)
    float rl = max(min(min(g.rect.z, g.rect.w) * 0.5, g.optics.z * 0.52), 1.0);
    float ui = max(g.optics.z / 27.0, 1.0);
    float amp = (g.optics.w * 0.52) / (0.60 * rl);
    float eta = 1.0 / max(g.shadow.w, 1.0);

    float s = lens_shift(d, rl, amp, eta);
    vec2 half_sz = max(g.rect.zw * 0.5, vec2(1.0));
    vec2 local_rel = (v_pos - (g.rect.xy + half_sz)) / half_sz;
    float r2 = clamp(dot(local_rel, local_rel), 0.0, 1.0);
    vec2 radial = -local_rel * min(half_sz * 0.045, vec2(4.5)) * (0.45 + 0.55 * r2) * clamp(amp, 0.0, 1.2);
    vec2 src = v_pos + n2d * s + radial;

    // Clean, uniform 4-level Dual-Kawase creamy frost across the entire pane — refracted cleanly
    // through the curved glass without a smudged variable-blur band or opaque center wall.
    float blur_amt = clamp(g.look.z, 0.0, 1.0);
    vec4 frost_s = tex_at(pc.blur_tex, src);
    vec3 col = unpremul_lin(frost_s);
    float bg_a = frost_s.a;
    if (blur_amt < 0.999) {
        vec4 s0 = tex_at(pc.scene_tex, src);
        col = mix(unpremul_lin(s0), col, blur_amt);
        bg_a = mix(s0.a, bg_a, blur_amt);
    }

    // Uniform optical absorption from rim to center (zero solid/opaque center vs bezel split)
    vec3 hue = g.tint.rgb / max(max(g.tint.r, max(g.tint.g, g.tint.b)), 1e-4);
    vec3 trans = mix(vec3(1.0), hue, 0.24) * exp(-0.78 * g.tint.a);
    float glow = mix(dot(col, LUMA), min(col.r, min(col.g, col.b)), 0.5);
    col *= trans * pow(1.0 + max(glow - 0.004, 0.0) / 0.0065, -0.68);
    col = max(mix(vec3(dot(col, LUMA)), col, mix(1.0, g.look.y, blur_amt)), vec3(0.0));
    // Uniform dark-smoked soft-shoulder rolloff (eliminates bright milkiness while preserving chroma)
    float luma = dot(col, LUMA);
    float col_mx = max(col.r, max(col.g, col.b));
    float col_sat = (col_mx - min(col.r, min(col.g, col.b))) / max(col_mx, 1e-4);
    float cap = mix(0.022, 0.068, smoothstep(0.18, 0.62, col_sat));
    col *= 1.0 / (1.0 + luma / max(cap, 1e-4));

    // Near-opaque tints (reduced transparency) are paint, not glass
    float paint = smoothstep(0.80, 0.92, g.tint.a);
    col = mix(col, g.tint.rgb, paint);
    float filt_a = mix(1.0 - (1.0 - clamp(bg_a, 0.0, 1.0)) * pow(dot(trans, vec3(0.3333)), 0.90), 1.0, paint);

    // Crisp, thin, luminous Fresnel rim highlight (edge glint, zero thick inner band or dark moat)
    vec3 light = vec3(0.0);
    float rim = 1.0 - smoothstep(4.0 * ui, 11.0 * ui, d);
    if (rim > 0.0) {
        const vec3 WARM = vec3(1.0, 0.988, 0.97);
        float face = dot(n2d, normalize(vec2(-0.55, -0.80)));
        float near = max(face, 0.0), far = max(-face, 0.0);
        float run = (v_pos.x - g.rect.x) / (0.275 * g.rect.z) - 1.0;
        float fall = 0.16 + 0.84 / (1.0 + 1.6 * run * run);
        float line = band(d, 0.68 * ui, 0.52 * ui);
        light = WARM * (0.26 * pow(near, 1.5) * fall * line
            + 0.022 * near * fall * exp(-d / (3.0 * ui))
            + 0.52 * pow(near, 24.0) * band(d, 1.05 * ui, 0.80 * ui)
            + 0.095 * pow(far, 1.4) * (1.14 - fall) * line
            + 0.014 * far * (1.14 - fall) * exp(-d / (2.8 * ui))
            + 0.008 * exp(-d / (2.4 * ui)));
        vec2 lp = (g.light.xy - v_pos) / (88.0 * ui);
        light += WARM * exp(-dot(lp, lp)) * g.light.z * 0.42 * line;

        // Subtle coloured ambient light gathered at the thin rim
        vec3 env = unpremul_lin(tex_at(pc.blur_tex, v_pos + n2d * 1.1 * rl));
        float env_mx = max(env.r, max(env.g, env.b));
        float env_sat = (env_mx - min(env.r, min(env.g, env.b))) / max(env_mx, 1e-4);
        env = max(env - 0.005, vec3(0.0)) * smoothstep(0.30, 0.65, env_sat);
        light = (light * g.look.w + env * exp(-d / (0.35 * rl)) * 0.75) * rim;
    }

    // Transmission scales with alpha; reflected light is added on top of it undimmed
    vec3 filt_s = lin_to_srgb(col);
    vec3 lit = clamp(lin_to_srgb(col + light) + dither - (1.0 - filt_a) * filt_s, vec3(0.0), vec3(1.0));
    o_color = mix(under, vec4(lit, max(filt_a, max(lit.r, max(lit.g, lit.b)))), cov);
}
