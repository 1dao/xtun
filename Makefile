# Default to eight jobs, preserving explicit -j/--jobs and parent jobservers.
ifeq ($(MAKELEVEL),0)
ifeq ($(filter -j% --jobs% --jobserver%,$(MAKEFLAGS)),)
MAKEFLAGS += -j8
endif
endif

# One outer invocation waits for every requested goal before cleanup, so
# `make all gui test` cannot remove objects while another target uses them.
ifneq ($(XTUN_BUILD_INNER),1)
.DEFAULT_GOAL := all
.PHONY: $(if $(MAKECMDGOALS),$(MAKECMDGOALS),all) _build
$(if $(MAKECMDGOALS),$(MAKECMDGOALS),all): _build
_build:
	+$(MAKE) XTUN_BUILD_INNER=1 $(if $(MAKECMDGOALS),$(MAKECMDGOALS),all)
	+$(MAKE) XTUN_BUILD_INNER=1 clean-intermediates
else

XNET_ROOT ?= core
.DEFAULT_GOAL := all
BIN_DIR ?= bin
CC = gcc
AR = ar
CPPFLAGS += -I$(XNET_ROOT) -I$(XNET_ROOT)/3rd/mbedtls3/include -Isrc -DXNET_WITH_UDP=1 -DXMACRO_USE_RPMALLOC=0
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -MMD -MP
ifeq ($(OS),Windows_NT)
EXT = .exe
BUILD ?= build
LDFLAGS += -static
LDLIBS += -lws2_32 -lbcrypt -ladvapi32 -liphlpapi -lwinmm
else
ifeq ($(shell uname -s),Darwin)
CC = clang
BUILD ?= build/macos
LDLIBS += -framework SystemConfiguration -framework CoreFoundation
PLATFORM_TEST = $(BIN_DIR)/platform_macos_test
MAC_GUI_TEST = $(BIN_DIR)/gui_macos_test
XUI_LIB = 3rd/xui/bin/libxui_window.a
XUI_FRAMEWORKS = -framework AppKit -framework MetalKit -framework Metal -framework CoreText \
	-framework CoreGraphics -framework ImageIO -framework QuartzCore
$(BIN_DIR)/platform_macos_test: tests/platform_macos_test.c src/platform.c src/mac_routes.inl src/xtun.h
	@mkdir -p $(BIN_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@
else
BUILD ?= build/linux
endif
LDLIBS += -lpthread -lm
endif
MBED_SRCS := $(wildcard $(XNET_ROOT)/3rd/mbedtls3/library/*.c)
MBED_OBJS := $(patsubst $(XNET_ROOT)/3rd/mbedtls3/library/%.c,$(BUILD)/mbed/%.o,$(MBED_SRCS))
CORE_NAMES := xargs xudp xpoll xsock xlog xdaemon
CORE_OBJS := $(addprefix $(BUILD)/core/,$(addsuffix .o,$(CORE_NAMES)))
ifneq ($(OS),Windows_NT)
# Compile and link with the target toolchain, including for cross builds.
XUDP_HAVE_RECVMMSG := $(shell printf '%s\n' 'int main(void) { struct mmsghdr m = {0}; return recvmmsg(-1, &m, 1, MSG_DONTWAIT, 0); }' | $(CC) $(CPPFLAGS) $(CFLAGS) -include sys/socket.h -D_GNU_SOURCE -Werror=implicit-function-declaration -MF /dev/null -x c - $(LDFLAGS) $(LDLIBS) -o /dev/null 2>/dev/null && echo 1 || echo 0)
$(BUILD)/core/xudp.o: CPPFLAGS += -DXUDP_HAVE_RECVMMSG=$(XUDP_HAVE_RECVMMSG)
endif
# GCC 4.8 advertises C11 in gnu11 mode but lacks _Thread_local. Compile
# xlog as GNU C99 so its existing GNU __thread fallback is selected.
# override also applies when RPM supplies CFLAGS on the command line.
$(BUILD)/core/xlog.o: override CFLAGS += -std=gnu99
APP_OBJS := $(addprefix $(BUILD)/app/,$(addsuffix .o,main config tunnel platform xdtls))
TEST_APP_OBJS := $(filter-out $(BUILD)/app/main.o,$(APP_OBJS))
.PHONY: all test clean gui xui clean-intermediates
all: $(BIN_DIR)/xtun$(EXT)
ifeq ($(OS),Windows_NT)
PLATFORM_TEST = $(BIN_DIR)/platform_windows_test.exe
WINTUN_RESOURCE = $(BUILD)/ui/wintun.o
.PHONY: prepare-wintun
prepare-wintun:
	powershell -NoProfile -ExecutionPolicy Bypass -File tools/get_wintun.ps1
$(WINTUN_RESOURCE): src/wintun.rc prepare-wintun
	@mkdir -p $(BUILD)/ui
	"$(WINDRES)" -J rc -O coff -I3rd/dll -i src/wintun.rc -o $@
$(BIN_DIR)/platform_windows_test.exe: tests/platform_windows_test.c src/platform.c src/xtun.h $(CORE_OBJS) $(WINTUN_RESOURCE)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $< $(CORE_OBJS) $(WINTUN_RESOURCE) $(LDLIBS) -o $@
endif
test: $(BIN_DIR)/dtls_test$(EXT) $(BIN_DIR)/arq_test$(EXT) $(PLATFORM_TEST) $(MAC_GUI_TEST)
	./$(BIN_DIR)/dtls_test$(EXT)
	./$(BIN_DIR)/arq_test$(EXT)
ifneq ($(PLATFORM_TEST),)
	./$(PLATFORM_TEST)
endif
ifneq ($(MAC_GUI_TEST),)
	./$(MAC_GUI_TEST)
endif
$(BUILD)/mbed/%.o: $(XNET_ROOT)/3rd/mbedtls3/library/%.c
	@mkdir -p $(BUILD)/mbed
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
$(BUILD)/core/%.o: $(XNET_ROOT)/%.c
	@mkdir -p $(BUILD)/core
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
$(BUILD)/app/%.o: src/%.c
	@mkdir -p $(BUILD)/app
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
$(BUILD)/mbedtls.a: $(MBED_OBJS)
	$(AR) rcs $@ $^
$(BIN_DIR)/dtls_test$(EXT): tests/dtls_test.c src/xtun.h $(TEST_APP_OBJS) $(CORE_OBJS) $(BUILD)/mbedtls.a
	@mkdir -p $(BIN_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $< $(TEST_APP_OBJS) $(CORE_OBJS) $(BUILD)/mbedtls.a $(LDLIBS) -o $@
$(BIN_DIR)/arq_test$(EXT): tests/arq_test.c src/tunnel.c src/xtun.h $(TEST_APP_OBJS) $(CORE_OBJS) $(BUILD)/mbedtls.a
	@mkdir -p $(BIN_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $< $(filter-out $(BUILD)/app/tunnel.o,$(TEST_APP_OBJS)) $(CORE_OBJS) $(BUILD)/mbedtls.a $(LDLIBS) -o $@
$(BIN_DIR)/xtun$(EXT): $(APP_OBJS) $(CORE_OBJS) $(BUILD)/mbedtls.a $(WINTUN_RESOURCE)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) $(APP_OBJS) $(CORE_OBJS) $(BUILD)/mbedtls.a $(WINTUN_RESOURCE) $(LDLIBS) -o $@
-include $(wildcard $(BUILD)/core/*.d $(BUILD)/app/*.d $(BUILD)/mbed/*.d $(BUILD)/ui/*.d)
ifeq ($(OS),Windows_NT)
# Match the compiler's resource tool, even when clang64 precedes mingw64 in PATH.
CC_TOOL_PATH := $(shell command -v $(CC))
WINDRES ?= $(dir $(CC_TOOL_PATH))windres
$(BUILD)/ui/xtun-main.o: src/main.c src/config.h src/xtun.h
	@mkdir -p $(BUILD)/ui
	$(CC) $(CPPFLAGS) $(CFLAGS) -Dmain=xt_cli_main -c $< -o $@
.PHONY: xui-lib
gui xui: $(BIN_DIR)/xtun_xui.exe
xui-lib:
	$(MAKE) -C 3rd/xui bin/mingw/libxui_window.a
$(BUILD)/ui/xui.o: ui/xui.rc ui/xtun.layout.json ui/xui.manifest ui/xtun.ico Makefile
	@mkdir -p $(BUILD)/ui
	"$(WINDRES)" -J rc -O coff -Iui -i ui/xui.rc -o $@
$(BIN_DIR)/xtun_xui.exe: xui-lib ui/client.c ui/process.c ui/tray.c ui/client_config.c $(BUILD)/ui/xtun-main.o $(TEST_APP_OBJS) $(CORE_OBJS) $(BUILD)/mbedtls.a $(WINTUN_RESOURCE) $(BUILD)/ui/xui.o
	@mkdir -p $(BIN_DIR)
	$(CC) $(CPPFLAGS) $(filter-out -MMD -MP,$(CFLAGS)) $(LDFLAGS) -I3rd/xui -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -mwindows $(filter %.c %.o %.a,$^) 3rd/xui/bin/mingw/libxui_window.a -ld3d11 -ldxgi -ld2d1 -ldwrite -lshell32 -lgdi32 -lcomctl32 -ldwmapi -lole32 -luuid -lwindowscodecs $(LDLIBS) -o $@
else ifeq ($(shell uname -s),Darwin)
.PHONY: xui-lib
xui-lib:
	$(MAKE) -C 3rd/xui window
$(MAC_GUI_TEST): tests/gui_macos_test.m ui/client_config_mac.m $(BUILD)/ui/process_mac.o $(BUILD)/app/config.o $(CORE_OBJS)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -fobjc-arc $< $(filter %.o,$^) -framework AppKit $(LDLIBS) -o $@
MAC_GUI_OBJS = $(BUILD)/ui/xtun-main.o $(BUILD)/ui/client.o $(BUILD)/ui/process_mac.o \
	$(BUILD)/ui/tray_mac.o $(BUILD)/ui/client_config_mac.o $(BUILD)/ui/layout_data.o
$(BUILD)/ui/xtun-main.o: src/main.c src/config.h src/xtun.h
	@mkdir -p $(BUILD)/ui
	$(CC) $(CPPFLAGS) $(CFLAGS) -Dmain=xt_cli_main -c $< -o $@
$(BUILD)/ui/%.o: ui/%.c
	@mkdir -p $(BUILD)/ui
	$(CC) $(CPPFLAGS) $(CFLAGS) -I3rd/xui -c $< -o $@
$(BUILD)/ui/%.o: ui/%.m
	@mkdir -p $(BUILD)/ui
	$(CC) $(CPPFLAGS) $(CFLAGS) -I3rd/xui -fobjc-arc -c $< -o $@
$(BUILD)/ui/client.o: ui/client.c ui/client_xui.inl ui/client_xui_mac.inl ui/process.h ui/tray.h ui/client_config.h
	@mkdir -p $(BUILD)/ui
	$(CC) $(CPPFLAGS) $(CFLAGS) -I3rd/xui -x objective-c -fobjc-arc -c $< -o $@
$(BUILD)/ui/layout_data.c: ui/xtun.layout.json
	@mkdir -p $(BUILD)/ui
	/usr/bin/xxd -i -n xtun_layout_json $< > $@
$(BUILD)/ui/layout_data.o: $(BUILD)/ui/layout_data.c
	@mkdir -p $(BUILD)/ui
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
gui xui: $(BIN_DIR)/xtun_xui
$(BIN_DIR)/xtun_xui: xui-lib $(MAC_GUI_OBJS) $(TEST_APP_OBJS) $(CORE_OBJS) $(BUILD)/mbedtls.a
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) $(MAC_GUI_OBJS) $(TEST_APP_OBJS) $(CORE_OBJS) $(BUILD)/mbedtls.a $(XUI_LIB) $(XUI_FRAMEWORKS) $(LDLIBS) -o $@
else
gui xui:
	@echo "The XTun GUI is available on Windows and macOS." && exit 1
endif
clean:
	$(RM) $(BIN_DIR)/platform_macos_test $(BIN_DIR)/gui_macos_test
	$(RM) $(BUILD)/core/*.o $(BUILD)/core/*.d $(BUILD)/app/*.o $(BUILD)/app/*.d $(BUILD)/mbed/*.o $(BUILD)/mbed/*.d $(BUILD)/mbedtls.a $(BIN_DIR)/xtun$(EXT) $(BIN_DIR)/dtls_test$(EXT) $(BIN_DIR)/arq_test$(EXT)
ifneq ($(OS),Windows_NT)
	$(RM) $(BIN_DIR)/xtun_xui
	$(RM) $(BUILD)/ui/*.o $(BUILD)/ui/*.d $(BUILD)/ui/layout_data.c
endif
ifeq ($(OS),Windows_NT)
	$(RM) $(BIN_DIR)/xtun_xui.exe $(BIN_DIR)/platform_windows_test.exe
	$(RM) $(BUILD)/ui/xui.o $(BUILD)/ui/xtun-main.o $(BUILD)/ui/xtun-main.d
endif
clean-intermediates:
	$(RM) $(BIN_DIR)/platform_macos_test.d $(BIN_DIR)/gui_macos_test.d
	$(RM) $(BIN_DIR)/xtun.d $(BIN_DIR)/dtls_test.d $(BIN_DIR)/arq_test.d $(BIN_DIR)/platform_windows_test.d
ifeq ($(OS),Windows_NT)
	$(RM) $(BIN_DIR)/xtun.exp $(BIN_DIR)/xtun.lib $(BIN_DIR)/xtun.ilk $(BIN_DIR)/xtun_xui.exp $(BIN_DIR)/xtun_xui.lib $(BIN_DIR)/xtun_xui.ilk
	powershell -NoProfile -Command "Get-ChildItem -LiteralPath '$(BUILD)' -Force | Remove-Item -Recurse -Force -ErrorAction Stop"
else
	$(RM) -r $(BUILD)/* $(BUILD)/.[!.]* $(BUILD)/..?*
endif
endif # XTUN_BUILD_INNER
