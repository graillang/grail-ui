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

float srgb_to_lin_1(float c) {
    c = clamp(c, 0.0, 1.0);
    return (c <= 0.04045) ? (c / 12.92) : pow((c + 0.055) / 1.055, 2.4);
}

float lin_to_srgb_1(float c) {
    c = max(c, 0.0);
    float v = (c <= 0.0031308) ? (c * 12.92) : (1.055 * pow(c, 1.0 / 2.4) - 0.055);
    return clamp(v, 0.0, 1.0);
}

// Clearstem / CoreText SkMaskGamma (gamma = 1.8, contrast = 0.25) dual-polarity
// glyph coverage compensation. Maps both linear HDR scene targets (encode_srgb == 0)
// and UNORM sRGB swapchain targets (encode_srgb != 0) onto the same perceptual
// CoreText blending curve so text weight matches across Layer 0 and Layers 1-3.
float clearstem_glyph_cov(float cov, vec3 col_lin, uint encode_srgb) {
    if (cov <= 0.0) return 0.0;
    if (cov >= 1.0) return 1.0;
    float fg_lin = dot(max(col_lin, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722));
    float src = lin_to_srgb_1(fg_lin);
    float light_fg = smoothstep(0.36, 0.46, src);
    float dst = mix(0.94, 0.08, light_fg);
    float lin_src = pow(max(src, 1e-6), 1.8);
    float lin_dst = pow(max(dst, 1e-6), 1.8);
    float srca = cov + (1.0 - cov) * (0.25 * lin_dst) * cov;
    float srgb_out = pow(mix(lin_dst, lin_src, srca), 1.0 / 1.8);
    if (encode_srgb != 0u) {
        float diff = src - dst;
        return (abs(diff) > 0.05) ? clamp((srgb_out - dst) / diff, 0.0, 1.0) : srca;
    }
    float ls = srgb_to_lin_1(src);
    float ld = srgb_to_lin_1(dst);
    float lo = srgb_to_lin_1(srgb_out);
    float ldiff = ls - ld;
    return (abs(ldiff) > 0.02) ? clamp((lo - ld) / ldiff, 0.0, 1.0) : srca;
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

float sd_rbox(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + vec2(r);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

float sd_seg(vec2 p, vec2 a, vec2 b) {
    vec2 pa = p - a, ba = b - a;
    float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-6), 0.0, 1.0);
    return length(pa - ba * h);
}

float sd_tri(vec2 p, vec2 p0, vec2 p1, vec2 p2) {
    vec2 e0 = p1 - p0, e1 = p2 - p1, e2 = p0 - p2;
    vec2 v0 = p - p0, v1 = p - p1, v2 = p - p2;
    vec2 pq0 = v0 - e0 * clamp(dot(v0, e0) / dot(e0, e0), 0.0, 1.0);
    vec2 pq1 = v1 - e1 * clamp(dot(v1, e1) / dot(e1, e1), 0.0, 1.0);
    vec2 pq2 = v2 - e2 * clamp(dot(v2, e2) / dot(e2, e2), 0.0, 1.0);
    float s = sign(e0.x * e2.y - e0.y * e2.x);
    vec2 d = min(min(vec2(dot(pq0, pq0), s * (v0.x * e0.y - v0.y * e0.x)),
                     vec2(dot(pq1, pq1), s * (v1.x * e1.y - v1.y * e1.x))),
                     vec2(dot(pq2, pq2), s * (v2.x * e2.y - v2.y * e2.x)));
    return -sqrt(d.x) * sign(d.y);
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
            // Monochrome glyph coverage with optional TUI-style smooth cosine sweep:
            // pr.params.z = sweep_mode (0=none, 1=tool lift toward white, 2=status sunburst)
            // pr.params.x = sweep_center_x (physical px), pr.params.y = sweep_half_px (physical px)
            // pr.bot_col.rgb = sunburst mid color (linear), pr.brd_col.rgb = sunburst peak color (linear)
            vec3 col_lin = pr.top_col.rgb;
            if (pr.params.z > 0.5 && pr.params.y > 0.5) {
                float d = abs(v_pos.x - pr.params.x) / pr.params.y;
                float crest = (d < 1.0) ? (0.5 + 0.5 * cos(3.14159265 * d)) : 0.0;
                if (pr.params.z > 1.5) {
                    vec3 sb_base = lin_to_srgb(pr.top_col.rgb);
                    vec3 sb_mid  = lin_to_srgb(pr.bot_col.rgb);
                    vec3 sb_peak = lin_to_srgb(pr.brd_col.rgb);
                    vec3 sb = (crest <= 0.5)
                        ? mix(sb_base, sb_mid, crest * 2.0)
                        : mix(sb_mid, sb_peak, (crest - 0.5) * 2.0);
                    col_lin = srgb_to_lin(sb);
                } else if (crest > 0.001) {
                    vec3 srgb_base = lin_to_srgb(pr.top_col.rgb);
                    vec3 sb_orange = vec3(1.0, 0.62, 0.24);
                    vec3 sb_gold   = vec3(1.0, 0.82, 0.36);
                    vec3 target = (crest <= 0.5)
                        ? mix(srgb_base, sb_orange, crest * 1.45)
                        : mix(sb_orange, sb_gold, (crest - 0.5) * 1.65);
                    col_lin = srgb_to_lin(mix(srgb_base, target, smoothstep(0.0, 0.25, crest)));
                }
            }
            float cov = clearstem_glyph_cov(tex.a, col_lin, pc.encode_srgb);
            float a = cov * pr.top_col.a;
            vec3 rgb = (pc.encode_srgb != 0u) ? lin_to_srgb(col_lin) : col_lin;
            o_color = vec4(rgb * a, a);
        }
        return;
    }

    if (kind == 2) {
        // Calm architectural elliptical aurora mode glow (linear HDR, zero white laser clip!)
        vec2 local = (v_pos - pr.rect.xy) / max(pr.rect.zw, vec2(1.0));
        float from_bottom = clamp(1.0 - local.y, 0.0, 1.0);
        float hfrac = max(pr.extra.x, 0.001);
        float focus_x = pr.extra.z;
        float intensity = pr.extra.w;

        // Elliptical aurora tightly focused under composer dock; corners return cleanly to #120f10
        float dx = local.x - focus_x;
        float h_focus = exp(-dx * dx * 1.6);
        float h_env = h_focus * smoothstep(0.50, 0.30, abs(dx));
        vec3 col_lin = mix(pr.bot_col.rgb, pr.top_col.rgb, clamp(0.30 + 0.70 * h_focus, 0.0, 1.0));

        // Smooth exponential vertical rise respecting hfrac (no muddy wall-to-wall wash)
        float t = clamp(from_bottom / hfrac, 0.0, 1.0);
        float aurora = pow(1.0 - t, 3.0) * h_env * intensity * 0.130;
        float pool = exp(-from_bottom / max(hfrac * 0.36, 0.01)) * h_env * intensity * 0.100;
        float core = exp(-((pr.rect.y + pr.rect.w) - v_pos.y) / 7.0) * pow(h_focus, 1.5) * smoothstep(0.50, 0.30, abs(dx)) * intensity * 0.62;

        vec3 lit_lin = col_lin * (aurora + pool) + (pr.top_col.rgb * 1.05 + vec3(0.030, 0.022, 0.016)) * core;
        // Premultiplied blend: additive light, except the hot core also covers the wallpaper so orange stays orange
        o_color = vec4(max(lit_lin, vec3(0.0)), clamp(core * 0.55, 0.0, 0.9));
        return;
    }

    if (kind == 3) {
        // Native anti-aliased sweeping comet-ring spinner (Apple Liquid Glass style)
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        vec2 p = v_pos - center;
        float r = max(pr.params.x, 2.0);
        float half_w = max(pr.params.z * 0.5, 0.55);
        float phase = pr.extra.x;
        float aa = 0.72;

        float dist = length(p);
        float d_ring = abs(dist - r) - half_w;
        float ring_cov = 1.0 - smoothstep(-aa, aa, d_ring);

        // Angle clockwise in screen coords (y down): 0 at top (-y), increasing clockwise
        float ang = atan(p.x, -p.y);
        float rel = mod(phase - ang, 6.28318530718); // 0 at leading tip, increases backward along tail
        float arc_len = 4.35; // ~250 deg graceful comet tail
        float in_arc = 1.0 - smoothstep(arc_len - 0.12, arc_len, rel);
        float tail = pow(clamp(1.0 - rel / arc_len, 0.0, 1.0), 1.55) * in_arc;

        // Crisp rounded circular endcap at the leading tip of the comet
        vec2 head_dir = vec2(sin(phase), -cos(phase));
        float d_cap = length(p - head_dir * r) - half_w;
        float cap_cov = 1.0 - smoothstep(-aa, aa, d_cap);

        // Subtle frosted circular glass track + luminous tapered comet arc
        float track_a = ring_cov * 0.15;
        float comet_a = max(ring_cov * tail, cap_cov);
        float a = clamp(max(track_a, comet_a), 0.0, 1.0) * pr.top_col.a;
        if (a <= 0.001) discard;

        // Gentle specular lift at the leading tip so it catches light like Liquid Glass
        float head_lift = clamp(cap_cov * 0.55 + pow(clamp(1.0 - rel / 1.1, 0.0, 1.0), 2.5) * 0.35, 0.0, 1.0);
        vec3 col_lin = pr.top_col.rgb * (1.0 + 0.24 * head_lift) + vec3(0.055) * head_lift;

        if (pc.encode_srgb != 0u) {
            vec3 s = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(s, vec3(0.0), vec3(1.0)) * a, a);
        } else {
            o_color = vec4(col_lin * a, a);
        }
        return;
    }

    if (kind == 4) {
        // Crisp anti-aliased SDF paper airplane icon (SF Symbols paperplane.fill aesthetic)
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        float sz = max(pr.params.x, 4.0);
        // Normalized coords in [-1, 1] (y down)
        vec2 p = (v_pos - center) / sz;
        // Sleek upward-right dart: nose (0.86, -0.78), left wing (-0.86, -0.10), notch (-0.06, 0.14), bottom wing (0.14, 0.88)
        vec2 nose = vec2(0.84, -0.78);
        vec2 lwing = vec2(-0.86, -0.10);
        vec2 rwing = vec2(0.14, 0.86);
        vec2 notch = vec2(-0.08, 0.12);
        // Two smooth triangles forming the notched paper-airplane silhouette
        float d1 = sd_tri(p, nose, lwing, notch);
        float d2 = sd_tri(p, nose, notch, rwing);
        float d_body = min(d1, d2) - 0.035; // gentle corner rounding
        // Subtle interior crease cut from notch toward nose
        float d_crease = sd_seg(p, notch, mix(notch, nose, 0.62)) - 0.055;
        float d = max(d_body, -d_crease);
        float aa = 0.72 / sz;
        float cov = 1.0 - smoothstep(-aa, aa, d);
        float a = cov * pr.top_col.a;
        if (a <= 0.001) discard;
        vec3 col_lin = pr.top_col.rgb;
        if (pc.encode_srgb != 0u) {
            vec3 s = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(s, vec3(0.0), vec3(1.0)) * a, a);
        } else {
            o_color = vec4(col_lin * a, a);
        }
        return;
    }

    if (kind == 5) {
        // Crisp minimal outline microphone icon (slender capsule + open U-cradle with clear air gap + stem & whisper foot)
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        float sz = max(pr.params.x, 4.0);
        float stroke = max(pr.params.z, 1.0) / sz;
        vec2 p = (v_pos - center) / sz;
        // 1. Slender balanced capsule: top at -0.78, bottom at +0.10, width 0.40
        float d_cap_fill = sd_seg(p, vec2(0.0, -0.58), vec2(0.0, -0.10)) - 0.20;
        float filled = pr.extra.x; // >0.5 fills capsule (recording state)
        float d_cap = (filled > 0.5) ? d_cap_fill : (abs(d_cap_fill) - stroke * 0.5);
        // 2. Open U-shaped cradle with short vertical side arms (y in [-0.14, -0.06]) curving into r=0.49 arc (bottom at +0.43)
        vec2 q = vec2(abs(p.x), p.y + 0.06);
        float d_arc = (q.y >= 0.0)
            ? (abs(length(q) - 0.49) - stroke * 0.5)
            : (sd_seg(q, vec2(0.49, 0.0), vec2(0.49, -0.08)) - stroke * 0.5);
        // 3. Clean vertical stem (0.43 -> 0.76) + delicate minimal base foot (-0.23 -> +0.23)
        float d_stem = sd_seg(p, vec2(0.0, 0.43), vec2(0.0, 0.76)) - stroke * 0.5;
        float d_foot = sd_seg(p, vec2(-0.23, 0.76), vec2(0.23, 0.76)) - stroke * 0.5;
        float d = min(min(d_cap, d_arc), min(d_stem, d_foot));
        float aa = 0.62 / sz;
        float cov = 1.0 - smoothstep(-aa, aa, d);
        float a = cov * pr.top_col.a;
        if (a <= 0.001) discard;
        vec3 col_lin = pr.top_col.rgb;
        if (pc.encode_srgb != 0u) {
            vec3 s = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(s, vec3(0.0), vec3(1.0)) * a, a);
        } else {
            o_color = vec4(col_lin * a, a);
        }
        return;
    }

    if (kind == 6) {
        // Minimal SF-Symbol-style tilted paperclip outline icon
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        float sz = max(pr.params.x, 4.0);
        float stroke = max(pr.params.z, 1.0) / sz;
        // Rotate 45 deg clockwise into local paperclip frame (vertical tall loop)
        vec2 raw = (v_pos - center) / sz;
        float c45 = 0.70710678;
        vec2 p = vec2(raw.x * c45 + raw.y * c45, -raw.x * c45 + raw.y * c45);
        // Classic nested paperclip: outer U-loop + inner U-loop + top curve
        // Right outer leg: x = +0.34, y in [-0.52, +0.46]
        float d1 = sd_seg(p, vec2(0.34, -0.52), vec2(0.34, 0.44));
        // Bottom big semicircle centered at (0.0, 0.44), r = 0.34 (y >= 0.44)
        vec2 pb = p - vec2(0.0, 0.44);
        float d2 = (pb.y >= 0.0) ? abs(length(pb) - 0.34) : min(length(pb - vec2(0.34, 0.0)), length(pb - vec2(-0.34, 0.0)));
        // Left outer leg: x = -0.34, y in [-0.56, +0.44]
        float d3 = sd_seg(p, vec2(-0.34, -0.54), vec2(-0.34, 0.44));
        // Top semicircle centered at (-0.11, -0.54), r = 0.23 (y <= -0.54)
        vec2 pt = p - vec2(-0.11, -0.54);
        float d4 = (pt.y <= 0.0) ? abs(length(pt) - 0.23) : min(length(pt - vec2(-0.23, 0.0)), length(pt - vec2(0.23, 0.0)));
        // Inner right leg: x = +0.12, y in [-0.54, +0.34]
        float d5 = sd_seg(p, vec2(0.12, -0.54), vec2(0.12, 0.34));
        // Inner bottom tight semicircle centered at (0.0, 0.34), r = 0.12 (y >= 0.34)
        vec2 pi = p - vec2(0.0, 0.34);
        float d6 = (pi.y >= 0.0) ? abs(length(pi) - 0.12) : min(length(pi - vec2(0.12, 0.0)), length(pi - vec2(-0.12, 0.0)));
        // Inner left short leg: x = -0.12, y in [-0.30, +0.34]
        float d7 = sd_seg(p, vec2(-0.12, -0.30), vec2(-0.12, 0.34));
        float d = min(min(min(d1, d2), min(d3, d4)), min(min(d5, d6), d7)) - stroke * 0.5;
        float aa = 0.72 / sz;
        float cov = 1.0 - smoothstep(-aa, aa, d);
        float a = cov * pr.top_col.a;
        if (a <= 0.001) discard;
        vec3 col_lin = pr.top_col.rgb;
        if (pc.encode_srgb != 0u) {
            vec3 s = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(s, vec3(0.0), vec3(1.0)) * a, a);
        } else {
            o_color = vec4(col_lin * a, a);
        }
        return;
    }

    if (kind == 7) {
        // Minimal anti-aliased SDF disclosure chevron (0 rad = down v, +pi/2 rad = CCW 90 deg right >)
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        float sz = max(pr.params.x, 3.0);
        float stroke = max(pr.params.z, 1.0) / sz;
        vec2 p = (v_pos - center) / sz;
        float ang = pr.extra.x;
        float c = cos(ang);
        float s = sin(ang);
        vec2 q = vec2(p.x * c - p.y * s, p.x * s + p.y * c);
        float d1 = sd_seg(q, vec2(-0.62, -0.28), vec2(0.0, 0.34));
        float d2 = sd_seg(q, vec2(0.0, 0.34), vec2(0.62, -0.28));
        float d = min(d1, d2) - stroke * 0.5;
        float aa = 0.72 / sz;
        float cov = 1.0 - smoothstep(-aa, aa, d);
        float a = cov * pr.top_col.a;
        if (a <= 0.001) discard;
        vec3 col_lin = pr.top_col.rgb;
        if (pc.encode_srgb != 0u) {
            vec3 sr = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(sr, vec3(0.0), vec3(1.0)) * a, a);
        } else {
            o_color = vec4(col_lin * a, a);
        }
        return;
    }

    if (kind == 8) {
        // Minimal Lucide / macOS 6-tooth outline settings gear (wide clean rounded teeth + open hub ring)
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        float sz = max(pr.params.x, 4.0);
        float stroke = max(pr.params.z, 1.0) / sz;
        vec2 p = (v_pos - center) / sz;
        float r = length(p);
        // Rotate by pi/2 so teeth sit symmetrically at 12, 2, 4, 6, 8, 10 o'clock
        float ang = atan(p.y, p.x) + 1.57079633;
        float sector = 1.04719755; // pi / 3 (6-fold symmetry)
        float half_s = 0.52359878; // pi / 6
        float a = mod(ang + half_s, sector) - half_s;
        vec2 q = r * vec2(cos(a), abs(sin(a)));
        // Smooth circular core (r = 0.62) + wide gently-tapered rounded tooth (tip at 0.91)
        float d_body = r - 0.62;
        vec2 tb = q - vec2(0.75, 0.0);
        float tooth_w = mix(0.165, 0.115, clamp((q.x - 0.58) / 0.33, 0.0, 1.0));
        vec2 td = abs(tb) - vec2(0.105, tooth_w);
        float d_tooth = length(max(td, 0.0)) + min(max(td.x, td.y), 0.0) - 0.055;
        // Soft fillet where each tooth meets the circular valley
        float k_sm = 0.095;
        float h_sm = max(k_sm - abs(d_body - d_tooth), 0.0) / k_sm;
        float d_gear = min(d_body, d_tooth) - h_sm * h_sm * k_sm * 0.25;
        // Crisp single-line outline perimeter + clear center hub ring
        float d_outer = abs(d_gear) - stroke * 0.5;
        float d_inner = abs(r - 0.27) - stroke * 0.5;
        float d = min(d_outer, d_inner);
        float aa = 0.62 / sz;
        float cov = 1.0 - smoothstep(-aa, aa, d);
        float a_out = cov * pr.top_col.a;
        if (a_out <= 0.001) discard;
        vec3 col_lin = pr.top_col.rgb;
        if (pc.encode_srgb != 0u) {
            vec3 sr = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(sr, vec3(0.0), vec3(1.0)) * a_out, a_out);
        } else {
            o_color = vec4(col_lin * a_out, a_out);
        }
        return;
    }

    if (kind == 9) {
        // Crisp SF-Symbol-style rounded Play triangle (optically centered right-pointing)
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        float sz = max(pr.params.x, 4.0);
        vec2 p = (v_pos - center) / sz;
        // Triangle vertices with optical rightward balance
        vec2 v0 = vec2(-0.46, -0.58);
        vec2 v1 = vec2(-0.46,  0.58);
        vec2 v2 = vec2( 0.62,  0.00);
        vec2 e0 = v1 - v0, e1 = v2 - v1, e2 = v0 - v2;
        vec2 p0 = p - v0, p1 = p - v1, p2 = p - v2;
        vec2 pq0 = p0 - e0 * clamp(dot(p0, e0) / dot(e0, e0), 0.0, 1.0);
        vec2 pq1 = p1 - e1 * clamp(dot(p1, e1) / dot(e1, e1), 0.0, 1.0);
        vec2 pq2 = p2 - e2 * clamp(dot(p2, e2) / dot(e2, e2), 0.0, 1.0);
        float sgn = sign(e0.x * e2.y - e0.y * e2.x);
        vec2 dd = min(min(
            vec2(dot(pq0, pq0), sgn * (p0.x * e0.y - p0.y * e0.x)),
            vec2(dot(pq1, pq1), sgn * (p1.x * e1.y - p1.y * e1.x))),
            vec2(dot(pq2, pq2), sgn * (p2.x * e2.y - p2.y * e2.x)));
        float d = -sqrt(dd.x) * sign(dd.y) - 0.14;
        float aa = 0.72 / sz;
        float cov = 1.0 - smoothstep(-aa, aa, d);
        float a_out = cov * pr.top_col.a;
        if (a_out <= 0.001) discard;
        vec3 col_lin = pr.top_col.rgb;
        if (pc.encode_srgb != 0u) {
            vec3 sr = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(sr, vec3(0.0), vec3(1.0)) * a_out, a_out);
        } else {
            o_color = vec4(col_lin * a_out, a_out);
        }
        return;
    }

    if (kind == 10) {
        // Crisp SF-Symbol-style rounded Pause bars (two balanced vertical capsules)
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        float sz = max(pr.params.x, 4.0);
        vec2 p = (v_pos - center) / sz;
        vec2 q = vec2(abs(p.x) - 0.32, p.y);
        vec2 bd = abs(q) - vec2(0.065, 0.44);
        float d = length(max(bd, 0.0)) + min(max(bd.x, bd.y), 0.0) - 0.105;
        float aa = 0.72 / sz;
        float cov = 1.0 - smoothstep(-aa, aa, d);
        float a_out = cov * pr.top_col.a;
        if (a_out <= 0.001) discard;
        vec3 col_lin = pr.top_col.rgb;
        if (pc.encode_srgb != 0u) {
            vec3 sr = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(sr, vec3(0.0), vec3(1.0)) * a_out, a_out);
        } else {
            o_color = vec4(col_lin * a_out, a_out);
        }
        return;
    }

    if (kind == 11) {
        // Crisp SF-Symbol-style Hourglass icon (waiting state)
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        float sz = max(pr.params.x, 4.0);
        float hw = max(pr.params.z, 1.0) / sz * 0.5;
        vec2 p = (v_pos - center) / sz;
        vec2 q = vec2(abs(p.x), abs(p.y));
        float d_cap   = sd_seg(q, vec2(0.0, 0.80), vec2(0.56, 0.80));
        float d_wall  = sd_seg(q, vec2(0.42, 0.80), vec2(0.42, 0.50));
        float d_neck  = sd_seg(q, vec2(0.42, 0.50), vec2(0.05, 0.03));
        float d_waist = sd_seg(q, vec2(0.05, 0.03), vec2(0.05, 0.0));
        float d_frame = min(min(d_cap, d_wall), min(d_neck, d_waist)) - hw;
        float d_sand  = sd_tri(p, vec2(0.0, 0.24), vec2(-0.32, 0.74), vec2(0.32, 0.74));
        float aa = 0.72 / sz;
        float frame_cov = 1.0 - smoothstep(-aa, aa, d_frame);
        float sand_cov  = (1.0 - smoothstep(-aa, aa, d_sand)) * 0.62;
        float cov = max(frame_cov, sand_cov);
        float a_out = cov * pr.top_col.a;
        if (a_out <= 0.001) discard;
        vec3 col_lin = pr.top_col.rgb;
        if (pc.encode_srgb != 0u) {
            vec3 sr = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(sr, vec3(0.0), vec3(1.0)) * a_out, a_out);
        } else {
            o_color = vec4(col_lin * a_out, a_out);
        }
        return;
    }

    if (kind == 12) {
        // Crisp SF-Symbol-style Eye icon (watchers indicator)
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        float sz = max(pr.params.x, 4.0);
        float hw = max(pr.params.z, 1.0) / sz * 0.5;
        vec2 p = (v_pos - center) / sz;
        vec2 q = abs(p);
        float r = 1.00;
        float d = 0.46;
        float b = sqrt(r * r - d * d);
        float d_vesica = ((q.x - b) * d > q.y * b)
            ? length(q - vec2(b, 0.0))
            : length(q - vec2(0.0, -d)) - r;
        float d_lids = abs(d_vesica) - hw;
        float d_pupil = length(p) - 0.25;
        float aa = 0.72 / sz;
        float lid_cov = 1.0 - smoothstep(-aa, aa, d_lids);
        float pupil_cov = 1.0 - smoothstep(-aa, aa, d_pupil);
        float cov = max(lid_cov, pupil_cov);
        float a_out = cov * pr.top_col.a;
        if (a_out <= 0.001) discard;
        vec3 col_lin = pr.top_col.rgb;
        if (pc.encode_srgb != 0u) {
            vec3 sr = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(sr, vec3(0.0), vec3(1.0)) * a_out, a_out);
        } else {
            o_color = vec4(col_lin * a_out, a_out);
        }
        return;
    }

    if (kind == 13 || kind == 14) {
        // Crisp Lucide / SF-Symbol-style Archive (13) and Unarchive/Restore (14) SDF icons
        vec2 center = pr.rect.xy + pr.rect.zw * 0.5;
        float sz = max(pr.params.x, 4.0);
        float hw = max(pr.params.z, 1.0) / sz * 0.5;
        vec2 p = (v_pos - center) / sz;
        vec2 q = vec2(abs(p.x), p.y);

        // Sleek overhanging rounded lid: y in [-0.76, -0.34], x in [-0.86, 0.86]
        float d_lid = abs(sd_rbox(p - vec2(0.0, -0.55), vec2(0.86, 0.21), 0.13));

        // Box side walls + smooth rounded bottom corners (center (±0.52, 0.54), r = 0.18)
        float d_wall = sd_seg(q, vec2(0.70, -0.34), vec2(0.70, 0.54));
        float d_arc = (q.x >= 0.52 && q.y >= 0.54)
            ? abs(length(q - vec2(0.52, 0.54)) - 0.18)
            : min(length(q - vec2(0.70, 0.54)), length(q - vec2(0.52, 0.72)));

        float d_shape;
        if (kind == 13) {
            // Archive: closed bottom + crisp centered recessed drawer handle
            float d_bot = sd_seg(q, vec2(0.0, 0.72), vec2(0.52, 0.72));
            float d_slot = sd_seg(q, vec2(0.0, 0.15), vec2(0.24, 0.15));
            d_shape = min(min(d_lid, d_wall), min(min(d_arc, d_bot), d_slot)) - hw;
        } else {
            // Unarchive (Restore): wide open bottom gateway + airy upward restore arrow
            float d_bot = sd_seg(q, vec2(0.45, 0.72), vec2(0.52, 0.72));
            float d_stem = sd_seg(p, vec2(0.0, 0.84), vec2(0.0, 0.02));
            float d_head = sd_seg(q, vec2(0.0, 0.02), vec2(0.28, 0.30));
            d_shape = min(min(d_lid, d_wall), min(min(d_arc, d_bot), min(d_stem, d_head))) - hw;
        }

        float aa = 0.72 / sz;
        float cov = 1.0 - smoothstep(-aa, aa, d_shape);
        float a_out = cov * pr.top_col.a;
        if (a_out <= 0.001) discard;
        vec3 col_lin = pr.top_col.rgb;
        if (pc.encode_srgb != 0u) {
            vec3 sr = lin_to_srgb(col_lin) + ign_dither(gl_FragCoord.xy) / 255.0;
            o_color = vec4(clamp(sr, vec3(0.0), vec3(1.0)) * a_out, a_out);
        } else {
            o_color = vec4(col_lin * a_out, a_out);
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
        float ba = pr.brd_col.a * rim_w * mix(1.0, 0.22, ty);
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
