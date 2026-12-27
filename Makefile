# Native GPU (Vulkan Liquid Glass over grail/graphics) and pure Wayland platform archives.
CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
GRAIL_GRAPHICS_INC ?= $(HOME)/grail/graphics/include
GRAIL_GRAPHICS_LIB_DIR ?= $(HOME)/grail/.work/graphics

WL_PROTO_SRCS := $(wildcard wayland/proto/*-protocol.c)
WL_PROTO_OBJS := $(WL_PROTO_SRCS:.c=.o)

.PHONY: native gpu wayland shaders clean test-atlas

native: gpu wayland

shaders:
	cd gpu && python3 build_shaders.py

gpu/grail_ui_vk.o: gpu/grail_ui_vk.c gpu/grail_ui_vk.h gpu/grail_ui_shaders_gen.h
	$(CC) $(CFLAGS) -Igpu -I$(GRAIL_GRAPHICS_INC) -c $< -o $@

gpu/libgrail_ui_vk.a: gpu/grail_ui_vk.o
	ar rcs $@ $^

gpu: gpu/libgrail_ui_vk.a

test-atlas: gpu/test_atlas.c gpu/libgrail_ui_vk.a
	$(CC) $(CFLAGS) -UNDEBUG -Igpu $^ -L$(GRAIL_GRAPHICS_LIB_DIR) -lgrail_graphics -lwayland-client -ldl -lm -o gpu/test_atlas
	./gpu/test_atlas

wayland/proto/%-protocol.o: wayland/proto/%-protocol.c
	$(CC) $(CFLAGS) -Iwayland/proto -c $< -o $@

wayland/grail_wl.o: wayland/grail_wl.c wayland/grail_wl.h
	$(CC) $(CFLAGS) -Iwayland -Iwayland/proto $$(pkg-config --cflags wayland-client xkbcommon) -c $< -o $@

wayland/libgrail_wl.a: wayland/grail_wl.o $(WL_PROTO_OBJS)
	ar rcs $@ $^

wayland: wayland/libgrail_wl.a

clean:
	rm -f gpu/test_atlas gpu/*.o gpu/*.a wayland/*.o wayland/*.a wayland/proto/*.o
