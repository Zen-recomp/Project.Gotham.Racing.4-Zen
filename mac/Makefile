# Build with Apple's command line tools alone.  usage: make -f mac/Makefile -j4   (run mac/setup.sh first: it links the disc and the SDK)
ROOT := $(abspath $(dir $(abspath $(lastword $(MAKEFILE_LIST))))/..)
# The sources: pgr4 for the disc alone, pgr4_update2 (made by mac/setup.sh) for the game with title update 2.
D    ?= $(ROOT)/pgr4
OUT  ?= mac
SDK  ?= $(ROOT)/tools/rexglue-mac/mac-arm64
# Built by mac/ffmpeg.sh: only what the disc's songs need.
FFMPEG ?= $(ROOT)/tools/ffmpeg-mac
G    := $(D)/generated/default
O    := $(ROOT)/pgr4/out/$(OUT)
BIN  := $(O)/Release
OPT  ?= -O3
# Independent load-checkup switches (set to 0 to A/B benchmark against baseline):
#   PGR4_MCPU=0             -> generic -march=armv8-a instead of -mcpu=apple-m1
#   PGR4_OPT_STACK=0        -> keep volatile on REX_STACK_LOAD_U* / REX_STACK_STORE_U*
#   PGR4_OPT_FLUSH=0        -> keep dead ctx.fpscr flush-mode checks and msr fpcr writes
#   PGR4_OPT_PHYS_BASE=0    -> compute REX_PHYS_HOST_OFFSET on (reg + imm) per access
#   PGR4_OPT_DIRECT_CALLS=0 -> keep weak,noinline thunks on unhooked functions
#   PGR4_LTO=0              -> disable ThinLTO cross-TU inlining
PGR4_MCPU             ?= 1
PGR4_OPT_STACK        ?= 1
PGR4_OPT_FLUSH        ?= 1
PGR4_OPT_PHYS_BASE    ?= 1
PGR4_OPT_DIRECT_CALLS ?= 1
PGR4_LTO              ?= 1
CPU_FLAG := $(if $(filter 0,$(PGR4_MCPU)),-march=armv8-a,-mcpu=apple-m1)
OPT_DEFS := -DPGR4_OPT_STACK=$(PGR4_OPT_STACK) -DPGR4_OPT_FLUSH=$(PGR4_OPT_FLUSH) \
            -DPGR4_OPT_PHYS_BASE=$(PGR4_OPT_PHYS_BASE) -DPGR4_OPT_DIRECT_CALLS=$(PGR4_OPT_DIRECT_CALLS)
# PGO=generate builds a game that records which code is hot while it runs; PGO=<file> uses the recording.
PGO  ?=
ifeq ($(PGO),generate)
PROF := -fprofile-instr-generate
LTO_FLAG :=
LTO_LINK :=
else
ifneq ($(PGO),)
PROF := -fprofile-instr-use=$(abspath $(PGO)) -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-backend-plugin
endif
LTO_FLAG := $(if $(filter 0,$(PGR4_LTO)),,-flto=thin)
LTO_LINK := $(if $(filter 0,$(PGR4_LTO)),,-flto=thin -Wl,-cache_path_lto,$(O)/lto-cache)
endif
BASE := -arch arm64 $(CPU_FLAG) -mmacosx-version-min=14.0 $(OPT) -DNDEBUG $(OPT_DEFS) $(PROF)
CXXF := $(BASE) -std=gnu++23 -fexperimental-library -DREX_PHYSICAL_OFFSET_IN_CODE=1 \
  '-DIMGUI_USER_CONFIG="rex/ui/imgui_config.h"' '-DREXGLUE_BUILD_CONFIG="Release"' -isystem $(SDK)/include \
  -DPGR4_METAL=1 -I$(D) -I$(D)/src -I$(G)
GENF := $(CXXF) -g0 -fasynchronous-unwind-tables -w
# Startup registration runs once at launch: keep it out of PGO and LTO so it builds in ~1s.
REGF := -arch arm64 $(CPU_FLAG) -mmacosx-version-min=14.0 -O1 -DNDEBUG $(OPT_DEFS) \
  -std=gnu++23 -fexperimental-library -DREX_PHYSICAL_OFFSET_IN_CODE=1 \
  '-DIMGUI_USER_CONFIG="rex/ui/imgui_config.h"' '-DREXGLUE_BUILD_CONFIG="Release"' -isystem $(SDK)/include \
  -DPGR4_METAL=1 -I$(D) -I$(D)/src -I$(G) -g0 -w

GEN  := $(patsubst $(G)/%.cpp,$(O)/gen/%.o,$(wildcard $(G)/*.cpp))
HOST := $(patsubst %,$(O)/host/%.o,main pgr4_hooks gfx_hooks guest_state live frame_time player_name settings menu menu_ui overlay_convert music song_decoder)
RND  := $(patsubst %,$(O)/render/%.o,shader/translate metal/metal_textures metal/metal_resolve metal/metal_pipelines metal/metal_overlay metal/metal_backend \
  metal/core/texture_layout metal/core/primitive_conv metal/core/pipeline_state metal/core/rt_tracker metal/core/hd_hash metal/core/hd_pack)
DEP  := $(GEN:.o=.d) $(HOST:.o=.d) $(RND:.o=.d)
LIBS := rexbase rexppc rexkernel rexxam rexxbdm rexapp
RUN  := $(LIBS) rexfilesystem rexapu rexhid rexui rexgpu rexgpu-xenos-null rexgpu-xenos-vulkan rexapu-sdl3 rexhid-sdl3 rexui-sdl3

.PHONY: all codegen
all: $(BIN)/pgr4
	@for l in $(RUN); do cp -c -f $(SDK)/lib/lib$$l.dylib $(BIN)/ 2>/dev/null || cp -f $(SDK)/lib/lib$$l.dylib $(BIN)/; done
	@cp -f $(SDK)/lib/libSDL3.0.dylib $(BIN)/
	@mkdir -p $(BIN)/vulkan/lib $(BIN)/vulkan/share/vulkan/icd.d
	@cp -f $(SDK)/lib/libMoltenVK.dylib $(BIN)/vulkan/lib/ && cp -f $(SDK)/share/vulkan/icd.d/MoltenVK_icd.json $(BIN)/vulkan/share/vulkan/icd.d/
	@echo built $(BIN)/pgr4

codegen:
	cd $(D) && $(SDK)/bin/rexglue codegen pgr4_manifest.toml
	python3 -I $(ROOT)/tools/patch_codegen_opt.py $(D)/generated
	python3 -I $(ROOT)/tools/patch_reservations.py $(D)/generated $(D)/src/rex_resv.h

$(O)/pch.pch: $(G)/pgr4_pch.h $(D)/src/rex_resv.h
	@mkdir -p $(O)/gen $(O)/host $(O)/lto-cache $(BIN)
	clang++ $(GENF) $(LTO_FLAG) -x c++-header $< -o $@
$(O)/gen/pgr4_register.o $(O)/gen/pgr4_init.o: $(O)/gen/%.o: $(G)/%.cpp
	@mkdir -p $(O)/gen
	@clang++ $(REGF) -MMD -MP -c $< -o $@ && echo $*
$(O)/gen/%.o: $(G)/%.cpp $(O)/pch.pch
	@clang++ $(GENF) $(LTO_FLAG) -include-pch $(O)/pch.pch -MMD -MP -c $< -o $@ && echo $*
$(O)/host/song_decoder.o: $(D)/src/song_decoder.cpp
	@mkdir -p $(dir $@)
	clang++ $(BASE) $(LTO_FLAG) -std=c++20 -isystem $(FFMPEG)/include -MMD -MP -c $< -o $@
$(O)/host/%.o: $(D)/src/%.cpp $(O)/pch.pch
	clang++ $(CXXF) $(LTO_FLAG) -MMD -MP -c $< -o $@
$(O)/host/alloc.o: $(SDK)/lib/cmake/rexglue/rexglue_host_alloc_stub.cpp $(O)/pch.pch
	clang++ $(CXXF) -c $< -o $@
$(O)/render/%.o: $(ROOT)/render/%.cpp
	@mkdir -p $(dir $@)
	clang++ $(BASE) $(LTO_FLAG) -std=c++20 -I$(ROOT)/render -I$(ROOT)/render/metal -MMD -MP -c $< -o $@
$(O)/render/%.o: $(ROOT)/render/%.mm
	@mkdir -p $(dir $@)
	clang++ $(BASE) -std=c++20 -fobjc-arc -I$(ROOT)/render -I$(ROOT)/render/metal -MMD -MP -c $< -o $@
$(BIN)/pgr4: $(GEN) $(HOST) $(O)/host/alloc.o $(RND)
	@mkdir -p $(O)/lto-cache $(BIN)
	clang++ $(BASE) $(LTO_LINK) $^ -L$(SDK)/lib $(LIBS:%=-l%) $(SDK)/lib/librexxenos.a $(patsubst %,$(FFMPEG)/lib/lib%.a,avformat avcodec swresample avutil) -liconv -framework Metal -framework MetalFX -framework QuartzCore -framework Foundation -Wl,-rpath,@executable_path -o $@

-include $(DEP)
