/* grail_ui_vk.c - Apple Liquid Glass GPU renderer over the frozen grail/graphics RHI subset. */
#define _POSIX_C_SOURCE 200809L
#include "grail_ui_vk.h"
#include "grail_ui_shaders_gen.h"

#include "grail/grail_abi.h"
#include "grail/grail_bindless.h"
#include "grail/grail_rhi.h"
#include "grail/grail_shader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#if defined(__linux__)
#include <dirent.h>
#include <sys/types.h>
#include <sys/sysmacros.h>
#endif

#define GUI_MAX_PRIMS   32768u
#define GUI_MAX_GLASS   256u
#define GUI_MAX_DAMAGE  32u
#define GUI_MAX_TEX     2048u
#define GUI_ATLAS_PAGES 12u
#define GUI_ATLAS_RESERVE 2u
#define GUI_ATLAS_W     4096u
#define GUI_ATLAS_H     256u
#define GUI_FRAMES      2u

typedef struct gpu_prim {
    float rect[4];
    float clip[4];
    float uv[4];
    float top_col[4];
    float bot_col[4];
    float brd_col[4];
    float params[4];
    float extra[4];
} gpu_prim;

typedef struct gpu_glass {
    float rect[4];
    float clip[4];
    float tint[4];
    float optics[4];
    float look[4];
    float shadow[4];
    float light[4];
} gpu_glass;

typedef struct tex_slot {
    gr_handle tex;
    gr_handle view;
    uint32_t bindless;
    uint32_t w, h;
    int live;
} tex_slot;

typedef struct atlas_page {
    uint32_t tex_id;
    uint8_t *cpu;
    uint32_t pen_x;
    uint32_t pen_y;
    uint32_t shelf_h;
    uint32_t gen;
    uint64_t used_frame;
    int dirty;
    uint32_t dirty_y0;
    uint32_t dirty_y1;
} atlas_page;

struct gui_vk {
    float ox, oy;            /* gui_vk_set_origin */
    gr_handle device;
    gr_handle queue;
    gr_handle swapchain;
    gr_handle cmd_pool;
    gr_handle cmd[GUI_FRAMES];
    gr_handle frame_fence;
    uint32_t frame_slot;
    gr_format swap_format;
    uint32_t width, height;
    int headless;
    char device_name[128];

    /* Offscreen targets: linear HDR scene (RGBA16F) + 5-level Dual-Kawase pyramid + intermediate smooth fine/mid octaves */
    gr_handle scene_tex, scene_view;
    uint32_t scene_slot;
    gr_handle blur_tex[5], blur_view[5];
    uint32_t blur_slot[5];
    uint32_t blur_w[5], blur_h[5];
    gr_handle blur_fine_tex, blur_fine_view;
    uint32_t blur_fine_slot;
    gr_handle blur_mid_tex, blur_mid_view;
    uint32_t blur_mid_slot;
    gr_handle out_tex, out_view; /* headless only */
    int targets_initialized;

    /* Pipelines */
    gr_handle pipe_quad_scene;
    gr_handle pipe_quad_swap;
    gr_handle pipe_kawase_down;
    gr_handle pipe_kawase_up;
    gr_handle pipe_blit_swap;
    gr_handle pipe_glass_swap;

    /* Double-buffered persistent mapped storage buffers so CPU frame prep overlaps GPU execution */
    gr_handle base_buf[GUI_FRAMES], over_buf[GUI_FRAMES], glass_buf[GUI_FRAMES];
    gpu_prim *base_ptr[GUI_FRAMES];
    gpu_prim *over_ptr[GUI_FRAMES];
    gpu_glass *glass_ptr[GUI_FRAMES];
    uint32_t base_slot[GUI_FRAMES], over_slot[GUI_FRAMES], glass_slot[GUI_FRAMES];

    uint32_t base_count, over_count, glass_count;
    float clear[4];
    float clear_srgb[4];
    gr_damage_rect damage[GUI_MAX_DAMAGE];
    uint32_t damage_count;
    uint64_t last_submit;
    uint64_t waited_submit;
    uint64_t frame_id;

    tex_slot textures[GUI_MAX_TEX];
    atlas_page atlas[GUI_ATLAS_PAGES];
    uint32_t atlas_cur;
};

static gr_str s_str(const char *s)
{
    gr_str out;
    out.data = s;
    out.len = s ? strlen(s) : 0;
    return out;
}

static float srgb_ch_to_lin(float c)
{
    return (c <= 0.04045f) ? (c / 12.92f) : powf((c + 0.055f) / 1.055f, 2.4f);
}

static void rgb_to_f(uint32_t rgb, float out[3])
{
    out[0] = srgb_ch_to_lin((float)((rgb >> 16) & 255u) / 255.0f);
    out[1] = srgb_ch_to_lin((float)((rgb >> 8) & 255u) / 255.0f);
    out[2] = srgb_ch_to_lin((float)(rgb & 255u) / 255.0f);
}

/* Pre-instance Vulkan ICD narrowing matching Linux DRM dev_t (from linux-dmabuf-v1). */
void gui_vk_select_icd_for_drm(uint64_t drm_dev)
{
#if !defined(__linux__)
    (void)drm_dev;
    return;
#else
    unsigned int maj, min_num;
    char sys_path[128], buf[64];
    FILE *f;
    unsigned int vendor = 0;
    const char *needle = NULL;
    DIR *dir;
    struct dirent *ent;
    char chosen[512] = {0};

    if (drm_dev == 0 || getenv("VK_DRIVER_FILES") || getenv("VK_ICD_FILENAMES"))
        return;

    maj = major((dev_t)drm_dev);
    min_num = minor((dev_t)drm_dev);
    snprintf(sys_path, sizeof(sys_path), "/sys/dev/char/%u:%u/device/vendor", maj, min_num);
    f = fopen(sys_path, "r");
    if (!f)
        return;
    if (fgets(buf, sizeof(buf), f))
        sscanf(buf, "%x", &vendor);
    fclose(f);

    if (vendor == 0x8086u) needle = "intel_icd";
    else if (vendor == 0x10deu) needle = "nvidia_icd";
    else if (vendor == 0x1002u) needle = "radeon_icd";
    else return;

    dir = opendir("/usr/share/vulkan/icd.d");
    if (!dir)
        return;
    while ((ent = readdir(dir)) != NULL) {
        if (strstr(ent->d_name, needle) && strstr(ent->d_name, ".json")) {
            /* Prefer x86_64 on 64-bit hosts if multiple exist. */
            if (chosen[0] == '\0' || strstr(ent->d_name, "x86_64"))
                snprintf(chosen, sizeof(chosen), "/usr/share/vulkan/icd.d/%s", ent->d_name);
        }
    }
    closedir(dir);
    if (chosen[0] != '\0')
        setenv("VK_DRIVER_FILES", chosen, 0);
#endif
}

static gr_handle create_shader_blob(gr_handle dev, const unsigned char *spv, size_t spv_len,
                                    const unsigned char *refl, size_t refl_len, const char *name)
{
    gr_shader_desc sd;
    gr_handle sh = GR_NULL_HANDLE;
    memset(&sd, 0, sizeof(sd));
    sd.head.size = sizeof(sd);
    sd.reflection_blob.data = refl;
    sd.reflection_blob.len = refl_len;
    sd.spirv.data = spv;
    sd.spirv.len = spv_len;
    sd.name = s_str(name);
    if (gr_shader_create(dev, &sd, &sh) != GR_OK)
        return GR_NULL_HANDLE;
    return sh;
}

static gr_handle create_gfx_pipe(gr_handle dev, gr_handle vs, gr_handle fs,
                                 gr_format fmt, gr_blend_mode blend_mode, const char *name)
{
    gr_pipeline_desc pd;
    gr_handle pipe = GR_NULL_HANDLE;
    memset(&pd, 0, sizeof(pd));
    pd.head.size = sizeof(pd);
    pd.name = s_str(name);
    pd.shaders[GR_SHADER_STAGE_VERTEX] = vs;
    pd.shaders[GR_SHADER_STAGE_FRAGMENT] = fs;
    pd.color_formats = &fmt;
    pd.color_count = 1;
    pd.blend = &blend_mode;
    pd.topology = GR_TOPOLOGY_TRIANGLE_LIST;
    pd.cull = GR_CULL_NONE;
    pd.front_face_ccw = 1;
    pd.samples = GR_SAMPLES_1;
    if (gr_pipeline_create(dev, &pd, &pipe) != GR_OK)
        return GR_NULL_HANDLE;
    return pipe;
}

static int create_rt(gui_vk *r, uint32_t w, uint32_t h, gr_format fmt, uint32_t extra_usage,
                     const char *name, gr_handle *out_tex, gr_handle *out_view, uint32_t *out_slot)
{
    gr_texture_desc td;
    gr_texture_view_desc vd;
    if (w < 1u) w = 1u;
    if (h < 1u) h = 1u;
    memset(&td, 0, sizeof(td));
    td.head.size = sizeof(td);
    td.type = GR_TEXTURE_2D;
    td.format = fmt;
    td.width = w;
    td.height = h;
    td.depth = 1;
    td.mip_levels = 1;
    td.array_layers = 1;
    td.samples = GR_SAMPLES_1;
    td.usage = GR_TEXTURE_USAGE_COLOR_ATTACHMENT | GR_TEXTURE_USAGE_SAMPLED | extra_usage;
    td.name = s_str(name);
    if (gr_texture_create(r->device, &td, out_tex) != GR_OK)
        return -1;

    memset(&vd, 0, sizeof(vd));
    vd.head.size = sizeof(vd);
    vd.texture = *out_tex;
    vd.type = GR_VIEW_2D;
    vd.format = fmt;
    vd.mip_count = 1;
    vd.layer_count = 1;
    vd.name = s_str(name);
    if (gr_texture_view_create(r->device, &vd, out_view) != GR_OK)
        return -1;
    if (out_slot) {
        *out_slot = gr_texture_view_bindless_sampled(*out_view);
        if (*out_slot == GR_BINDLESS_INDEX_NONE)
            return -1;
    }
    return 0;
}

static void retire_targets(gui_vk *r)
{
    uint64_t after = r->last_submit;
    int i;
    if (r->scene_view) { gr_device_retire(r->device, r->scene_view, after); r->scene_view = 0; }
    if (r->scene_tex)  { gr_device_retire(r->device, r->scene_tex, after);  r->scene_tex = 0; }
    for (i = 0; i < 5; ++i) {
        if (r->blur_view[i]) { gr_device_retire(r->device, r->blur_view[i], after); r->blur_view[i] = 0; }
        if (r->blur_tex[i])  { gr_device_retire(r->device, r->blur_tex[i], after);  r->blur_tex[i] = 0; }
    }
    if (r->blur_fine_view) { gr_device_retire(r->device, r->blur_fine_view, after); r->blur_fine_view = 0; }
    if (r->blur_fine_tex)  { gr_device_retire(r->device, r->blur_fine_tex, after);  r->blur_fine_tex = 0; }
    if (r->blur_mid_view)  { gr_device_retire(r->device, r->blur_mid_view, after);  r->blur_mid_view = 0; }
    if (r->blur_mid_tex)   { gr_device_retire(r->device, r->blur_mid_tex, after);   r->blur_mid_tex = 0; }
    if (r->out_view) { gr_device_retire(r->device, r->out_view, after); r->out_view = 0; }
    if (r->out_tex)  { gr_device_retire(r->device, r->out_tex, after);  r->out_tex = 0; }
    r->targets_initialized = 0;
}

static int rebuild_targets(gui_vk *r, uint32_t w, uint32_t h)
{
    uint32_t bw, bh;
    int i;
    gr_device_wait_idle(r->device);
    retire_targets(r);
    gr_device_collect(r->device);

    if (w < 1u) w = 1u;
    if (h < 1u) h = 1u;
    r->width = w;
    r->height = h;

    if (create_rt(r, w, h, GR_FORMAT_R16G16B16A16_FLOAT, 0, "ui_scene_hdr",
                  &r->scene_tex, &r->scene_view, &r->scene_slot) != 0)
        return -1;

    bw = (w + 1u) / 2u;
    bh = (h + 1u) / 2u;
    if (bw < 1u) bw = 1u;
    if (bh < 1u) bh = 1u;
    for (i = 0; i < 5; ++i) {
        static const char *names[5] = { "blur_half", "blur_quarter", "blur_eighth", "blur_sixteenth", "blur_thirtysecond" };
        if (bw < 1u) bw = 1u;
        if (bh < 1u) bh = 1u;
        r->blur_w[i] = bw;
        r->blur_h[i] = bh;
        if (create_rt(r, bw, bh, GR_FORMAT_R16G16B16A16_FLOAT, 0, names[i],
                      &r->blur_tex[i], &r->blur_view[i], &r->blur_slot[i]) != 0)
            return -1;
        bw = (bw + 1u) / 2u;
        bh = (bh + 1u) / 2u;
    }
    if (create_rt(r, r->blur_w[0], r->blur_h[0], GR_FORMAT_R16G16B16A16_FLOAT, 0, "blur_fine",
                  &r->blur_fine_tex, &r->blur_fine_view, &r->blur_fine_slot) != 0)
        return -1;
    if (create_rt(r, r->blur_w[1], r->blur_h[1], GR_FORMAT_R16G16B16A16_FLOAT, 0, "blur_mid",
                  &r->blur_mid_tex, &r->blur_mid_view, &r->blur_mid_slot) != 0)
        return -1;

    if (r->headless) {
        if (create_rt(r, w, h, GR_FORMAT_R8G8B8A8_UNORM, GR_TEXTURE_USAGE_TRANSFER_SRC, "headless_out",
                      &r->out_tex, &r->out_view, NULL) != 0)
            return -1;
    }
    return 0;
}

static int init_common(gui_vk *r)
{
    gr_device_caps caps;
    gr_cmd_pool_desc cpd;
    gr_cmd_alloc_info cai;
    gr_buffer_desc bd;
    gr_handle sh_full_vs, sh_quad_vs, sh_quad_fs, sh_kdown_fs, sh_kup_fs, sh_blit_fs, sh_glass_vs, sh_glass_fs;
    double commit_s = 0.0;

    memset(&caps, 0, sizeof(caps));
    caps.head.size = sizeof(caps);
    if (gr_device_get_caps(r->device, &caps) == GR_OK)
        snprintf(r->device_name, sizeof(r->device_name), "%s", caps.device_name);

    if (gr_device_queue(r->device, GR_QUEUE_GRAPHICS, &r->queue) != GR_OK)
        return -1;

    memset(&cpd, 0, sizeof(cpd));
    cpd.head.size = sizeof(cpd);
    cpd.queue = GR_QUEUE_GRAPHICS;
    if (gr_cmd_pool_create(r->device, &cpd, &r->cmd_pool) != GR_OK)
        return -1;

    for (uint32_t f = 0; f < GUI_FRAMES; ++f) {
        memset(&cai, 0, sizeof(cai));
        cai.head.size = sizeof(cai);
        cai.pool = r->cmd_pool;
        cai.name = s_str(f == 0 ? "ui_cmd_0" : "ui_cmd_1");
        if (gr_cmd_alloc(&cai, &r->cmd[f]) != GR_OK)
            return -1;
    }
    if (gr_fence_create(r->device, 0, &r->frame_fence) != GR_OK)
        r->frame_fence = GR_NULL_HANDLE;

    /* Create shaders */
    sh_full_vs  = create_shader_blob(r->device, k_fullscreen_vs_spv, sizeof(k_fullscreen_vs_spv), k_fullscreen_vs_refl, sizeof(k_fullscreen_vs_refl), "fullscreen_vs");
    sh_quad_vs  = create_shader_blob(r->device, k_ui_quad_vs_spv, sizeof(k_ui_quad_vs_spv), k_ui_quad_vs_refl, sizeof(k_ui_quad_vs_refl), "ui_quad_vs");
    sh_quad_fs  = create_shader_blob(r->device, k_ui_quad_fs_spv, sizeof(k_ui_quad_fs_spv), k_ui_quad_fs_refl, sizeof(k_ui_quad_fs_refl), "ui_quad_fs");
    sh_kdown_fs = create_shader_blob(r->device, k_kawase_down_fs_spv, sizeof(k_kawase_down_fs_spv), k_kawase_down_fs_refl, sizeof(k_kawase_down_fs_refl), "kawase_down_fs");
    sh_kup_fs   = create_shader_blob(r->device, k_kawase_up_fs_spv, sizeof(k_kawase_up_fs_spv), k_kawase_up_fs_refl, sizeof(k_kawase_up_fs_refl), "kawase_up_fs");
    sh_blit_fs  = create_shader_blob(r->device, k_blit_fs_spv, sizeof(k_blit_fs_spv), k_blit_fs_refl, sizeof(k_blit_fs_refl), "blit_fs");
    sh_glass_vs = create_shader_blob(r->device, k_liquid_glass_vs_spv, sizeof(k_liquid_glass_vs_spv), k_liquid_glass_vs_refl, sizeof(k_liquid_glass_vs_refl), "liquid_glass_vs");
    sh_glass_fs = create_shader_blob(r->device, k_liquid_glass_fs_spv, sizeof(k_liquid_glass_fs_spv), k_liquid_glass_fs_refl, sizeof(k_liquid_glass_fs_refl), "liquid_glass_fs");
    if (!sh_full_vs || !sh_quad_vs || !sh_quad_fs || !sh_kdown_fs || !sh_kup_fs || !sh_blit_fs || !sh_glass_vs || !sh_glass_fs)
        return -1;

    /* Create the 6 UI pipelines */
    r->pipe_quad_scene  = create_gfx_pipe(r->device, sh_quad_vs, sh_quad_fs, GR_FORMAT_R16G16B16A16_FLOAT, GR_BLEND_PREMULTIPLIED, "quad_scene");
    r->pipe_quad_swap   = create_gfx_pipe(r->device, sh_quad_vs, sh_quad_fs, r->swap_format, GR_BLEND_PREMULTIPLIED, "quad_swap");
    r->pipe_kawase_down = create_gfx_pipe(r->device, sh_full_vs, sh_kdown_fs, GR_FORMAT_R16G16B16A16_FLOAT, GR_BLEND_OPAQUE, "kawase_down");
    r->pipe_kawase_up   = create_gfx_pipe(r->device, sh_full_vs, sh_kup_fs, GR_FORMAT_R16G16B16A16_FLOAT, GR_BLEND_OPAQUE, "kawase_up");
    r->pipe_blit_swap   = create_gfx_pipe(r->device, sh_full_vs, sh_blit_fs, r->swap_format, GR_BLEND_OPAQUE, "blit_swap");
    r->pipe_glass_swap  = create_gfx_pipe(r->device, sh_glass_vs, sh_glass_fs, r->swap_format, GR_BLEND_OPAQUE, "glass_swap");
    if (!r->pipe_quad_scene || !r->pipe_quad_swap || !r->pipe_kawase_down || !r->pipe_kawase_up || !r->pipe_blit_swap || !r->pipe_glass_swap)
        return -1;

    if (gr_pipeline_commit(r->device, &commit_s) != GR_OK)
        return -1;

    /* Double-buffered persistent upload storage buffers */
    memset(&bd, 0, sizeof(bd));
    bd.head.size = sizeof(bd);
    bd.usage = GR_BUFFER_USAGE_STORAGE;
    bd.memory = GR_MEMORY_UPLOAD;

    for (uint32_t f = 0; f < GUI_FRAMES; ++f) {
        bd.size = (uint64_t)GUI_MAX_PRIMS * sizeof(gpu_prim);
        bd.name = s_str(f == 0 ? "ui_base_prims_0" : "ui_base_prims_1");
        if (gr_buffer_create(r->device, &bd, &r->base_buf[f]) != GR_OK ||
            gr_buffer_map(r->base_buf[f], (void **)&r->base_ptr[f]) != GR_OK)
            return -1;
        r->base_slot[f] = gr_buffer_bindless_index(r->base_buf[f]);

        bd.name = s_str(f == 0 ? "ui_over_prims_0" : "ui_over_prims_1");
        if (gr_buffer_create(r->device, &bd, &r->over_buf[f]) != GR_OK ||
            gr_buffer_map(r->over_buf[f], (void **)&r->over_ptr[f]) != GR_OK)
            return -1;
        r->over_slot[f] = gr_buffer_bindless_index(r->over_buf[f]);

        bd.size = (uint64_t)GUI_MAX_GLASS * sizeof(gpu_glass);
        bd.name = s_str(f == 0 ? "ui_glass_panels_0" : "ui_glass_panels_1");
        if (gr_buffer_create(r->device, &bd, &r->glass_buf[f]) != GR_OK ||
            gr_buffer_map(r->glass_buf[f], (void **)&r->glass_ptr[f]) != GR_OK)
            return -1;
        r->glass_slot[f] = gr_buffer_bindless_index(r->glass_buf[f]);

        if (r->base_slot[f] == GR_BINDLESS_INDEX_NONE ||
            r->over_slot[f] == GR_BINDLESS_INDEX_NONE ||
            r->glass_slot[f] == GR_BINDLESS_INDEX_NONE)
            return -1;
    }

    return rebuild_targets(r, r->width, r->height);
}

static void report(void *user, int32_t severity, gr_str message)
{
    (void)user;
    (void)severity;
    fprintf(stderr, "borg-ui: %.*s\n", (int)message.len, message.data);
}

gui_vk *gui_vk_create_wayland(void *wl_display, void *wl_surface,
                              uint32_t width, uint32_t height,
                              int transparent, int low_power,
                              const char *pipeline_cache_path)
{
    gui_vk *r = (gui_vk *)calloc(1, sizeof(*r));
    gr_device_desc dd;
    gr_native_swapchain_desc sd;
    uint32_t sc_w = 0, sc_h = 0, sc_n = 0;

    if (!r) return NULL;
    r->headless = 0;
    r->width = width ? width : 960u;
    r->height = height ? height : 640u;

    memset(&dd, 0, sizeof(dd));
    dd.head.size = sizeof(dd);
    dd.backend = GR_BACKEND_VULKAN;
#if defined(_WIN32)
    dd.flags = GR_DEVICE_SURFACE_WIN32 | (low_power ? GR_DEVICE_LOW_POWER : 0u);
#elif defined(__ANDROID__)
    dd.flags = GR_DEVICE_SURFACE_ANDROID | (low_power ? GR_DEVICE_LOW_POWER : 0u);
#elif defined(__APPLE__)
    dd.flags = GR_DEVICE_SURFACE_METAL | (low_power ? GR_DEVICE_LOW_POWER : 0u);
#else
    dd.flags = GR_DEVICE_SURFACE_WAYLAND | (low_power ? GR_DEVICE_LOW_POWER : 0u);
#endif
    dd.app_name = s_str("borg-ui");
    dd.log = report;
    if (pipeline_cache_path && pipeline_cache_path[0])
        dd.pipeline_cache_path = s_str(pipeline_cache_path);
    if (gr_device_create(&dd, &r->device) != GR_OK) {
        free(r);
        return NULL;
    }

    memset(&sd, 0, sizeof(sd));
    sd.head.size = sizeof(sd);
#if defined(_WIN32)
    sd.surface_kind = GR_NATIVE_SURFACE_WIN32;
#elif defined(__ANDROID__)
    sd.surface_kind = GR_NATIVE_SURFACE_ANDROID;
#elif defined(__APPLE__)
    sd.surface_kind = GR_NATIVE_SURFACE_METAL;
#else
    sd.surface_kind = GR_NATIVE_SURFACE_WAYLAND;
#endif
    sd.alpha_mode = transparent ? GR_ALPHA_PREMULTIPLIED : GR_ALPHA_OPAQUE;
    sd.display = wl_display;
    sd.surface = wl_surface;
    sd.width = r->width;
    sd.height = r->height;
    sd.image_count = 3;
#if defined(__ANDROID__)
    sd.format = GR_FORMAT_R8G8B8A8_UNORM; /* the only 8-bit layout every Android surface offers */
    sd.alpha_mode = GR_ALPHA_INHERIT;     /* the window's own format decides */
#else
    sd.format = GR_FORMAT_B8G8R8A8_UNORM;
#endif
    sd.present_mode = GR_PRESENT_FIFO;
    sd.name = s_str("ui_swapchain");
    if (gr_swapchain_create_native(r->device, &sd, &r->swapchain) != GR_OK) {
        report(NULL, 0, s_str("could not create a swapchain for the window"));
        gr_device_destroy(r->device);
        free(r);
        return NULL;
    }
    gr_swapchain_info(r->swapchain, &r->swap_format, &sc_w, &sc_h, &sc_n);
    if (r->swap_format == GR_FORMAT_UNDEFINED)
        r->swap_format = GR_FORMAT_B8G8R8A8_UNORM;
    if (sc_w) r->width = sc_w;
    if (sc_h) r->height = sc_h;

    if (init_common(r) != 0) {
        report(NULL, 0, s_str("could not create the renderer resources"));
        gui_vk_destroy(r);
        return NULL;
    }
    return r;
}

gui_vk *gui_vk_create_headless(uint32_t width, uint32_t height, int low_power)
{
    gui_vk *r = (gui_vk *)calloc(1, sizeof(*r));
    gr_device_desc dd;
    if (!r) return NULL;
    r->headless = 1;
    r->width = width ? width : 960u;
    r->height = height ? height : 640u;
    r->swap_format = GR_FORMAT_R8G8B8A8_UNORM;

    memset(&dd, 0, sizeof(dd));
    dd.head.size = sizeof(dd);
    dd.backend = GR_BACKEND_VULKAN;
    dd.flags = GR_DEVICE_HEADLESS | (low_power ? GR_DEVICE_LOW_POWER : 0u);
    dd.app_name = s_str("borg-ui-headless");
    if (gr_device_create(&dd, &r->device) != GR_OK) {
        free(r);
        return NULL;
    }
    if (init_common(r) != 0) {
        gui_vk_destroy(r);
        return NULL;
    }
    return r;
}

void gui_vk_destroy(gui_vk *r)
{
    if (!r) return;
    for (uint32_t p = 0; p < GUI_ATLAS_PAGES; ++p) {
        free(r->atlas[p].cpu);
        r->atlas[p].cpu = NULL;
    }
    if (r->device) {
        gr_device_wait_idle(r->device);
        gr_device_destroy(r->device);
    }
    free(r);
}

static void wait_prior_frame(gui_vk *r);

int gui_vk_resize(gui_vk *r, uint32_t width, uint32_t height)
{
    if (!r || width == 0 || height == 0) return -1;
    wait_prior_frame(r);
    if (!r->headless && r->swapchain) {
        uint32_t sw = width, sh = height, n = 0;
        if (gr_swapchain_recreate(r->swapchain, width, height, r->last_submit) != GR_OK)
            return -1;
        gr_swapchain_info(r->swapchain, NULL, &sw, &sh, &n);
        width = sw ? sw : width;
        height = sh ? sh : height;
    }
    return rebuild_targets(r, width, height);
}

uint32_t gui_vk_width(const gui_vk *r) { return r ? r->width : 0; }
uint32_t gui_vk_height(const gui_vk *r) { return r ? r->height : 0; }
const char *gui_vk_device_name(const gui_vk *r) { return r ? r->device_name : ""; }

uint32_t gui_vk_create_texture(gui_vk *r, uint32_t w, uint32_t h, const uint8_t *rgba)
{
    uint32_t idx;
    gr_texture_desc td;
    gr_texture_view_desc vd;
    if (!r || w == 0 || h == 0) return 0;
    for (idx = 1; idx < GUI_MAX_TEX; ++idx) {
        if (!r->textures[idx].live) break;
    }
    if (idx >= GUI_MAX_TEX) return 0;

    memset(&td, 0, sizeof(td));
    td.head.size = sizeof(td);
    td.type = GR_TEXTURE_2D;
    td.format = GR_FORMAT_R8G8B8A8_UNORM;
    td.width = w;
    td.height = h;
    td.depth = 1;
    td.mip_levels = 1;
    td.array_layers = 1;
    td.samples = GR_SAMPLES_1;
    td.usage = GR_TEXTURE_USAGE_SAMPLED | GR_TEXTURE_USAGE_TRANSFER_DST;
    td.name = s_str("ui_tex");
    if (gr_texture_create(r->device, &td, &r->textures[idx].tex) != GR_OK)
        return 0;

    memset(&vd, 0, sizeof(vd));
    vd.head.size = sizeof(vd);
    vd.texture = r->textures[idx].tex;
    vd.type = GR_VIEW_2D;
    vd.format = GR_FORMAT_R8G8B8A8_UNORM;
    vd.mip_count = 1;
    vd.layer_count = 1;
    vd.name = s_str("ui_tex_view");
    if (gr_texture_view_create(r->device, &vd, &r->textures[idx].view) != GR_OK)
        return 0;
    r->textures[idx].bindless = gr_texture_view_bindless_sampled(r->textures[idx].view);
    if (r->textures[idx].bindless == GR_BINDLESS_INDEX_NONE)
        return 0;

    if (rgba) {
        gr_span_u8 span = { rgba, (size_t)w * (size_t)h * 4u };
        if (gr_texture_write(r->textures[idx].tex, 0, 0, 0, 0, w, h, span) != GR_OK)
            return 0;
    }
    r->textures[idx].w = w;
    r->textures[idx].h = h;
    r->textures[idx].live = 1;
    return idx;
}

static void wait_prior_frame(gui_vk *r)
{
    if (r->last_submit > r->waited_submit) {
        if (r->frame_fence == GR_NULL_HANDLE ||
            gr_fence_wait(r->frame_fence, r->last_submit, UINT64_MAX, NULL) != GR_OK)
            gr_queue_wait_idle(r->queue);
        r->waited_submit = r->last_submit;
        gr_device_collect(r->device);
    }
}

int gui_vk_update_texture(gui_vk *r, uint32_t tex_id, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h, const uint8_t *rgba)
{
    gr_span_u8 span;
    if (!r || tex_id == 0 || tex_id >= GUI_MAX_TEX || !r->textures[tex_id].live || !rgba)
        return -1;
    wait_prior_frame(r);
    span.data = rgba;
    span.len = (size_t)w * (size_t)h * 4u;
    return gr_texture_write(r->textures[tex_id].tex, 0, 0, x, y, w, h, span) == GR_OK ? 0 : -1;
}

void gui_vk_destroy_texture(gui_vk *r, uint32_t tex_id)
{
    if (!r || tex_id == 0 || tex_id >= GUI_MAX_TEX || !r->textures[tex_id].live) return;
    gr_device_retire(r->device, r->textures[tex_id].view, r->last_submit);
    gr_device_retire(r->device, r->textures[tex_id].tex, r->last_submit);
    memset(&r->textures[tex_id], 0, sizeof(r->textures[tex_id]));
}

static int atlas_ensure_page(gui_vk *r, uint32_t p)
{
    atlas_page *ap = &r->atlas[p];
    if (ap->tex_id != 0 && ap->cpu != NULL) return 1;
    if (!ap->cpu) {
        ap->cpu = (uint8_t *)calloc((size_t)GUI_ATLAS_W * (size_t)GUI_ATLAS_H, 4u);
        if (!ap->cpu) return 0;
    }
    if (ap->tex_id == 0) {
        ap->tex_id = gui_vk_create_texture(r, GUI_ATLAS_W, GUI_ATLAS_H, NULL);
        if (ap->tex_id == 0) return 0;
    }
    if (ap->gen == 0) ap->gen = 1;
    ap->pen_x = 1;
    ap->pen_y = 1;
    ap->shelf_h = 0;
    ap->dirty = 1;
    ap->dirty_y0 = 0;
    ap->dirty_y1 = GUI_ATLAS_H;
    return 1;
}

static void atlas_reset_page(atlas_page *ap)
{
    if (ap->cpu)
        memset(ap->cpu, 0, (size_t)GUI_ATLAS_W * (size_t)GUI_ATLAS_H * 4u);
    ap->pen_x = 1;
    ap->pen_y = 1;
    ap->shelf_h = 0;
    ap->gen += 1;
    if (ap->gen == 0) ap->gen = 1;
    ap->dirty = 1;
    ap->dirty_y0 = 0;
    ap->dirty_y1 = GUI_ATLAS_H;
}

int gui_vk_atlas_pack(gui_vk *r, uint32_t w, uint32_t h, const uint8_t *rgba, gui_vk_atlas_rect *out)
{
    if (!r || !rgba || !out || w == 0 || h == 0) return -1;
    if (w > GUI_ATLAS_W - 2u || h > GUI_ATLAS_H - 2u) return -1;

    uint32_t p = r->atlas_cur % GUI_ATLAS_PAGES;
    if (!atlas_ensure_page(r, p)) return -1;
    atlas_page *ap = &r->atlas[p];

    uint32_t x = ap->pen_x;
    uint32_t y = ap->pen_y;
    uint32_t sh = ap->shelf_h;
    if (x + w + 1u > GUI_ATLAS_W) {
        x = 1;
        y = ap->pen_y + sh + 1u;
        sh = 0;
    }
    if (y + h + 1u > GUI_ATLAS_H) {
        uint32_t picked = GUI_ATLAS_PAGES;
        for (uint32_t step = 1; step <= GUI_ATLAS_PAGES; ++step) {
            uint32_t cand = (p + step) % GUI_ATLAS_PAGES;
            if (r->atlas[cand].tex_id == 0 || r->atlas[cand].used_frame < r->frame_id) {
                picked = cand;
                break;
            }
        }
        if (picked >= GUI_ATLAS_PAGES) return -1;
        p = picked;
        r->atlas_cur = p;
        if (!atlas_ensure_page(r, p)) return -1;
        ap = &r->atlas[p];
        if (ap->pen_y > 1u || ap->pen_x > 1u)
            atlas_reset_page(ap);
        x = ap->pen_x;
        y = ap->pen_y;
        sh = ap->shelf_h;
    }

    for (uint32_t row = 0; row < h; ++row) {
        memcpy(ap->cpu + ((size_t)(y + row) * (size_t)GUI_ATLAS_W + (size_t)x) * 4u,
               rgba + (size_t)row * (size_t)w * 4u,
               (size_t)w * 4u);
    }
    ap->pen_x = x + w + 1u;
    ap->pen_y = y;
    ap->shelf_h = (h > sh) ? h : sh;
    ap->used_frame = r->frame_id;
    {
        uint32_t by0 = y > 0u ? (y - 1u) : 0u;
        uint32_t by1 = (y + h + 1u) <= GUI_ATLAS_H ? (y + h + 1u) : GUI_ATLAS_H;
        if (!ap->dirty) {
            ap->dirty = 1;
            ap->dirty_y0 = by0;
            ap->dirty_y1 = by1;
        } else {
            if (by0 < ap->dirty_y0) ap->dirty_y0 = by0;
            if (by1 > ap->dirty_y1) ap->dirty_y1 = by1;
        }
    }

    out->tex_id = ap->tex_id;
    out->page = p;
    out->gen = ap->gen;
    out->x = x;
    out->y = y;
    out->atlas_w = GUI_ATLAS_W;
    out->atlas_h = GUI_ATLAS_H;
    return 0;
}

uint32_t gui_vk_atlas_gen(const gui_vk *r, uint32_t page)
{
    if (!r || page >= GUI_ATLAS_PAGES) return 0;
    return r->atlas[page].gen;
}

void gui_vk_atlas_touch(gui_vk *r, uint32_t page)
{
    if (!r || page >= GUI_ATLAS_PAGES) return;
    r->atlas[page].used_frame = r->frame_id;
}

void gui_vk_atlas_clear(gui_vk *r)
{
    if (!r) return;
    for (uint32_t p = 0; p < GUI_ATLAS_PAGES; ++p) {
        if (r->atlas[p].tex_id != 0)
            atlas_reset_page(&r->atlas[p]);
    }
    r->atlas_cur = 0;
}

void gui_vk_begin_frame(gui_vk *r, float clear_r, float clear_g, float clear_b, float clear_a)
{
    if (!r) return;
    r->frame_id += 1;
    r->frame_slot = (uint32_t)(r->frame_id % GUI_FRAMES);
    /* No GPU stall here: double-buffered prim/glass rings let CPU layout and
     * shaping overlap with the prior frame on the GPU. We wait on the prior
     * timeline value right before swapchain acquire / atlas upload. */
    /* A single cached label can pin a whole page. Retire the next shelves before
     * any draws pin them, so even a frame touching every old page can append
     * changing text. Keep the current shelf and allocate pages only on demand. */
    for (uint32_t i = 1; i <= GUI_ATLAS_RESERVE; ++i) {
        atlas_page *ap = &r->atlas[(r->atlas_cur + i) % GUI_ATLAS_PAGES];
        if (ap->tex_id && ap->pen_x > 1u) {
            atlas_reset_page(ap);
            ap->dirty = 0; /* The first new pack will schedule the upload. */
            ap->dirty_y0 = 0;
            ap->dirty_y1 = GUI_ATLAS_H;
        }
    }
    r->base_count = 0;
    r->over_count = 0;
    r->glass_count = 0;
    r->damage_count = 0;
    r->clear[0] = srgb_ch_to_lin(clear_r) * clear_a;
    r->clear[1] = srgb_ch_to_lin(clear_g) * clear_a;
    r->clear[2] = srgb_ch_to_lin(clear_b) * clear_a;
    r->clear[3] = clear_a;
    r->clear_srgb[0] = clear_r * clear_a;
    r->clear_srgb[1] = clear_g * clear_a;
    r->clear_srgb[2] = clear_b * clear_a;
    r->clear_srgb[3] = clear_a;
}

static gpu_prim *alloc_prim(gui_vk *r, int layer)
{
    if (!r) return NULL;
    if (layer == 0) {
        if (r->base_count >= GUI_MAX_PRIMS) return NULL;
        return &r->base_ptr[r->frame_slot][r->base_count++];
    } else {
        if (r->over_count >= GUI_MAX_PRIMS) return NULL;
        return &r->over_ptr[r->frame_slot][r->over_count++];
    }
}

void gui_vk_set_origin(gui_vk *r, float x, float y)
{
    r->ox = x;
    r->oy = y;
}

void gui_vk_push_rect(gui_vk *r, int layer, const gui_vk_rect_desc *d)
{
    gpu_prim *p = alloc_prim(r, layer);
    if (!p || d->w <= 0.0f || d->h <= 0.0f) return;
    p->rect[0] = r->ox + d->x; p->rect[1] = r->oy + d->y; p->rect[2] = d->w; p->rect[3] = d->h;
    p->clip[0] = r->ox + d->cx; p->clip[1] = r->oy + d->cy; p->clip[2] = d->cw; p->clip[3] = d->ch;
    p->uv[0] = 0.0f; p->uv[1] = 0.0f; p->uv[2] = 1.0f; p->uv[3] = 1.0f;
    rgb_to_f(d->top_rgb, p->top_col); p->top_col[3] = d->top_a;
    rgb_to_f(d->bot_rgb, p->bot_col); p->bot_col[3] = d->bot_a;
    rgb_to_f(d->brd_rgb, p->brd_col); p->brd_col[3] = d->brd_a;
    p->params[0] = d->radius;
    p->params[1] = d->squircle_n;
    p->params[2] = d->border_px;
    p->params[3] = 0.0f; /* rect */
    p->extra[0] = p->extra[1] = p->extra[2] = p->extra[3] = 0.0f;
}

void gui_vk_push_glow(gui_vk *r,
                      float x, float y, float w, float h,
                      uint32_t primary_rgb, uint32_t secondary_rgb,
                      float intensity, float height_frac, float rim_strength, float focus_x)
{
    gpu_prim *p;
    if (!r || intensity <= 0.001f || w <= 0.0f || h <= 0.0f) return;
    p = alloc_prim(r, 0);
    if (!p) return;
    p->rect[0] = r->ox + x; p->rect[1] = r->oy + y; p->rect[2] = w; p->rect[3] = h;
    p->clip[0] = r->ox + x; p->clip[1] = r->oy + y; p->clip[2] = w; p->clip[3] = h;
    p->uv[0] = 0.0f; p->uv[1] = 0.0f; p->uv[2] = 1.0f; p->uv[3] = 1.0f;
    rgb_to_f(primary_rgb, p->top_col); p->top_col[3] = 1.0f;
    rgb_to_f(secondary_rgb, p->bot_col); p->bot_col[3] = 1.0f;
    p->brd_col[0] = p->brd_col[1] = p->brd_col[2] = p->brd_col[3] = 0.0f;
    p->params[0] = 0.0f; p->params[1] = 2.0f; p->params[2] = 0.0f;
    p->params[3] = 2.0f; /* mode glow */
    p->extra[0] = height_frac;
    p->extra[1] = rim_strength;
    p->extra[2] = focus_x;
    p->extra[3] = intensity;
}

void gui_vk_push_spinner(gui_vk *r, int layer, const gui_vk_spinner_desc *d)
{
    gpu_prim *p;
    float pad, half;
    if (!r || d->radius <= 0.5f || d->alpha <= 0.002f) return;
    p = alloc_prim(r, layer);
    if (!p) return;
    pad = d->stroke_px + 2.0f;
    half = d->radius + pad;
    p->rect[0] = r->ox + d->cx - half; p->rect[1] = r->oy + d->cy - half;
    p->rect[2] = half * 2.0f; p->rect[3] = half * 2.0f;
    p->clip[0] = r->ox + d->clip_x; p->clip[1] = r->oy + d->clip_y; p->clip[2] = d->clip_w; p->clip[3] = d->clip_h;
    p->uv[0] = 0.0f; p->uv[1] = 0.0f; p->uv[2] = 1.0f; p->uv[3] = 1.0f;
    rgb_to_f(d->rgb, p->top_col); p->top_col[3] = d->alpha;
    p->bot_col[0] = p->bot_col[1] = p->bot_col[2] = p->bot_col[3] = 0.0f;
    p->brd_col[0] = p->brd_col[1] = p->brd_col[2] = p->brd_col[3] = 0.0f;
    p->params[0] = d->radius;
    p->params[1] = 2.0f;
    p->params[2] = d->stroke_px;
    p->params[3] = 3.0f; /* anti-aliased radial comet-ring spinner */
    p->extra[0] = d->phase_rad;
    p->extra[1] = 0.0f;
    p->extra[2] = 0.0f;
    p->extra[3] = 0.0f;
}

void gui_vk_push_icon(gui_vk *r, int layer, const gui_vk_icon_desc *d)
{
    gpu_prim *p;
    float half;
    if (!r || d->radius <= 1.0f || d->alpha <= 0.002f) return;
    p = alloc_prim(r, layer);
    if (!p) return;
    half = d->radius + d->stroke_px + 3.0f;
    p->rect[0] = r->ox + d->cx - half; p->rect[1] = r->oy + d->cy - half;
    p->rect[2] = half * 2.0f; p->rect[3] = half * 2.0f;
    p->clip[0] = r->ox + d->clip_x; p->clip[1] = r->oy + d->clip_y; p->clip[2] = d->clip_w; p->clip[3] = d->clip_h;
    p->uv[0] = 0.0f; p->uv[1] = 0.0f; p->uv[2] = 1.0f; p->uv[3] = 1.0f;
    rgb_to_f(d->rgb, p->top_col); p->top_col[3] = d->alpha;
    p->bot_col[0] = p->bot_col[1] = p->bot_col[2] = p->bot_col[3] = 0.0f;
    p->brd_col[0] = p->brd_col[1] = p->brd_col[2] = p->brd_col[3] = 0.0f;
    p->params[0] = d->radius;
    p->params[1] = 2.0f;
    p->params[2] = d->stroke_px;
    p->params[3] = (float)d->icon_kind;
    p->extra[0] = d->extra0;
    p->extra[1] = 0.0f;
    p->extra[2] = 0.0f;
    p->extra[3] = 0.0f;
}

void gui_vk_push_glyph(gui_vk *r, int layer, const gui_vk_glyph_desc *d)
{
    gpu_prim *p;
    if (!r || d->tex_id == 0 || d->tex_id >= GUI_MAX_TEX || !r->textures[d->tex_id].live) return;
    p = alloc_prim(r, layer);
    if (!p || d->w <= 0.0f || d->h <= 0.0f) return;
    p->rect[0] = r->ox + d->x; p->rect[1] = r->oy + d->y; p->rect[2] = d->w; p->rect[3] = d->h;
    p->clip[0] = r->ox + d->cx; p->clip[1] = r->oy + d->cy; p->clip[2] = d->cw; p->clip[3] = d->ch;
    p->uv[0] = d->u0; p->uv[1] = d->v0; p->uv[2] = d->u1; p->uv[3] = d->v1;
    rgb_to_f(d->tint_rgb, p->top_col); p->top_col[3] = d->tint_a;
    p->bot_col[0] = p->bot_col[1] = p->bot_col[2] = p->bot_col[3] = 0.0f;
    p->brd_col[0] = p->brd_col[1] = p->brd_col[2] = p->brd_col[3] = 0.0f;
    p->params[0] = 0.0f; p->params[1] = 2.0f; p->params[2] = 0.0f;
    p->params[3] = 1.0f; /* glyph / image */
    p->extra[0] = (float)r->textures[d->tex_id].bindless;
    p->extra[1] = d->is_color ? 1.0f : 0.0f;
    p->extra[2] = d->nearest ? (float)GR_SAMPLER_POINT_CLAMP : (float)GR_SAMPLER_LINEAR_CLAMP;
    p->extra[3] = 0.0f;
}

void gui_vk_push_glyph_sweep(gui_vk *r, int layer, const gui_vk_glyph_sweep_desc *d)
{
    gpu_prim *p;
    if (!r || d->tex_id == 0 || d->tex_id >= GUI_MAX_TEX || !r->textures[d->tex_id].live) return;
    p = alloc_prim(r, layer);
    if (!p || d->w <= 0.0f || d->h <= 0.0f) return;
    p->rect[0] = r->ox + d->x; p->rect[1] = r->oy + d->y; p->rect[2] = d->w; p->rect[3] = d->h;
    p->clip[0] = r->ox + d->cx; p->clip[1] = r->oy + d->cy; p->clip[2] = d->cw; p->clip[3] = d->ch;
    p->uv[0] = d->u0; p->uv[1] = d->v0; p->uv[2] = d->u1; p->uv[3] = d->v1;
    rgb_to_f(d->tint_rgb, p->top_col); p->top_col[3] = d->tint_a;
    rgb_to_f(d->mid_rgb, p->bot_col);  p->bot_col[3] = 1.0f;
    rgb_to_f(d->peak_rgb, p->brd_col); p->brd_col[3] = 1.0f;
    p->params[0] = r->ox + d->sweep_center_x;
    p->params[1] = d->sweep_half_px;
    p->params[2] = (float)d->sweep_mode;
    p->params[3] = 1.0f; /* glyph */
    p->extra[0] = (float)r->textures[d->tex_id].bindless;
    p->extra[1] = 0.0f;
    p->extra[2] = d->nearest ? (float)GR_SAMPLER_POINT_CLAMP : (float)GR_SAMPLER_LINEAR_CLAMP;
    p->extra[3] = 0.0f;
}

void gui_vk_push_glass(gui_vk *r, const gui_vk_glass_desc *g)
{
    gpu_glass *dst;
    if (!r || !g || r->glass_count >= GUI_MAX_GLASS || g->w <= 0.0f || g->h <= 0.0f) return;
    dst = &r->glass_ptr[r->frame_slot][r->glass_count++];
    dst->rect[0] = r->ox + g->x; dst->rect[1] = r->oy + g->y; dst->rect[2] = g->w; dst->rect[3] = g->h;
    dst->clip[0] = r->ox + g->cx; dst->clip[1] = r->oy + g->cy; dst->clip[2] = g->cw; dst->clip[3] = g->ch;
    rgb_to_f(g->tint_rgb, dst->tint);
    dst->tint[3] = g->tint_alpha;
    dst->optics[0] = g->radius;
    dst->optics[1] = g->squircle_n > 1.0f ? g->squircle_n : 4.0f;
    dst->optics[2] = g->bevel_px;
    dst->optics[3] = g->refraction_px;
    dst->look[0] = g->dispersion;
    dst->look[1] = g->vibrancy;
    dst->look[2] = g->blur_mix;
    dst->look[3] = g->rim_strength;
    dst->shadow[0] = g->shadow_px;
    dst->shadow[1] = g->shadow_alpha;
    dst->shadow[2] = g->opacity;
    dst->shadow[3] = g->ior;
    dst->light[0] = r->ox + g->light_x;
    dst->light[1] = r->oy + g->light_y;
    dst->light[2] = g->light_strength;
    dst->light[3] = 0.0f;
}

void gui_vk_push_damage(gui_vk *r, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    if (!r || w == 0 || h == 0 || r->damage_count >= GUI_MAX_DAMAGE) return;
    r->damage[r->damage_count].x = x;
    r->damage[r->damage_count].y = y;
    r->damage[r->damage_count].width = w;
    r->damage[r->damage_count].height = h;
    r->damage_count++;
}

static void barrier_tex(gr_handle cmd, gr_handle tex, uint32_t src, uint32_t dst)
{
    gr_barrier b;
    memset(&b, 0, sizeof(b));
    b.resource = tex;
    b.src_state = src;
    b.dst_state = dst;
    b.mip_count = 1;
    b.layer_count = 1;
    gr_cmd_barrier(cmd, &b, 1);
}

typedef struct blur_rect {
    float x0, y0, x1, y1;
} blur_rect;

static uint32_t compute_glass_blur_rects(const gui_vk *r, blur_rect out[4])
{
    const gpu_glass *panels = r->glass_ptr[r->frame_slot];
    uint32_t count = 0;
    float fw = (float)r->width;
    float fh = (float)r->height;
    for (uint32_t i = 0; i < r->glass_count; ++i) {
        const gpu_glass *g = &panels[i];
        float pad = g->optics[2] * 2.0f + g->optics[3] + 128.0f;
        if (pad < 144.0f) pad = 144.0f;
        float x0 = g->rect[0] - pad;
        float y0 = g->rect[1] - pad;
        float x1 = g->rect[0] + g->rect[2] + pad;
        float y1 = g->rect[1] + g->rect[3] + pad;
        if (x0 < 0.0f) x0 = 0.0f;
        if (y0 < 0.0f) y0 = 0.0f;
        if (x1 > fw) x1 = fw;
        if (y1 > fh) y1 = fh;
        if (x1 <= x0 || y1 <= y0) continue;

        int merged = 0;
        for (uint32_t j = 0; j < count; ++j) {
            if (x0 <= out[j].x1 + 16.0f && x1 + 16.0f >= out[j].x0 &&
                y0 <= out[j].y1 + 16.0f && y1 + 16.0f >= out[j].y0) {
                if (x0 < out[j].x0) out[j].x0 = x0;
                if (y0 < out[j].y0) out[j].y0 = y0;
                if (x1 > out[j].x1) out[j].x1 = x1;
                if (y1 > out[j].y1) out[j].y1 = y1;
                merged = 1;
                break;
            }
        }
        if (!merged) {
            if (count < 4u) {
                out[count].x0 = x0; out[count].y0 = y0;
                out[count].x1 = x1; out[count].y1 = y1;
                count++;
            } else {
                /* Fallback to full screen when >4 disjoint glass regions exist */
                out[0].x0 = 0.0f; out[0].y0 = 0.0f; out[0].x1 = fw; out[0].y1 = fh;
                return 1u;
            }
        }
    }
    /* Collapse any newly overlapping pairs */
    for (uint32_t a = 0; a < count; ++a) {
        for (uint32_t b = a + 1; b < count; ) {
            if (out[a].x0 <= out[b].x1 + 16.0f && out[a].x1 + 16.0f >= out[b].x0 &&
                out[a].y0 <= out[b].y1 + 16.0f && out[a].y1 + 16.0f >= out[b].y0) {
                if (out[b].x0 < out[a].x0) out[a].x0 = out[b].x0;
                if (out[b].y0 < out[a].y0) out[a].y0 = out[b].y0;
                if (out[b].x1 > out[a].x1) out[a].x1 = out[b].x1;
                if (out[b].y1 > out[a].y1) out[a].y1 = out[b].y1;
                out[b] = out[--count];
            } else {
                ++b;
            }
        }
    }
    if (count == 0) {
        out[0].x0 = 0.0f; out[0].y0 = 0.0f; out[0].x1 = fw; out[0].y1 = fh;
        return 1u;
    }
    float area = 0.0f;
    for (uint32_t i = 0; i < count; ++i)
        area += (out[i].x1 - out[i].x0) * (out[i].y1 - out[i].y0);
    if (area > fw * fh * 0.75f) {
        out[0].x0 = 0.0f; out[0].y0 = 0.0f; out[0].x1 = fw; out[0].y1 = fh;
        return 1u;
    }
    return count;
}

static void run_kawase_pass(gui_vk *r, gr_handle cmd, gr_handle pipe, gr_handle dst_tex, gr_handle dst_view,
                            uint32_t dst_w, uint32_t dst_h,
                            uint32_t src_slot, uint32_t src_w, uint32_t src_h, float offset,
                            uint32_t dst_old_state, const blur_rect *rects, uint32_t rect_count)
{
    gr_color_attachment att;
    gr_render_begin rb;
    gr_draw draw;
    struct { float inv_x, inv_y, offset; uint32_t src_tex; } pc;
    float sx = (float)dst_w / (float)(r->width ? r->width : 1u);
    float sy = (float)dst_h / (float)(r->height ? r->height : 1u);

    barrier_tex(cmd, dst_tex, dst_old_state, GR_STATE_COLOR_ATTACHMENT);

    memset(&att, 0, sizeof(att));
    att.view = dst_view;
    att.load_op = GR_LOAD_DONT_CARE;
    att.store_op = GR_STORE_STORE;
    memset(&rb, 0, sizeof(rb));
    rb.head.size = sizeof(rb);
    rb.colors = &att;
    rb.color_count = 1;
    rb.render_w = dst_w;
    rb.render_h = dst_h;
    gr_cmd_begin_render(cmd, &rb);
    gr_cmd_set_viewport(cmd, 0.0f, 0.0f, (float)dst_w, (float)dst_h, 0.0f, 1.0f);
    gr_cmd_bind_pipeline(cmd, pipe);

    pc.inv_x = 1.0f / (float)(src_w ? src_w : 1u);
    pc.inv_y = 1.0f / (float)(src_h ? src_h : 1u);
    pc.offset = offset;
    pc.src_tex = src_slot;
    gr_cmd_push_constants(cmd, 0, (gr_span_u8){ (const uint8_t *)&pc, sizeof(pc) });

    memset(&draw, 0, sizeof(draw));
    draw.head.size = sizeof(draw);
    draw.vertex_count = 3;
    draw.instance_count = 1;
    for (uint32_t i = 0; i < rect_count; ++i) {
        int32_t x0 = (int32_t)floorf(rects[i].x0 * sx) - 4;
        int32_t y0 = (int32_t)floorf(rects[i].y0 * sy) - 4;
        int32_t x1 = (int32_t)ceilf(rects[i].x1 * sx) + 4;
        int32_t y1 = (int32_t)ceilf(rects[i].y1 * sy) + 4;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int32_t)dst_w) x1 = (int32_t)dst_w;
        if (y1 > (int32_t)dst_h) y1 = (int32_t)dst_h;
        if (x1 <= x0 || y1 <= y0) continue;
        gr_cmd_set_scissor(cmd, x0, y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));
        gr_cmd_draw(cmd, &draw);
    }
    gr_cmd_end_render(cmd);

    barrier_tex(cmd, dst_tex, GR_STATE_COLOR_ATTACHMENT, GR_STATE_SHADER_READ);
}

static int record_and_submit(gui_vk *r, gr_handle final_view, gr_handle final_res, uint32_t final_dst_state)
{
    uint32_t slot = r->frame_slot;
    gr_handle cmd = r->cmd[slot];
    for (uint32_t p = 0; p < GUI_ATLAS_PAGES; ++p) {
        atlas_page *ap = &r->atlas[p];
        if (ap->dirty && ap->tex_id != 0 && ap->cpu != NULL &&
            ap->tex_id < GUI_MAX_TEX && r->textures[ap->tex_id].live) {
            uint32_t y0 = ap->dirty_y0 < GUI_ATLAS_H ? ap->dirty_y0 : 0u;
            uint32_t y1 = (ap->dirty_y1 > y0 && ap->dirty_y1 <= GUI_ATLAS_H) ? ap->dirty_y1 : GUI_ATLAS_H;
            uint32_t rh = y1 - y0;
            gr_span_u8 sub = { ap->cpu + (size_t)y0 * (size_t)GUI_ATLAS_W * 4u,
                               (size_t)GUI_ATLAS_W * (size_t)rh * 4u };
            if (gr_texture_write(r->textures[ap->tex_id].tex, 0, 0, 0, y0, GUI_ATLAS_W, rh, sub) == GR_ERROR_UNSUPPORTED) {
                gr_span_u8 full = { ap->cpu, (size_t)GUI_ATLAS_W * (size_t)GUI_ATLAS_H * 4u };
                gr_texture_write(r->textures[ap->tex_id].tex, 0, 0, 0, 0, GUI_ATLAS_W, GUI_ATLAS_H, full);
            }
            ap->dirty = 0;
            ap->dirty_y0 = GUI_ATLAS_H;
            ap->dirty_y1 = 0;
        }
    }
    gr_color_attachment att;
    gr_render_begin rb;
    gr_draw draw;
    gr_submit sub;

    if (gr_cmd_reset(cmd) != GR_OK || gr_cmd_begin(cmd) != GR_OK)
        return -1;

    if (r->glass_count == 0) {
        /* Fast path: no Liquid Glass panels this frame -> render base + overlay
         * directly into final_view, skipping the RGBA16F scene_tex + blit pass. */
        barrier_tex(cmd, final_res, GR_STATE_UNDEFINED, GR_STATE_COLOR_ATTACHMENT);
        memset(&att, 0, sizeof(att));
        att.view = final_view;
        att.load_op = GR_LOAD_CLEAR;
        att.store_op = GR_STORE_STORE;
        memcpy(att.clear, r->clear_srgb, sizeof(r->clear_srgb));
        memset(&rb, 0, sizeof(rb));
        rb.head.size = sizeof(rb);
        rb.colors = &att;
        rb.color_count = 1;
        rb.render_w = r->width;
        rb.render_h = r->height;
        gr_cmd_begin_render(cmd, &rb);
        gr_cmd_set_viewport(cmd, 0.0f, 0.0f, (float)r->width, (float)r->height, 0.0f, 1.0f);
        gr_cmd_set_scissor(cmd, 0, 0, r->width, r->height);
        if (r->base_count > 0) {
            struct { float vx, vy; uint32_t buf_idx, base_inst, encode_srgb; } pc;
            gr_cmd_bind_pipeline(cmd, r->pipe_quad_swap);
            pc.vx = (float)r->width;
            pc.vy = (float)r->height;
            pc.buf_idx = r->base_slot[slot];
            pc.base_inst = 0;
            pc.encode_srgb = 1u;
            gr_cmd_push_constants(cmd, 0, (gr_span_u8){ (const uint8_t *)&pc, sizeof(pc) });
            memset(&draw, 0, sizeof(draw));
            draw.head.size = sizeof(draw);
            draw.vertex_count = 6;
            draw.instance_count = r->base_count;
            gr_cmd_draw(cmd, &draw);
        }
        if (r->over_count > 0) {
            struct { float vx, vy; uint32_t buf_idx, base_inst, encode_srgb; } pc;
            gr_cmd_bind_pipeline(cmd, r->pipe_quad_swap);
            pc.vx = (float)r->width;
            pc.vy = (float)r->height;
            pc.buf_idx = r->over_slot[slot];
            pc.base_inst = 0;
            pc.encode_srgb = 1u;
            gr_cmd_push_constants(cmd, 0, (gr_span_u8){ (const uint8_t *)&pc, sizeof(pc) });
            memset(&draw, 0, sizeof(draw));
            draw.head.size = sizeof(draw);
            draw.vertex_count = 6;
            draw.instance_count = r->over_count;
            gr_cmd_draw(cmd, &draw);
        }
        gr_cmd_end_render(cmd);
        barrier_tex(cmd, final_res, GR_STATE_COLOR_ATTACHMENT, final_dst_state);
        if (gr_cmd_end(cmd) != GR_OK)
            return -1;

        memset(&sub, 0, sizeof(sub));
        sub.head.size = sizeof(sub);
        sub.queue = r->queue;
        sub.cmds = &cmd;
        sub.cmd_count = 1;
        if (gr_submit_commands(&sub, &r->last_submit) != GR_OK)
            return -1;
        return 0;
    }

    uint32_t scene_old = r->targets_initialized ? GR_STATE_SHADER_READ : GR_STATE_UNDEFINED;
    uint32_t blur_old = r->targets_initialized ? GR_STATE_SHADER_READ : GR_STATE_UNDEFINED;

    /* Pass 1: Render base scene (background + base rects + transcript + bottom mode glow) into scene_tex */
    barrier_tex(cmd, r->scene_tex, scene_old, GR_STATE_COLOR_ATTACHMENT);
    memset(&att, 0, sizeof(att));
    att.view = r->scene_view;
    att.load_op = GR_LOAD_CLEAR;
    att.store_op = GR_STORE_STORE;
    memcpy(att.clear, r->clear, sizeof(r->clear));
    memset(&rb, 0, sizeof(rb));
    rb.head.size = sizeof(rb);
    rb.colors = &att;
    rb.color_count = 1;
    rb.render_w = r->width;
    rb.render_h = r->height;
    gr_cmd_begin_render(cmd, &rb);
    gr_cmd_set_viewport(cmd, 0.0f, 0.0f, (float)r->width, (float)r->height, 0.0f, 1.0f);
    gr_cmd_set_scissor(cmd, 0, 0, r->width, r->height);
    if (r->base_count > 0) {
        struct { float vx, vy; uint32_t buf_idx, base_inst, encode_srgb; } pc;
        gr_cmd_bind_pipeline(cmd, r->pipe_quad_scene);
        pc.vx = (float)r->width;
        pc.vy = (float)r->height;
        pc.buf_idx = r->base_slot[slot];
        pc.base_inst = 0;
        pc.encode_srgb = 0u; /* linear HDR scene */
        gr_cmd_push_constants(cmd, 0, (gr_span_u8){ (const uint8_t *)&pc, sizeof(pc) });
        memset(&draw, 0, sizeof(draw));
        draw.head.size = sizeof(draw);
        draw.vertex_count = 6;
        draw.instance_count = r->base_count;
        gr_cmd_draw(cmd, &draw);
    }
    gr_cmd_end_render(cmd);
    barrier_tex(cmd, r->scene_tex, GR_STATE_COLOR_ATTACHMENT, GR_STATE_SHADER_READ);

    /* Pass 2: Multi-octave Dual-Kawase glass frost pyramid:
     *   - blur_fine_tex (1/2 res, 1/4->1/2 up, σ≈3.8 px) for smooth bezel melt
     *   - blur_mid_tex  (1/4 res, 1/8->1/4 up, σ≈9.5 px) for continuous shoulder diffusion
     *   - blur_tex[0]   (1/2 res, 5-level 1/32->1/2 up, σ≈38 px) for silky deep frosted interior
     * Deep mips (<=1/8 res) and blur_mid run full-frame so wide blur taps never clip against scissor bounds. */
    {
        blur_rect rects[4];
        blur_rect full_rect = { 0.0f, 0.0f, (float)r->width, (float)r->height };
        uint32_t rc = compute_glass_blur_rects(r, rects);
        run_kawase_pass(r, cmd, r->pipe_kawase_down, r->blur_tex[0], r->blur_view[0], r->blur_w[0], r->blur_h[0],
                        r->scene_slot, r->width, r->height, 1.0f, blur_old, rects, rc);
        run_kawase_pass(r, cmd, r->pipe_kawase_down, r->blur_tex[1], r->blur_view[1], r->blur_w[1], r->blur_h[1],
                        r->blur_slot[0], r->blur_w[0], r->blur_h[0], 1.25f, blur_old, rects, rc);
        run_kawase_pass(r, cmd, r->pipe_kawase_down, r->blur_tex[2], r->blur_view[2], r->blur_w[2], r->blur_h[2],
                        r->blur_slot[1], r->blur_w[1], r->blur_h[1], 1.5f, blur_old, &full_rect, 1u);
        /* Snapshot intermediate smooth octaves before the deep upsample overwrites blur_tex[0..2]. */
        run_kawase_pass(r, cmd, r->pipe_kawase_up,   r->blur_fine_tex, r->blur_fine_view, r->blur_w[0], r->blur_h[0],
                        r->blur_slot[1], r->blur_w[1], r->blur_h[1], 1.0f, blur_old, rects, rc);
        run_kawase_pass(r, cmd, r->pipe_kawase_up,   r->blur_mid_tex, r->blur_mid_view, r->blur_w[1], r->blur_h[1],
                        r->blur_slot[2], r->blur_w[2], r->blur_h[2], 1.25f, blur_old, &full_rect, 1u);
        run_kawase_pass(r, cmd, r->pipe_kawase_down, r->blur_tex[3], r->blur_view[3], r->blur_w[3], r->blur_h[3],
                        r->blur_slot[2], r->blur_w[2], r->blur_h[2], 1.75f, blur_old, &full_rect, 1u);
        run_kawase_pass(r, cmd, r->pipe_kawase_down, r->blur_tex[4], r->blur_view[4], r->blur_w[4], r->blur_h[4],
                        r->blur_slot[3], r->blur_w[3], r->blur_h[3], 2.0f, blur_old, &full_rect, 1u);
        run_kawase_pass(r, cmd, r->pipe_kawase_up,   r->blur_tex[3], r->blur_view[3], r->blur_w[3], r->blur_h[3],
                        r->blur_slot[4], r->blur_w[4], r->blur_h[4], 1.75f, GR_STATE_SHADER_READ, &full_rect, 1u);
        run_kawase_pass(r, cmd, r->pipe_kawase_up,   r->blur_tex[2], r->blur_view[2], r->blur_w[2], r->blur_h[2],
                        r->blur_slot[3], r->blur_w[3], r->blur_h[3], 1.5f, GR_STATE_SHADER_READ, &full_rect, 1u);
        run_kawase_pass(r, cmd, r->pipe_kawase_up,   r->blur_tex[1], r->blur_view[1], r->blur_w[1], r->blur_h[1],
                        r->blur_slot[2], r->blur_w[2], r->blur_h[2], 1.25f, GR_STATE_SHADER_READ, rects, rc);
        run_kawase_pass(r, cmd, r->pipe_kawase_up,   r->blur_tex[0], r->blur_view[0], r->blur_w[0], r->blur_h[0],
                        r->blur_slot[1], r->blur_w[1], r->blur_h[1], 1.0f, GR_STATE_SHADER_READ, rects, rc);
        r->targets_initialized = 1;
    }

    /* Pass 3: Final composition onto swapchain (or headless out):
     *   a) blit base scene_tex
     *   b) Liquid Glass panels (refracting scene_tex + blur_tex[0])
     *   c) overlay rects + foreground crisp text */
    barrier_tex(cmd, final_res, GR_STATE_UNDEFINED, GR_STATE_COLOR_ATTACHMENT);
    memset(&att, 0, sizeof(att));
    att.view = final_view;
    att.load_op = GR_LOAD_DONT_CARE;
    att.store_op = GR_STORE_STORE;
    memset(&rb, 0, sizeof(rb));
    rb.head.size = sizeof(rb);
    rb.colors = &att;
    rb.color_count = 1;
    rb.render_w = r->width;
    rb.render_h = r->height;
    gr_cmd_begin_render(cmd, &rb);
    gr_cmd_set_viewport(cmd, 0.0f, 0.0f, (float)r->width, (float)r->height, 0.0f, 1.0f);
    gr_cmd_set_scissor(cmd, 0, 0, r->width, r->height);

    /* 3a: blit base scene */
    {
        uint32_t pc[4] = { r->scene_slot, 0, 0, 0 };
        gr_cmd_bind_pipeline(cmd, r->pipe_blit_swap);
        gr_cmd_push_constants(cmd, 0, (gr_span_u8){ (const uint8_t *)pc, sizeof(pc) });
        memset(&draw, 0, sizeof(draw));
        draw.head.size = sizeof(draw);
        draw.vertex_count = 3;
        draw.instance_count = 1;
        gr_cmd_draw(cmd, &draw);
    }

    /* 3b: Liquid Glass panels */
    {
        struct {
            float vx, vy;
            uint32_t buf_idx, base_inst, scene_tex, fine_tex, mid_tex, blur_tex, panel_count, _pad0;
        } pc;
        gr_cmd_bind_pipeline(cmd, r->pipe_glass_swap);
        pc.vx = (float)r->width;
        pc.vy = (float)r->height;
        pc.buf_idx = r->glass_slot[slot];
        pc.base_inst = 0;
        pc.scene_tex = r->scene_slot;
        pc.fine_tex = r->blur_fine_slot;
        pc.mid_tex = r->blur_mid_slot;
        pc.blur_tex = r->blur_slot[0];
        pc.panel_count = r->glass_count;
        pc._pad0 = 0;
        gr_cmd_push_constants(cmd, 0, (gr_span_u8){ (const uint8_t *)&pc, sizeof(pc) });
        memset(&draw, 0, sizeof(draw));
        draw.head.size = sizeof(draw);
        draw.vertex_count = 6;
        draw.instance_count = r->glass_count;
        gr_cmd_draw(cmd, &draw);
    }

    /* 3c: overlay rects + crisp text on top of glass */
    if (r->over_count > 0) {
        struct { float vx, vy; uint32_t buf_idx, base_inst, encode_srgb; } pc;
        gr_cmd_bind_pipeline(cmd, r->pipe_quad_swap);
        pc.vx = (float)r->width;
        pc.vy = (float)r->height;
        pc.buf_idx = r->over_slot[slot];
        pc.base_inst = 0;
        pc.encode_srgb = 1u; /* sRGB swapchain target */
        gr_cmd_push_constants(cmd, 0, (gr_span_u8){ (const uint8_t *)&pc, sizeof(pc) });
        memset(&draw, 0, sizeof(draw));
        draw.head.size = sizeof(draw);
        draw.vertex_count = 6;
        draw.instance_count = r->over_count;
        gr_cmd_draw(cmd, &draw);
    }

    gr_cmd_end_render(cmd);
    barrier_tex(cmd, final_res, GR_STATE_COLOR_ATTACHMENT, final_dst_state);
    if (gr_cmd_end(cmd) != GR_OK)
        return -1;

    memset(&sub, 0, sizeof(sub));
    sub.head.size = sizeof(sub);
    sub.queue = r->queue;
    sub.cmds = &cmd;
    sub.cmd_count = 1;
    if (gr_submit_commands(&sub, &r->last_submit) != GR_OK)
        return -1;
    return 0;
}

int gui_vk_end_frame(gui_vk *r)
{
    uint32_t img_idx = 0;
    gr_handle swap_view = GR_NULL_HANDLE;
    int32_t needs_recreate = 0;
    gr_result st;

    if (!r || r->headless || !r->swapchain) return -1;
    wait_prior_frame(r);
    st = gr_swapchain_acquire(r->swapchain, 1000000000ull, &img_idx, &swap_view, &needs_recreate);
    if (st == GR_ERROR_NOT_READY || needs_recreate)
        return 1;
    if (st != GR_OK)
        return -1;

    if (record_and_submit(r, swap_view, swap_view, GR_STATE_PRESENT) != 0)
        return -1;

    st = gr_queue_present_damaged(r->queue, r->swapchain, img_idx, r->last_submit,
                                  r->damage_count ? r->damage : NULL, r->damage_count,
                                  NULL);
    if (st == GR_ERROR_NOT_READY)
        return 1;
    return st == GR_OK ? 0 : -1;
}

int gui_vk_end_frame_readback(gui_vk *r, uint8_t *out_rgba)
{
    gr_mut_span_u8 out;
    if (!r || !r->headless || !out_rgba) return -1;
    wait_prior_frame(r);
    if (record_and_submit(r, r->out_view, r->out_tex, GR_STATE_SHADER_READ) != 0)
        return -1;
    wait_prior_frame(r);
    out.data = out_rgba;
    out.len = (size_t)r->width * (size_t)r->height * 4u;
    return gr_texture_read(r->out_tex, 0, 0, 0, 0, r->width, r->height, GR_STATE_SHADER_READ, out) == GR_OK ? 0 : -1;
}
