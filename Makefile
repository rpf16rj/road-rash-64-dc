# Sega Dreamcast KallistiOS Makefile for Road Rash 64 (Optimized Build)

TARGET = roadrash64.elf
CDI_TARGET = roadrash64.cdi

include $(KOS_BASE)/Makefile.rules

RECOMP_C_SRCS := $(wildcard RecompiledFuncs/*.c)
RECOMP_CXX_SRCS := $(wildcard RecompiledFuncs/*.cpp)

RECOMP_C_OBJS := $(patsubst %.c,build/%.o,$(RECOMP_C_SRCS))
RECOMP_CXX_OBJS := $(patsubst %.cpp,build/%.o,$(RECOMP_CXX_SRCS))

ENGINE_OBJS := \
	build/src/dc_gfx_pvr.o \
	build/src/dc_rsp_audio.o \
	build/src/dc_aica_synth.o \
	build/src/dc_pfs.o build/src/dc_menu.o build/src/dc_cheats.o \
	build/src/dc_crash.o \
	build/src/dc_runtime.o

OBJS := $(ENGINE_OBJS) $(RECOMP_C_OBJS) $(RECOMP_CXX_OBJS)

INC_FLAGS := -Iinclude -IRecompiledFuncs

RECOMP_CFLAGS := -O2 -fno-strict-aliasing -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-label -Wno-implicit-function-declaration $(INC_FLAGS)
# Optional renderer trace, e.g. GFX_DEBUG=-DDC_GFX_DEBUG_EVERY=400 (logs display list number N over serial)
GFX_DEBUG ?=
ENGINE_CFLAGS := -O3 -funroll-loops -fno-strict-aliasing -ffast-math $(GFX_DEBUG) $(INC_FLAGS)
ENGINE_CXXFLAGS := -O3 -funroll-loops -std=gnu++20 -fno-strict-aliasing -Wno-unused-variable $(GFX_DEBUG) $(INC_FLAGS)

all: $(TARGET)

# Every object reads the RDRAM size and memory macros from recomp.h: rebuild all when it changes.
$(OBJS): include/recomp.h

build/RecompiledFuncs/%.o: RecompiledFuncs/%.c
	@mkdir -p $(dir $@)
	kos-cc $(RECOMP_CFLAGS) -c $< -o $@

build/RecompiledFuncs/%.o: RecompiledFuncs/%.cpp
	@mkdir -p $(dir $@)
	kos-c++ -O2 -std=gnu++20 -fno-strict-aliasing $(INC_FLAGS) -c $< -o $@

build/src/dc_gfx_pvr.o: src/dc_gfx_pvr.c src/dc_notice.h src/dc_notice_img.h
	@mkdir -p $(dir $@)
	kos-cc $(ENGINE_CFLAGS) -c $< -o $@

# The VMU screen is a generated header: rebuild the runtime when it changes.
build/src/dc_runtime.o: src/dc_vmu_art.h

build/src/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	kos-c++ $(ENGINE_CXXFLAGS) -c $< -o $@

build/rsp/aspMain.o: rsp/aspMain.cpp
	@mkdir -p $(dir $@)
	kos-c++ $(ENGINE_CXXFLAGS) -funroll-loops -Wno-format -Wno-sign-compare -Wno-parentheses -c $< -o $@

$(TARGET): $(OBJS)
	kos-c++ -o $(TARGET) $(OBJS) -lm
	$(KOS_STRIP) $(TARGET) -o roadrash64_stripped.elf

clean:
	rm -rf build $(TARGET) roadrash64_stripped.elf $(CDI_TARGET)

.PHONY: all clean
