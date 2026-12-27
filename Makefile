# Ambience - procedural screensaver (Linux XScreenSaver hack + Windows .scr)
#
# The animation is generated entirely in code (common/ambigen.h); no video
# files are embedded or required, either at build time or at run time.
#
# Requirements:
#   Linux:   gcc, pkg-config, X11 + Xext development files
#   Windows: MinGW-w64 cross toolchain (x86_64 and i686) + windres
#
# Targets:
#   make            build everything (build/ambience, build/Ambience.scr, build/Ambience32.scr)
#   make linux      build build/ambience
#   make windows    build Ambience.scr (64-bit) and Ambience32.scr (32-bit)
#   make windows64  build build/Ambience.scr
#   make windows32  build build/Ambience32.scr
#   make clean      remove build/

CC ?= gcc
PKG_CONFIG ?= pkg-config
MINGW64 ?= x86_64-w64-mingw32-
MINGW32 ?= i686-w64-mingw32-
STRIP ?= strip

BUILD := build
OBJ := $(BUILD)/obj

LINUX_PKGS := x11 xext
LINUX_CFLAGS := -O2 -Wall -Wextra -std=gnu11 -Icommon $(shell $(PKG_CONFIG) --cflags $(LINUX_PKGS))
LINUX_LIBS := $(shell $(PKG_CONFIG) --libs $(LINUX_PKGS)) -lm

# -Os + gc-sections keeps the statically linked .scr tiny (a few tens of KB).
WIN_CXXFLAGS := -std=c++17 -Os -Wall -Wextra -mwindows -s -static \
                -static-libgcc -static-libstdc++ -ffunction-sections -fdata-sections \
                -fno-exceptions -fno-rtti -fno-ident -Icommon -Iwindows
WIN_LDFLAGS := -Wl,--gc-sections -Wl,--build-id=none
WIN_LIBS := -ladvapi32 -lgdi32 -luser32 -lshell32

LINUX := $(BUILD)/ambience
WIN64 := $(BUILD)/Ambience.scr
WIN32 := $(BUILD)/Ambience32.scr

WIN_RES_DEPS := windows/ambience.rc windows/resource.h windows/ambience.manifest \
                windows/ambience.ico

.PHONY: all linux windows windows64 windows32 clean
all: linux windows

linux: $(LINUX)
windows: $(WIN64) $(WIN32)
windows64: $(WIN64)
windows32: $(WIN32)

$(BUILD) $(OBJ):
	mkdir -p $@

$(OBJ)/linux_ambience.o: linux/ambience.c common/ambigen.h | $(OBJ)
	$(CC) $(LINUX_CFLAGS) -c $< -o $@

$(LINUX): $(OBJ)/linux_ambience.o | $(BUILD)
	$(CC) -o $@ $< $(LINUX_LIBS)
	$(STRIP) -s $@

$(OBJ)/ambience_res64.o: $(WIN_RES_DEPS) | $(OBJ)
	$(MINGW64)windres -I windows -i windows/ambience.rc -o $@ -O coff

$(OBJ)/ambience_res32.o: $(WIN_RES_DEPS) | $(OBJ)
	$(MINGW32)windres -I windows -i windows/ambience.rc -o $@ -O coff

$(WIN64): windows/ambience.cpp common/ambigen.h $(OBJ)/ambience_res64.o | $(BUILD)
	$(MINGW64)g++ $(WIN_CXXFLAGS) windows/ambience.cpp $(OBJ)/ambience_res64.o -o $@ $(WIN_LDFLAGS) $(WIN_LIBS)

$(WIN32): windows/ambience.cpp common/ambigen.h $(OBJ)/ambience_res32.o | $(BUILD)
	$(MINGW32)g++ $(WIN_CXXFLAGS) windows/ambience.cpp $(OBJ)/ambience_res32.o -o $@ $(WIN_LDFLAGS) $(WIN_LIBS)

clean:
	rm -rf $(BUILD)
