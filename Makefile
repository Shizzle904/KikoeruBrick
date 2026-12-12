CROSS_COMPILE ?= $(shell ls /opt/*/bin/*-gcc 2>/dev/null | head -n1 | sed 's/gcc$$//')
CC      = $(CROSS_COMPILE)gcc
CXX     = $(CROSS_COMPILE)g++
STRIP   = $(CROSS_COMPILE)strip
SYSROOT ?= $(shell $(CC) -print-sysroot)
PREFIX  ?= /work/build/deps/install
HOST_CC ?= gcc

OBJ_DIR = build/obj

CFLAGS  = -std=c99 -O2 -ffunction-sections -fdata-sections \
          -Wall -Wextra -Wno-unused-parameter -pthread -D_REENTRANT \
          -I$(SYSROOT)/usr/include/SDL2 -I$(PREFIX)/include $(EXTRA_CFLAGS)

CXXFLAGS = -std=c++14 -O2 -ffunction-sections -fdata-sections \
           -fno-exceptions -fno-rtti -DR8B_PFFFT_DOUBLE=1 \
           -Wall -Wextra -Wno-unused-parameter -pthread -D_REENTRANT \
           -I$(PREFIX)/include -I$(PREFIX)/include/r8brain $(EXTRA_CFLAGS)

LDFLAGS_ALL = -Wl,--gc-sections -L$(PREFIX)/lib $(LDFLAGS)
LIBS    = -lsoxr -lr8brain -lSDL2_ttf -lSDL2 -lm -lpthread -ldl -static-libstdc++ -static-libgcc

C_SRCS = src/main.c src/platform.c src/ui_gfx.c src/ui_opt_popup.c src/scr_hw.c \
         src/http.c src/kikoeru.c src/engine.c src/download.c src/usbaudio_link.c src/cJSON.c \
         src/oversample/os_engine.c src/oversample/os_fft_core.c src/oversample/os_fir.c \
         src/oversample/os_char_filters.c src/oversample/os_fdl.c src/oversample/os_soxr.c \
         src/oversample/os_dsd.c src/oversample/os_limiter.c src/oversample/os_alsa_dsd.c src/oversample/os_usb_dsd.c

CXX_SRCS = src/oversample/os_r8brain.cpp

OBJS = $(patsubst src/%.c,$(OBJ_DIR)/%.o,$(C_SRCS)) \
       $(patsubst src/%.cpp,$(OBJ_DIR)/%.o,$(CXX_SRCS))

.PHONY: all clean

all: kikoeru

$(OBJ_DIR)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

kikoeru: $(OBJS)
	$(CXX) $(OBJS) -o $@ $(LDFLAGS_ALL) $(LIBS)
	$(STRIP) $@

test_api: src/test_api.c src/http.c src/kikoeru.c src/download.c src/cJSON.c src/http.h src/kikoeru.h src/download.h src/cJSON.h src/stb_image.h
	$(HOST_CC) -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter -pthread \
		src/test_api.c src/http.c src/kikoeru.c src/download.c src/cJSON.c -o $@ -lm -lpthread

clean:
	rm -rf $(OBJ_DIR) kikoeru test_api
