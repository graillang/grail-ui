#version 450
#extension GL_EXT_nonuniform_qualifier : require

struct GlassInst {
    vec4 rect;      // x, y, w, h (physical px)
    vec4 clip;      // x, y, w, h
    vec4 tint;      // linear r, g, b, tint_alpha
    vec4 optics;    // radius, squircle_n, bevel_px, refraction_px
    vec4 look;      // dispersion, vibrancy, blur_mix, rim_strength
    vec4 shadow;    // shadow_px, shadow_alpha, _pad, ior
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

float eval_sdf_raw(GlassInst g, vec2 p) {
    vec2 hs = g.rect.zw * 0.5;
    return sd_squircle(p - (g.rect.xy + hs), hs, g.optics.x, g.optics.y);
}

// Multi-mip backdrop sampler: never mixes sharp + heavy blur (zero double-vision ghosting!).
// level in [0, 2]: 0 = sharp scene_tex (lens edge), 1 = tight blur (~5px), 2 = deep frost (~26px)
vec4 sample_mip_rgba(vec2 uv, float level) {
    vec2 cuv = clamp(uv, vec2(0.001), vec2(0.999));
    if (level <= 1.0) {
        vec4 s0 = texture(sampler2D(g_textures[nonuniformEXT(pc.scene_tex)], g_samplers[0]), cuv);
        vec4 s1 = texture(sampler2D(g_textures[nonuniformEXT(pc.blur_tight_tex)], g_samplers[0]), cuv);
        return mix(s0, s1, clamp(level, 0.0, 1.0));
    } else {
        vec4 s1 = texture(sampler2D(g_textures[nonuniformEXT(pc.blur_tight_tex)], g_samplers[0]), cuv);
        vec4 s2 = texture(sampler2D(g_textures[nonuniformEXT(pc.blur_frost_tex)], g_samplers[0]), cuv);
        return mix(s1, s2, clamp(level - 1.0, 0.0, 1.0));
    }
}

vec3 unpremul_lin(vec4 rgba) {
    return (rgba.a > 1e-4) ? (rgba.rgb / rgba.a) : vec3(0.0);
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

    // Directional downward drop shadow (never smudges soot around the top/side rims)
    float sh_r = max(g.shadow.x, 4.0);
    float sh_dir = mix(0.18, 1.0, smoothstep(-0.55, 0.45, n2d.y));
    float d_sh_ao = eval_sdf_raw(g, v_pos - vec2(0.0, 3.0)) / max(glen_unit, 0.74);
    float d_sh_el = eval_sdf_raw(g, v_pos - vec2(0.0, sh_r * 0.34)) / max(glen_unit, 0.74);
    float sh_ao = exp(-max(d_sh_ao, 0.0) * max(d_sh_ao, 0.0) / 12.0) * g.shadow.y * 0.62 * sh_dir;
    float sh_el = exp(-max(d_sh_el, 0.0) * max(d_sh_el, 0.0) / (sh_r * sh_r * 0.52)) * g.shadow.y * 0.52 * sh_dir;
    float sh_a = clamp(sh_ao + sh_el, 0.0, 0.60);

    vec2 uv0 = v_pos / pc.viewport;
    vec4 s0_raw = texture(sampler2D(g_textures[nonuniformEXT(pc.scene_tex)], g_samplers[2]), clamp(uv0, 0.001, 0.999));
    float da = clamp(s0_raw.a, 0.0, 1.0);
    if (sh_a > 0.002 && d_px > -1.0) {
        vec3 under_lin = unpremul_lin(s0_raw);
        float under_luma = dot(under_lin, vec3(0.2126, 0.7152, 0.0722));
        // Suppress dark shadow soot over translucent wallpaper AND colored emissive aurora
        float trans_sh = mix(0.42, 1.0, smoothstep(0.96, 0.995, da));
        sh_a *= trans_sh * mix(1.0, 0.04, clamp(under_luma * 22.0, 0.0, 1.0));
    }

    float aa = 0.7;
    float cov = 1.0 - smoothstep(-aa, aa, d_px);
    if (cov <= 0.001 && sh_a <= 0.002) discard;
    vec3 ds = (da > 1e-4) ? lin_to_srgb(s0_raw.rgb / da) : vec3(0.0);
    ds = clamp(ds + ign_dither(gl_FragCoord.xy) / 255.0, vec3(0.0), vec3(1.0));
    vec4 dst_premul = vec4(ds * da, da);
    vec4 under_premul = vec4(dst_premul.rgb * (1.0 - sh_a), clamp(sh_a + dst_premul.a * (1.0 - sh_a), 0.0, 1.0));
    if (cov <= 0.001) {
        o_color = under_premul;
        return;
    }

    // Curved glass bevel width (clamped to half the short axis so capsules bend smoothly without folding)
    float min_dim = min(g.rect.z, g.rect.w);
    float bevel = min(max(g.optics.z, 1.0), min_dim * 0.46);
    float u = clamp(-d_px / bevel, 0.0, 1.0); // 0 at outer rim, 1 in flat interior
    float inv_u = 1.0 - u;

    // Continuous convex squircle dome normal (steep optical bend along the curved bevel, flat plateau inside)
    float dome_slope = pow(inv_u, 1.65);
    vec3 N = normalize(vec3(n2d * dome_slope * 1.45, sqrt(max(0.12, 1.0 - min(0.88, dome_slope * dome_slope * 0.92)))));
    vec3 V = vec3(0.0, 0.0, 1.0);

    // Unified single-ray Liquid Glass optical lensing (ZERO double-vision ghosting):
    // 1) Strong inward curved-edge refraction bending background content around the rounded glass bevel
    // 2) Subtle convex magnification across the glass body pulling rays gently toward the local center
    float ior = max(g.shadow.w, 1.0);
    float ior_gain = clamp((ior - 1.0) / 0.48, 0.25, 1.6);
    float edge_bend = pow(inv_u, 1.85);
    vec2 refr_px = -n2d * (g.optics.w * 1.25 * ior_gain) * edge_bend;

    vec2 half_sz = max(g.rect.zw * 0.5, vec2(1.0));
    vec2 local_rel = (v_pos - (g.rect.xy + half_sz)) / half_sz; // -1..+1
    vec2 mag_px = -local_rel * min(half_sz * 0.075, vec2(6.5)) * (0.35 + 0.65 * u);
    vec2 base_off = (refr_px + mag_px) / pc.viewport;

    // Continuous single-ray clarity: crisp optical glass in the curved bevel lip,
    // transitioning smoothly into frosted crystal in the flat interior behind text/controls.
    float max_mip = mix(0.0, 2.0, clamp(g.look.z, 0.0, 1.0));
    float eff_mip = mix(0.06, max_mip * 0.88, smoothstep(0.16, 0.86, u));

    // Edge-localized prismatic RGB chromatic dispersion along the same unified refracted ray
    float disp = g.look.x * inv_u * inv_u;
    vec3 bg_lin;
    float bg_a;
    if (g.optics.w > 0.05 && disp > 0.002) {
        vec2 off_r = base_off * (1.0 + disp * 0.42);
        vec2 off_g = base_off;
        vec2 off_b = base_off * (1.0 - disp * 0.42);
        vec4 rg = sample_mip_rgba(uv0 + off_g, eff_mip);
        bg_a = clamp(rg.a, 0.0, 1.0);
        bg_lin.r = unpremul_lin(sample_mip_rgba(uv0 + off_r, eff_mip)).r;
        bg_lin.g = unpremul_lin(rg).g;
        bg_lin.b = unpremul_lin(sample_mip_rgba(uv0 + off_b, eff_mip)).b;
    } else if (g.optics.w > 0.05) {
        vec4 rg = sample_mip_rgba(uv0 + base_off, eff_mip);
        bg_a = clamp(rg.a, 0.0, 1.0);
        bg_lin = unpremul_lin(rg);
    } else {
        vec4 rg = sample_mip_rgba(uv0, eff_mip);
        bg_a = clamp(rg.a, 0.0, 1.0);
        bg_lin = unpremul_lin(rg);
    }

    // Keep refracted content visibly luminous in the optical bevel while protecting foreground text contrast inside
    float bg_luma = dot(bg_lin, vec3(0.2126, 0.7152, 0.0722));
    float bg_mx = max(bg_lin.r, max(bg_lin.g, bg_lin.b));
    float bg_mn = min(bg_lin.r, min(bg_lin.g, bg_lin.b));
    float bg_sat = (bg_mx - bg_mn) / max(bg_mx, 1e-4);
    float luma_k = mix(1.5, 4.0, smoothstep(0.12, 0.78, u));
    vec3 bg_comp = bg_lin / (1.0 + bg_luma * mix(luma_k, 1.15, smoothstep(0.25, 0.60, bg_sat)));
    bg_comp = apply_vibrancy_lin(bg_comp, g.look.y);

    // Clearer optical crystal along the curved bevel lip when bright content/aurora refracts through,
    // without letting dark backdrop regions carve a dark inner trough inside the rim.
    float tint_luma = dot(g.tint.rgb, vec3(0.2126, 0.7152, 0.0722));
    float comp_luma = dot(bg_comp, vec3(0.2126, 0.7152, 0.0722));
    float bright_bg = smoothstep(tint_luma * 0.90, tint_luma * 2.2 + 0.008, comp_luma);
    float bevel_tint_mul = mix(1.0, 0.56, bright_bg);
    float eff_tint_a = g.tint.a * mix(bevel_tint_mul, 1.0, smoothstep(0.06, 0.72, u));
    vec3 body_lin = mix(bg_comp, g.tint.rgb, eff_tint_a);

    // Monotonic Fresnel bevel + razor-thin 1px outer catchlight + subtle curved-bevel light guide
    float rim_band    = smoothstep(-0.7, 0.7, -d_px) - smoothstep(-0.7, 0.7, -(d_px + 1.0));
    float bevel_glow  = exp(min(d_px, 0.0) * 0.34) * 0.088;
    float inner_sheen = pow(inv_u, 2.0) * 0.014;

    vec2 L1 = normalize(vec2(-0.62, -0.78));
    vec2 L2 = normalize(vec2( 0.58,  0.81));
    float lobe_tl = pow(max(dot(n2d, L1), 0.0), 4.8);
    float lobe_br = pow(max(dot(n2d, L2), 0.0), 5.2) * 0.52;
    float lobe_tr = pow(max(dot(n2d, normalize(vec2( 0.65, -0.76))), 0.0), 6.0) * 0.22;
    float lobe_bl = pow(max(dot(n2d, normalize(vec2(-0.65,  0.76))), 0.0), 6.0) * 0.16;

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
    float fresnel = 0.025 + 0.975 * pow(1.0 - ndotv, 4.5);

    // One light: a broad wrap that fades along the long edge, plus a tight glint where the rim faces it
    float a1 = max(dot(n2d, L1), 0.0);
    float a2 = max(dot(n2d, L2), 0.0);
    float tx = clamp((v_pos.x - g.rect.x) / g.rect.z, 0.0, 1.0);
    float top_run = mix(1.0, 0.30, smoothstep(0.02, 0.70, tx));
    float bot_run = mix(0.30, 1.0, smoothstep(0.30, 0.98, tx));
    float rim_profile = 0.070
        + pow(a1, 2.4) * 0.34 * top_run + smoothstep(0.84, 0.99, a1) * 0.58
        + pow(a2, 2.8) * 0.30 * bot_run + smoothstep(0.84, 0.99, a2) * 0.32
        + 0.32 * spec_cursor;

    // Neutral rim that takes on the hue of coloured light just outside the glass (aurora -> bottom lip)
    vec3 probe = unpremul_lin(sample_mip_rgba(uv0 + n2d * 14.0 / pc.viewport, 1.5));
    float env_l = max(dot(probe, vec3(0.2126, 0.7152, 0.0722)), 1e-4);
    float env_k = clamp(14.0 * (env_l - 0.012), 0.0, 0.85);
    vec3 rim_col = mix(vec3(0.93, 0.89, 0.87), min(probe / env_l, vec3(3.6)) * 0.55, env_k);
    rim_profile *= 1.0 + 5.0 * env_k * env_l;
    vec3 caustic = rim_col * (
        rim_band * rim_profile +
        bevel_glow * (0.34 + 0.66 * (lobe_tl + lobe_br + lobe_tr * 0.6 + lobe_bl * 0.5) + 0.45 * spec_cursor) +
        inner_sheen * (0.70 + 0.30 * (lobe_tl + lobe_br)) +
        fresnel * (0.05 + 0.14 * (lobe_tl + lobe_br + lobe_tr * 0.5) + 0.12 * spec_cursor)
    ) * g.look.w;

    vec3 final_lin = body_lin + caustic;
    vec3 final_srgb = lin_to_srgb(final_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
    final_srgb = clamp(final_srgb, vec3(0.0), vec3(1.0));

    // Per-material translucency bias (header -0.06 lifts cleanly off canvas; dock +0.02 stays grounded)
    float is_opaque_win = smoothstep(0.96, 0.995, bg_a);
    float glass_a = mix(clamp(bg_a + g.shadow.z, 0.72, 0.93), 1.0, is_opaque_win);
    vec4 glass_premul = vec4(final_srgb * glass_a, glass_a);
    o_color = mix(under_premul, glass_premul, cov);
}
