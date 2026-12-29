CC       ?= gcc
SCANNER  := wayland-scanner
GLSLC    := glslc
XXD      := xxd

BUILD    := build
PROTO    := protocols
SHADERS  := shaders
SRC      := src
PREFIX   ?= /usr/local
DESTDIR  ?=

PKG_DEPS := wayland-server wayland-client xkbcommon vulkan libdrm gbm libseat libinput
BASE_CFLAGS := -O2 -g -fstack-protector-strong -D_FORTIFY_SOURCE=2 -fPIE
CFLAGS   ?= $(BASE_CFLAGS)
LDFLAGS  ?= -Wl,-z,relro,-z,now -pie
ALL_MSG_CFLAGS := $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -D_POSIX_C_SOURCE=200809L
ALL_CFLAGS := $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -Wno-unused-parameter \
              -D_POSIX_C_SOURCE=200809L -MMD -MP -I$(SRC) -I$(BUILD) \
              $(shell pkg-config --cflags $(PKG_DEPS))
ALL_MSG_LDFLAGS := $(LDFLAGS) -Wl,--as-needed
ALL_LDFLAGS := $(LDFLAGS) -Wl,--as-needed $(shell pkg-config --libs $(PKG_DEPS)) -lm

PROTO_SRCS := \
	$(BUILD)/xdg-shell-protocol.c \
	$(BUILD)/linux-dmabuf-v1-protocol.c \
	$(BUILD)/xdg-decoration-unstable-v1-protocol.c \
	$(BUILD)/wlr-layer-shell-unstable-v1-protocol.c \
	$(BUILD)/fractional-scale-v1-protocol.c \
	$(BUILD)/viewporter-protocol.c \
	$(BUILD)/ext-idle-notify-v1-protocol.c \
	$(BUILD)/ext-session-lock-v1-protocol.c \
	$(BUILD)/idle-inhibit-unstable-v1-protocol.c \
	$(BUILD)/cursor-shape-v1-protocol.c \
	$(BUILD)/xdg-activation-v1-protocol.c \
	$(BUILD)/primary-selection-unstable-v1-protocol.c \
	$(BUILD)/wlr-screencopy-unstable-v1-protocol.c \
	$(BUILD)/wlr-data-control-unstable-v1-protocol.c \
	$(BUILD)/pointer-gestures-unstable-v1-protocol.c \
	$(BUILD)/text-input-unstable-v3-protocol.c \
	$(BUILD)/input-method-unstable-v2-protocol.c \
	$(BUILD)/xdg-output-unstable-v1-protocol.c \
	$(BUILD)/linux-drm-syncobj-v1-protocol.c \
	$(BUILD)/wlr-output-management-unstable-v1-protocol.c

PROTO_HDRS := \
	$(BUILD)/xdg-shell-server-protocol.h \
	$(BUILD)/xdg-shell-client-protocol.h \
	$(BUILD)/linux-dmabuf-v1-server-protocol.h \
	$(BUILD)/xdg-decoration-unstable-v1-server-protocol.h \
	$(BUILD)/wlr-layer-shell-unstable-v1-server-protocol.h \
	$(BUILD)/fractional-scale-v1-server-protocol.h \
	$(BUILD)/viewporter-server-protocol.h \
	$(BUILD)/ext-idle-notify-v1-server-protocol.h \
	$(BUILD)/ext-session-lock-v1-server-protocol.h \
	$(BUILD)/idle-inhibit-unstable-v1-server-protocol.h \
	$(BUILD)/cursor-shape-v1-server-protocol.h \
	$(BUILD)/xdg-activation-v1-server-protocol.h \
	$(BUILD)/primary-selection-unstable-v1-server-protocol.h \
	$(BUILD)/wlr-screencopy-unstable-v1-server-protocol.h \
	$(BUILD)/wlr-data-control-unstable-v1-server-protocol.h \
	$(BUILD)/pointer-gestures-unstable-v1-server-protocol.h \
	$(BUILD)/text-input-unstable-v3-server-protocol.h \
	$(BUILD)/input-method-unstable-v2-server-protocol.h \
	$(BUILD)/xdg-output-unstable-v1-server-protocol.h \
	$(BUILD)/linux-drm-syncobj-v1-server-protocol.h \
	$(BUILD)/wlr-output-management-unstable-v1-server-protocol.h

SPV_HDRS := \
	$(BUILD)/quad_vert_spv.h \
	$(BUILD)/quad_frag_spv.h

CORE_SRCS := \
	$(SRC)/main.c \
	$(SRC)/log.c \
	$(SRC)/actions.c \
	$(SRC)/config.c \
	$(SRC)/overlay.c \
	$(SRC)/spring.c \
	$(SRC)/layout.c \
	$(SRC)/wl_core.c \
	$(SRC)/cursor.c \
	$(SRC)/data_device.c \
	$(SRC)/xdg_shell.c \
	$(SRC)/layer_shell.c \
	$(SRC)/session_lock.c \
	$(SRC)/screencopy.c \
	$(SRC)/protocols_ext.c \
	$(SRC)/text_input.c \
	$(SRC)/dmabuf.c \
	$(SRC)/syncobj.c \
	$(SRC)/output_mgmt.c \
	$(SRC)/ipc.c \
	$(SRC)/backend_nested.c \
	$(SRC)/backend_drm.c

VK_SRCS := \
	$(SRC)/vk_render.c

CORE_OBJS  := $(patsubst $(SRC)/%.c,$(BUILD)/%.o,$(CORE_SRCS))
VK_OBJS    := $(patsubst $(SRC)/%.c,$(BUILD)/%.o,$(VK_SRCS))
PROTO_OBJS := $(patsubst $(BUILD)/%.c,$(BUILD)/%.o,$(PROTO_SRCS))

.PHONY: all clean test test-vk soak bench check-core install uninstall

all: $(BUILD)/wls-wm $(BUILD)/wls-wm-msg

$(BUILD):
	@mkdir -p $(BUILD)

# --- Wayland protocol generation ---

$(BUILD)/%-server-protocol.h: $(PROTO)/%.xml | $(BUILD)
	$(SCANNER) server-header $< $@

$(BUILD)/%-client-protocol.h: $(PROTO)/%.xml | $(BUILD)
	$(SCANNER) client-header $< $@

$(BUILD)/%-protocol.c: $(PROTO)/%.xml | $(BUILD)
	$(SCANNER) private-code $< $@

# --- GLSL -> SPIR-V -> embedded C header ---

$(BUILD)/quad.vert.spv: $(SHADERS)/quad.vert | $(BUILD)
	$(GLSLC) --target-env=vulkan1.2 $< -o $@

$(BUILD)/quad.frag.spv: $(SHADERS)/quad.frag | $(BUILD)
	$(GLSLC) --target-env=vulkan1.2 $< -o $@

$(BUILD)/quad_vert_spv.h: $(BUILD)/quad.vert.spv
	$(XXD) -i $< | sed 's/build_quad_vert_spv/quad_vert_spv/g' > $@

$(BUILD)/quad_frag_spv.h: $(BUILD)/quad.frag.spv
	$(XXD) -i $< | sed 's/build_quad_frag_spv/quad_frag_spv/g' > $@

# --- Compilation rules ---

$(BUILD)/%.o: $(SRC)/%.c $(SRC)/server.h $(PROTO_HDRS) $(SPV_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

$(BUILD)/%-protocol.o: $(BUILD)/%-protocol.c | $(BUILD)
	$(CC) $(ALL_CFLAGS) -Wno-pedantic -c $< -o $@

$(BUILD)/wls-wm: $(CORE_OBJS) $(VK_OBJS) $(PROTO_OBJS)
	$(CC) $^ $(ALL_LDFLAGS) -o $@

$(BUILD)/wls-wm-msg: $(SRC)/wls_wm_msg.c | $(BUILD)
	$(CC) $(ALL_MSG_CFLAGS) $< $(ALL_MSG_LDFLAGS) -o $@

-include $(wildcard $(BUILD)/*.d)

# Verify all non-Vulkan C objects + protocol glue + shaders compile cleanly
check-core: $(CORE_OBJS) $(PROTO_OBJS) $(SPV_HDRS)
	@echo "Core objects, protocols, and SPIR-V shaders compiled cleanly."

TEST_COMMON_SRCS := \
	$(SRC)/log.c \
	$(SRC)/config.c \
	$(SRC)/overlay.c \
	$(SRC)/spring.c \
	$(SRC)/layout.c \
	$(SRC)/ipc.c \
	$(SRC)/cursor.c \
	$(SRC)/session_lock.c \
	$(SRC)/screencopy.c \
	$(SRC)/protocols_ext.c \
	$(SRC)/data_device.c \
	$(SRC)/text_input.c

WIRE_CLIENT_HDRS := \
	$(BUILD)/xdg-shell-client-protocol.h \
	$(BUILD)/wlr-layer-shell-unstable-v1-client-protocol.h \
	$(BUILD)/viewporter-client-protocol.h \
	$(BUILD)/xdg-output-unstable-v1-client-protocol.h \
	$(BUILD)/linux-dmabuf-v1-client-protocol.h \
	$(BUILD)/input-method-unstable-v2-client-protocol.h \
	$(BUILD)/linux-drm-syncobj-v1-client-protocol.h \
	$(BUILD)/wlr-output-management-unstable-v1-client-protocol.h

WIRE_SRCS := \
	$(TEST_COMMON_SRCS) \
	$(SRC)/actions.c \
	$(SRC)/wl_core.c \
	$(SRC)/xdg_shell.c \
	$(SRC)/layer_shell.c \
	$(SRC)/dmabuf.c \
	$(SRC)/syncobj.c \
	$(SRC)/output_mgmt.c

# Unit tests for layout engine, spring physics, config parser, overlay, cursor, protocols, data_device, text_input, and IPC
$(BUILD)/test_core: tests/test_core.c $(TEST_COMMON_SRCS) $(PROTO_OBJS) $(SRC)/server.h $(PROTO_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) tests/test_core.c $(TEST_COMMON_SRCS) $(PROTO_OBJS) -lwayland-server -lxkbcommon -lm -o $@

# Real-wire Wayland protocol integration tests (wl_core, xdg_shell, layer_shell, dmabuf, actions, xdg_output, input_method_v2)
$(BUILD)/test_wire: tests/test_wire.c $(WIRE_SRCS) $(PROTO_OBJS) $(SRC)/server.h $(PROTO_HDRS) $(WIRE_CLIENT_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) tests/test_wire.c $(WIRE_SRCS) $(PROTO_OBJS) -lwayland-server -lwayland-client -lxkbcommon -ldrm -lm -o $@

# Real wls-wm-msg CLI wire test (spawns ./build/wls-wm-msg against live swm_ipc socket)
$(BUILD)/test_msg: tests/test_msg.c $(TEST_COMMON_SRCS) $(PROTO_OBJS) $(SRC)/server.h $(PROTO_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) tests/test_msg.c $(TEST_COMMON_SRCS) $(PROTO_OBJS) -lwayland-server -lxkbcommon -lm -o $@

# Headless Vulkan / Lavapipe smoke test (validates embedded SPIR-V shaders + real render pass & SHM staging upload/readback)
$(BUILD)/test_vk_smoke: tests/test_vk_smoke.c $(SPV_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) tests/test_vk_smoke.c -lvulkan -lm -o $@

test-vk: $(BUILD)/test_vk_smoke
	./$(BUILD)/test_vk_smoke

test: $(BUILD)/test_core $(BUILD)/test_wire $(BUILD)/test_msg $(BUILD)/wls-wm-msg
	./$(BUILD)/test_core
	./$(BUILD)/test_wire
	./$(BUILD)/test_msg

SOAK_SANITIZE := -fsanitize=address,undefined -fno-omit-frame-pointer

# High-iteration ASan + UBSan + LSan soak & stress test suite
$(BUILD)/test_core_soak: tests/test_core.c $(TEST_COMMON_SRCS) $(PROTO_OBJS) $(SRC)/server.h $(PROTO_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) $(SOAK_SANITIZE) tests/test_core.c $(TEST_COMMON_SRCS) $(PROTO_OBJS) -lwayland-server -lxkbcommon -lm -o $@

$(BUILD)/test_soak: tests/test_soak.c $(TEST_COMMON_SRCS) $(PROTO_OBJS) $(SRC)/server.h $(PROTO_HDRS) $(BUILD)/ext-session-lock-v1-client-protocol.h $(BUILD)/wlr-screencopy-unstable-v1-client-protocol.h | $(BUILD)
	$(CC) $(ALL_CFLAGS) $(SOAK_SANITIZE) tests/test_soak.c $(TEST_COMMON_SRCS) $(PROTO_OBJS) -lwayland-server -lwayland-client -lxkbcommon -lm -o $@

$(BUILD)/test_wire_soak: tests/test_wire.c $(WIRE_SRCS) $(PROTO_OBJS) $(SRC)/server.h $(PROTO_HDRS) $(WIRE_CLIENT_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) $(SOAK_SANITIZE) tests/test_wire.c $(WIRE_SRCS) $(PROTO_OBJS) -lwayland-server -lwayland-client -lxkbcommon -ldrm -lm -o $@

soak: $(BUILD)/test_core_soak $(BUILD)/test_soak $(BUILD)/test_wire_soak
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ./$(BUILD)/test_core_soak
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ./$(BUILD)/test_soak
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ./$(BUILD)/test_wire_soak

# Reproducible micro-benchmark suite (compiled with -O2, zero extra dependencies)
$(BUILD)/bench: tests/bench.c $(TEST_COMMON_SRCS) $(PROTO_OBJS) $(SRC)/server.h $(PROTO_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) tests/bench.c $(TEST_COMMON_SRCS) $(PROTO_OBJS) -lwayland-server -lxkbcommon -lm -o $@

bench: $(BUILD)/bench
	./$(BUILD)/bench

install: all
	install -Dm755 $(BUILD)/wls-wm $(DESTDIR)$(PREFIX)/bin/wls-wm
	install -Dm755 $(BUILD)/wls-wm-msg $(DESTDIR)$(PREFIX)/bin/wls-wm-msg
	install -Dm755 extra/wls-theme $(DESTDIR)$(PREFIX)/bin/wls-theme
	install -Dm755 extra/wls-window-switcher $(DESTDIR)$(PREFIX)/bin/wls-window-switcher
	install -Dm755 extra/wls-doctor $(DESTDIR)$(PREFIX)/bin/wls-doctor
	install -Dm644 extra/wls-wm.1 $(DESTDIR)$(PREFIX)/share/man/man1/wls-wm.1
	install -Dm644 extra/wls-wm-msg.1 $(DESTDIR)$(PREFIX)/share/man/man1/wls-wm-msg.1
	install -Dm644 extra/wls-wm.desktop $(DESTDIR)$(PREFIX)/share/wayland-sessions/wls-wm.desktop
	install -Dm644 config.conf $(DESTDIR)$(PREFIX)/share/wls-wm/config.conf
	install -Dm644 config.tty.conf $(DESTDIR)$(PREFIX)/share/wls-wm/config.tty.conf
	install -Dm644 config.macbook.conf $(DESTDIR)$(PREFIX)/share/wls-wm/config.macbook.conf
	install -Dm644 config.nested.conf $(DESTDIR)$(PREFIX)/share/wls-wm/config.nested.conf
	install -Dm644 LICENSE $(DESTDIR)$(PREFIX)/share/licenses/wls-wm/LICENSE

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/wls-wm \
	      $(DESTDIR)$(PREFIX)/bin/wls-wm-msg \
	      $(DESTDIR)$(PREFIX)/bin/wls-theme \
	      $(DESTDIR)$(PREFIX)/bin/wls-window-switcher \
	      $(DESTDIR)$(PREFIX)/bin/wls-doctor \
	      $(DESTDIR)$(PREFIX)/share/man/man1/wls-wm.1 \
	      $(DESTDIR)$(PREFIX)/share/man/man1/wls-wm-msg.1 \
	      $(DESTDIR)$(PREFIX)/share/wayland-sessions/wls-wm.desktop \
	      $(DESTDIR)$(PREFIX)/share/wls-wm/config.conf \
	      $(DESTDIR)$(PREFIX)/share/wls-wm/config.tty.conf \
	      $(DESTDIR)$(PREFIX)/share/wls-wm/config.macbook.conf \
	      $(DESTDIR)$(PREFIX)/share/wls-wm/config.nested.conf \
	      $(DESTDIR)$(PREFIX)/share/licenses/wls-wm/LICENSE
	rmdir --ignore-fail-on-non-empty $(DESTDIR)$(PREFIX)/share/wls-wm 2>/dev/null || true
	rmdir --ignore-fail-on-non-empty $(DESTDIR)$(PREFIX)/share/licenses/wls-wm 2>/dev/null || true

clean:
	rm -rf $(BUILD)
