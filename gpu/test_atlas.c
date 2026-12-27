/* make test-atlas on a Vulkan host. A busy view can reuse one label from
 * every old page before painting a newly typed line. */
#include "grail_ui_vk.h"
#include <assert.h>

int main(void)
{
    static uint8_t pixels[4094 * 254 * 4];
    gui_vk_atlas_rect pages[64], line;
    uint8_t frame[32 * 32 * 4];
    gui_vk *r = gui_vk_create_headless(32, 32, 0);
    assert(r);
    gui_vk_begin_frame(r, 0, 0, 0, 1);
    size_t n = 0;
    while (n < 64 && gui_vk_atlas_pack(r, 4094, 254, pixels, &pages[n]) == 0) ++n;
    assert(n > 0 && n < 64);
    assert(gui_vk_end_frame_readback(r, frame) == 0);

    gui_vk_begin_frame(r, 0, 0, 0, 1);
    for (size_t i = 0; i < n; ++i) {
        if (gui_vk_atlas_gen(r, pages[i].page) == pages[i].gen)
            gui_vk_atlas_touch(r, pages[i].page);
        else
            pages[i].gen = 0;
    }
    assert(gui_vk_atlas_pack(r, 1200, 24, pixels, &line) == 0);
    for (size_t i = 0; i < n; ++i)
        if (pages[i].gen) assert(gui_vk_atlas_gen(r, pages[i].page) == pages[i].gen);
    assert(gui_vk_end_frame_readback(r, frame) == 0);
    gui_vk_destroy(r);
    return 0;
}
