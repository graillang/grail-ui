#version 450
#extension GL_EXT_nonuniform_qualifier : require

struct GlassInst {
    vec4 rect;      // x, y, w, h (physical px)
    vec4 clip;      // x, y, w, h
    vec4 tint;      // linear r, g, b, tint_alpha
    vec4 optics;    // radius, squircle_n, bevel_px, refraction_px
    vec4 look;      // dispersion, vibrancy, blur_mix, rim_strength
    vec4 shadow;    // shadow_px, shadow_alpha, sheen_alpha, ior
    vec4 light;     // light_x, light_y, light_strength, morph_k
    vec4 partner;   // partner rect x, y, w, h (w<=0 if none)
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
    uint scene_tex;
    uint blur_tight_tex;
    uint blur_frost_tex;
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

float smin_poly(float a, float b, float k) {
    float h = max(k - abs(a - b), 0.0) / max(k, 0.0001);
    return min(a, b) - h * h * k * 0.25;
}

float eval_sdf_raw(GlassInst g, vec2 p) {
    vec2 hs = g.rect.zw * 0.5;
    float d = sd_squircle(p - (g.rect.xy + hs), hs, g.optics.x, g.optics.y);
    if (g.partner.z > 0.5 && g.light.w > 0.5) {
        vec2 phs = g.partner.zw * 0.5;
        float dp = sd_squircle(p - (g.partner.xy + phs), phs, g.optics.x, g.optics.y);
        d = smin_poly(d, dp, g.light.w);
    }
    return d;
}

// Multi-mip backdrop sampler: never mixes sharp + heavy blur (zero double-vision ghosting!).
// level in [0, 2]: 0 = sharp scene_tex (lens edge), 1 = tight blur (~5px), 2 = deep frost (~26px)
vec3 sample_mip_lin(vec2 uv, float level) {
    vec2 cuv = clamp(uv, vec2(0.001), vec2(0.999));
    if (level <= 1.0) {
        vec3 s0 = texture(sampler2D(g_textures[nonuniformEXT(pc.scene_tex)], g_samplers[0]), cuv).rgb;
        vec3 s1 = texture(sampler2D(g_textures[nonuniformEXT(pc.blur_tight_tex)], g_samplers[0]), cuv).rgb;
        return mix(s0, s1, clamp(level, 0.0, 1.0));
    } else {
        vec3 s1 = texture(sampler2D(g_textures[nonuniformEXT(pc.blur_tight_tex)], g_samplers[0]), cuv).rgb;
        vec3 s2 = texture(sampler2D(g_textures[nonuniformEXT(pc.blur_frost_tex)], g_samplers[0]), cuv).rgb;
        return mix(s1, s2, clamp(level - 1.0, 0.0, 1.0));
    }
}

vec3 apply_vibrancy_lin(vec3 col, float sat_boost) {
    float luma = dot(col, vec3(0.2126, 0.7152, 0.0722));
    return max(mix(vec3(luma), col, sat_boost), vec3(0.0));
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

    // Dual-layer shadow (tight contact AO + wide Gaussian elevation umbra), attenuated over bright glow
    float sh_r = max(g.shadow.x, 4.0);
    float d_sh_ao = eval_sdf_raw(g, v_pos - vec2(0.0, 2.0)) / max(glen_unit, 0.74);
    float d_sh_el = eval_sdf_raw(g, v_pos - vec2(0.0, sh_r * 0.30)) / max(glen_unit, 0.74);
    float sh_ao = exp(-max(d_sh_ao, 0.0) * max(d_sh_ao, 0.0) / 14.0) * g.shadow.y * 0.75;
    float sh_el = exp(-max(d_sh_el, 0.0) * max(d_sh_el, 0.0) / (sh_r * sh_r * 0.55)) * g.shadow.y * 0.60;
    float sh_a = clamp(sh_ao + sh_el, 0.0, 0.65);

    vec2 uv0 = v_pos / pc.viewport;
    if (sh_a > 0.002 && d_px > -1.0) {
        vec3 under_lin = texture(sampler2D(g_textures[nonuniformEXT(pc.scene_tex)], g_samplers[0]), clamp(uv0, 0.001, 0.999)).rgb;
        float under_luma = dot(under_lin, vec3(0.2126, 0.7152, 0.0722));
        // Soften shadow over emissive aurora light so it never cuts a dirty black soot trench
        sh_a *= mix(1.0, 0.06, clamp(under_luma * 8.0, 0.0, 1.0));
    }

    float aa = 0.7;
    float cov = 1.0 - smoothstep(-aa, aa, d_px);
    if (cov <= 0.001) {
        if (sh_a <= 0.002) discard;
        o_color = vec4(0.0, 0.0, 0.0, sh_a);
        return;
    }

    // Clamp bevel to element size so compact 34px pills stay jewel-like, not chrome bricks
    float bevel = min(max(g.optics.z, 1.0), min(g.rect.z, g.rect.w) * 0.32);
    float u = clamp(-d_px / bevel, 0.0, 1.0); // 0 at outer rim, 1 in flat interior
    float inv_u = 1.0 - u;

    // Convex optical lens normal: steep curl in outer bevel, smooth flat plateau inside
    float dome_slope = pow(inv_u, 1.6) * smoothstep(1.0, 0.05, u);
    vec3 N = normalize(vec3(n2d * dome_slope * 1.4, sqrt(max(0.08, 1.0 - min(0.92, dome_slope * dome_slope * 1.2)))));
    vec3 V = vec3(0.0, 0.0, 1.0);

    // Snell's law perimeter lensing (strong & visible in curved bevel, 0 in center)
    float ior = max(g.shadow.w, 1.0);
    vec3 refr = refract(-V, N, 1.0 / ior);
    vec2 refr_px = refr.xy * g.optics.w * (1.0 - u * u);
    vec2 base_off = refr_px / pc.viewport;

    // Continuous pyramid mip transition:
    //   Outer lip (u < 0.22): sharp-to-tight blur (wet optical lensing!)
    //   Interior  (u > 0.35): 100% deep frost (zero sharp double-vision behind text!)
    float max_mip = mix(0.0, 2.0, clamp(g.look.z, 0.0, 1.0));
    float mip_level = mix(0.20, max_mip, smoothstep(0.05, 0.62, u));

    // Edge-localized subtle prismatic RGB chromatic dispersion
    float disp = g.look.x * inv_u * inv_u;
    vec3 bg_lin;
    if (g.optics.w > 0.05 && disp > 0.002) {
        vec2 off_r = base_off * (1.0 + disp * 0.55);
        vec2 off_g = base_off;
        vec2 off_b = base_off * (1.0 - disp * 0.55);
        bg_lin.r = sample_mip_lin(uv0 + off_r, mip_level).r;
        bg_lin.g = sample_mip_lin(uv0 + off_g, mip_level).g;
        bg_lin.b = sample_mip_lin(uv0 + off_b, mip_level).b;
    } else if (g.optics.w > 0.05) {
        bg_lin = sample_mip_lin(uv0 + base_off, mip_level);
    } else {
        bg_lin = sample_mip_lin(uv0, mip_level);
    }

    // Soft-knee backdrop luminance compression (Apple dark glass legibility guarantee!)
    float bg_luma = dot(bg_lin, vec3(0.2126, 0.7152, 0.0722));
    vec3 bg_comp = bg_lin / (1.0 + bg_luma * 2.0);
    bg_comp = apply_vibrancy_lin(bg_comp, g.look.y);

    // Linear smoked-glass body tint (NO flat top white sheen!)
    vec3 body_lin = mix(bg_comp, g.tint.rgb, g.tint.a);
    // Optional whisper-thin top sheen only if explicitly requested
    if (g.shadow.z > 0.001) {
        float ty = clamp((v_pos.y - g.rect.y) / max(g.rect.w, 1.0), 0.0, 1.0);
        body_lin += vec3(1.0) * pow(1.0 - ty, 3.0) * g.shadow.z * 0.08;
    }

    // Apple signature: razor-thin opposing-diagonal Fresnel catchlight (NOT a flat white outline!)
    float rim_band  = exp(-pow((d_px + 0.65) / 0.60, 2.0));
    float inner_lip = exp(-pow((d_px + 2.4) / 1.5, 2.0)) * 0.16;

    vec2 L1 = normalize(vec2(-0.62, -0.78));
    vec2 L2 = normalize(vec2( 0.58,  0.81));
    float lobe_tl = pow(max(dot(n2d, L1), 0.0), 4.8);
    float lobe_br = pow(max(dot(n2d, L2), 0.0), 5.2) * 0.52;

    // Cursor-tracked specular sweep along rim
    float spec_cursor = 0.0;
    if (g.light.z > 0.01) {
        vec2 lp = (g.light.xy - v_pos) / max(min(g.rect.z, g.rect.w) * 1.4, 110.0);
        float dist_fall = exp(-dot(lp, lp) * 1.1);
        vec3 L_cur = normalize(vec3(g.light.xy - v_pos, 110.0));
        vec3 H_cur = normalize(L_cur + V);
        spec_cursor = (0.25 + 0.75 * pow(max(dot(N, H_cur), 0.0), 18.0)) * dist_fall * g.light.z;
    }

    float ndotv = clamp(dot(N, V), 0.0, 1.0);
    float fresnel = 0.03 + 0.97 * pow(1.0 - ndotv, 4.2);

    // Corner-weighted caustics: whisper-subtle along flat straight bars, liquid peaks at curved G2 corners
    float corner_k = 0.42 + 1.25 * pow(clamp(2.0 * abs(n2d.x * n2d.y), 0.0, 1.0), 1.35);
    float rim_profile = 0.024 + (0.52 * lobe_tl + 0.28 * lobe_br) * corner_k + 0.32 * spec_cursor;

    // Warm champagne-alabaster specular rim coupled strongly to refracted backdrop light
    vec3 rim_col = mix(vec3(0.84, 0.78, 0.75), bg_lin * 2.6 + vec3(0.055), 0.72);
    vec3 caustic = rim_col * (
        rim_band * rim_profile +
        inner_lip * (lobe_tl + lobe_br * 0.8 + spec_cursor * 0.5) +
        fresnel * (0.04 + 0.16 * (lobe_tl + lobe_br) + 0.12 * spec_cursor)
    ) * g.look.w;

    vec3 final_lin = body_lin + caustic;
    vec3 final_srgb = lin_to_srgb(final_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
    final_srgb = clamp(final_srgb, vec3(0.0), vec3(1.0));

    float out_a = cov + sh_a * (1.0 - cov);
    o_color = vec4(final_srgb * cov, out_a);
}
