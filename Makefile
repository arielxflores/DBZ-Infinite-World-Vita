# Infinite World, recompiled. make host / make vita
GEN := gen-usa
RT := runtime
GEN_SRC := $(wildcard $(GEN)/code_*.c) $(GEN)/table.c
RT_COMMON := $(RT)/main.c $(RT)/kernel.c $(RT)/hw.c $(RT)/gs.c $(RT)/vif.c $(RT)/mmi.c $(RT)/vu0.c \
             $(RT)/iop.c $(RT)/cdimage.c $(RT)/pad.c $(RT)/mc.c $(RT)/cri.c $(RT)/ams.c $(RT)/audio.c $(RT)/ipu.c $(RT)/padscript.c $(RT)/movie.c $(RT)/hle_libc.c $(RT)/hle_skin.c $(RT)/hle_mesh.c $(RT)/wide.c $(RT)/upload_replace.c $(RT)/trace.c $(RT)/tasks.c $(RT)/plyworker.c $(RT)/qte.c $(RT)/tex_patch.c $(RT)/ux.c $(RT)/bars.c $(RT)/cheats.c $(RT)/hle_skel.c

HOST_DIR := build/host
HOST_CC := gcc
HOST_CFLAGS := -std=gnu11 -O1 -g -fno-strict-aliasing -I$(RT) -I$(GEN) -I$(RT)/gsref -DIW_GSREF -DIW_TRACK_PC -w -MMD -MP
HOST_EXTRA ?=
HOST_CFLAGS += $(HOST_EXTRA)
# (build 226) the recompiled code's sp-relative accesses unchecked (iwcpu.h LWs ...; gen made with emit.py --sp-names)
SP_RAW ?= 1
SP_RAW_FLAG := $(if $(filter 1,$(SP_RAW)),-DIW_SP_RAW)
HOST_CFLAGS += $(SP_RAW_FLAG)
HOST_OBJS := $(patsubst %.c,$(HOST_DIR)/%.o,$(GEN_SRC) $(RT_COMMON) $(RT)/plat_host.c $(RT)/selftest.c $(RT)/calltrace.c \
             $(RT)/gsref/gs_core.c $(RT)/gsref/gs_vu1.c $(RT)/gsref/gsref_shim.c $(RT)/gpu/gs_gles.c $(RT)/gpu/movie_gl.c $(GEN)/vu1_rec.c $(GEN)/vu1_native.c $(wildcard $(GEN)/vu1_native_p*.c) $(wildcard $(GEN)/vu1_words.c))

host: $(HOST_DIR)/iw
$(HOST_DIR)/iw: $(HOST_OBJS)
	$(HOST_CC) -Wl,--wrap=F_002383a0 -Wl,--wrap=F_00203470 -Wl,--wrap=F_0011def8 -Wl,--wrap=F_0011dd40 -Wl,--wrap=F_0027b450 -Wl,--wrap=F_0013b760 -Wl,--wrap=F_001281a0 -o $@ $^ -lEGL -lGLESv2 -lpthread -lm
$(HOST_DIR)/$(GEN)/%.o: $(GEN)/%.c $(RT)/iwcpu.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@
$(HOST_DIR)/%.o: %.c $(RT)/iwcpu.h $(RT)/rt.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

VITA_DIR := build/vita
VITASDK ?= /root/vita/sdk
VITA_CC := $(VITASDK)/bin/arm-vita-eabi-gcc
VITA_CFLAGS := -std=gnu11 -O2 -fno-strict-aliasing -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb \
               -I$(RT) -I$(GEN) -I$(RT)/gsref -DIW_GSREF -DPLATFORM_VITA -w -ffunction-sections -MMD -MP
VITA_CFLAGS += $(SP_RAW_FLAG)
# VITA_TC=clang: compiled with clang (as Grarak's MH3 port: 7x faster to build here, and its profile-guided
# optimization, VITA_PGO=file.profdata from the PC build's runs, make host-pgogen); linked by the SDK's gcc as before
VITA_TC ?= gcc
ifeq ($(VITA_TC),clang)
VITA_CLANG ?= clang-18
VITA_CC_C := $(VITA_CLANG) --target=armv7a-none-eabihf --sysroot=$(VITASDK)/arm-vita-eabi -fno-pic -fno-pie -D__vita__=1 -D__VITA__=1
VITA_CFLAGS += -Wno-everything
# (build 204) unaligned word loads and stores allowed (the Cortex-A9 and the Vita allow them on normal memory; GCC's
# default for ARMv7-A): clang's bare-metal target defaulted to strict alignment, so every memcpy of 4 or 8 bytes from
# an address it could not prove aligned (the game's ld / sd, ld32, the hashes' words) became byte loads and stores,
# 16 instructions for a 64-bit one
VITA_CFLAGS += -munaligned-access
ifneq ($(VITA_PGO),)
VITA_CFLAGS += -fprofile-instr-use=$(abspath $(VITA_PGO))
endif
# (build 205) VITA_PGO_GEN=1: an instrumented build for the profile (clang's -fprofile-instr-generate, no value
# profiles: the counts only), linked with LLVM's profile runtime for the Vita (VITA_PGO_RT, built by Grarak's
# psp2-tooling pgo/build-profile-rt.sh with the same clang); plat_vita.c writes ux0:data/iw/iw.profraw
VITA_PGO_RT ?= build/pgo-rt/libclang_rt.profile-vita.a
ifneq ($(VITA_PGO_GEN),)
VITA_CFLAGS += -fprofile-instr-generate -mllvm -enable-value-profiling=false -DIW_PGO_GEN
VITA_PGO_LINK := $(abspath $(VITA_PGO_RT)) -Wl,-z,nostart-stop-gc
endif
else
VITA_CC_C := $(VITA_CC)
endif
VITA_CFLAGS += $(VITA_EXTRA)
VITA_OBJS := $(patsubst %.c,$(VITA_DIR)/%.o,$(GEN_SRC) $(RT_COMMON) $(RT)/plat_vita.c $(RT)/vita/debugScreen.c \
             $(RT)/gsref/gs_core.c $(RT)/gsref/gs_vu1.c $(RT)/gsref/gsref_shim.c $(RT)/gpu/gs_gles.c $(RT)/gpu/movie_gl.c $(GEN)/vu1_rec.c $(GEN)/vu1_native.c $(wildcard $(GEN)/vu1_native_p*.c) $(wildcard $(GEN)/vu1_words.c))
# vitaGL built from source (same revision and flags as the SDK package, plus HAVE_SHARK_LOG=1 so shader compile
# errors reach glGetShaderInfoLog): tools/vitagl/build.sh puts it in build/vitagl; without it the SDK's copy is used
VITAGL_DIR := build/vitagl
VITA_LIBS := $(if $(wildcard $(VITAGL_DIR)/libvitaGL.a),-L$(VITAGL_DIR)) -lvitaGL -lvitashark -lSceShaccCgExt -lmathneon -ltaihen_stub -lSceShaccCg_stub \
             -lSceKernelDmacMgr_stub -lSceIme_stub -lSceDisplay_stub -lSceGxm_stub -lSceSysmodule_stub -lSceCtrl_stub -lSceCommonDialog_stub \
             -lSceAppUtil_stub -lSceAppMgr_stub -lScePower_stub -lSceKernelThreadMgr_stub -lSceLibKernel_stub \
             -lSceIofilemgr_stub -lSceAudio_stub -lSceAvPlayer_stub -lSceTouch_stub -lSceProcessmgr_stub -lstdc++ -lpthread -lz -lm -lc

vita: declcheck $(VITA_DIR)/iw.vpk
# (build 223) no block-scope function declarations in the runtime: clang's front-end PGO gives a function holding one
# entry count 0 from the profile, as if it never ran (tools/pgo/nestdecl.py lists them, hoistdecl.py moves them out)
declcheck:
	@d=$$(python3 tools/pgo/nestdecl.py $(RT)/*.c $(RT)/gsref/*.c $(RT)/gpu/*.c); if [ -n "$$d" ]; then echo "$$d"; echo "block-scope function declarations: move them to file scope (tools/pgo/hoistdecl.py)"; exit 1; fi
# (__sce_headroom: room between the code and data segments for what vita-elf-create appends to the code one)
# VITA_LD=lld (with VITA_TC=clang): linked by lld with tools/vita/ldscript-lld.ld, as MH3's port; VITA_LTO=1 adds
# ThinLTO (the objects are LLVM bitcode, optimised across files at the link, with the profile if VITA_PGO)
VITA_LD ?= gcc
VITA_GCCLIB := $(firstword $(wildcard $(VITASDK)/lib/gcc/arm-vita-eabi/*))
ifeq ($(VITA_LD),lld)
VITA_LINK = $(VITA_CLANG) --target=armv7a-none-eabihf --sysroot=$(VITASDK)/arm-vita-eabi -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb \
  -fuse-ld=lld -nostdlib -no-pie -Wl,-q -Wl,-z,nocopyreloc -Wl,-z,norelro -Wl,-z,max-page-size=4096 -Wl,--no-eh-frame-hdr \
  -Wl,--no-rosegment -Wl,--pic-veneer -Wl,--gc-sections -Wl,--wrap=memcpy,--wrap=memset,--wrap=memmove,--wrap=F_002383a0,--wrap=F_00203470,--wrap=F_0011def8,--wrap=F_0011dd40,--wrap=F_0027b450,--wrap=F_0013b760,--wrap=F_001281a0 \
  $(VITA_LTO_LDFLAGS) $(VITA_LDEXTRA) \
  -o $@ $(VITASDK)/arm-vita-eabi/lib/crt0.o $(VITA_GCCLIB)/crti.o $(VITA_GCCLIB)/crtbegin.o $(VITA_OBJS) \
  $(VITA_GCCLIB)/crtend.o $(VITA_GCCLIB)/crtn.o -T tools/vita/ldscript-lld.ld $(if $(wildcard $(VITAGL_DIR)/libvitaGL.a),-L$(VITAGL_DIR)) -L$(VITA_GCCLIB) -L$(VITASDK)/arm-vita-eabi/lib \
  -Wl,--start-group $(VITA_PGO_LINK) $(VITA_LIBS) -lgcc -lSceNet_stub -lSceNetCtl_stub -lSceRtc_stub -lSceSysmem_stub -lSceKernelModulemgr_stub -Wl,--end-group
else
VITA_LINK = $(VITA_CC) -Wl,-q -Wl,--gc-sections -Wl,--defsym,__sce_headroom=0x4000 -Wl,--wrap=memcpy,--wrap=memset,--wrap=memmove,--wrap=F_002383a0,--wrap=F_00203470,--wrap=F_0011def8,--wrap=F_0011dd40,--wrap=F_0027b450,--wrap=F_0013b760,--wrap=F_001281a0 -o $@ $(VITA_OBJS) $(VITA_LIBS)
endif
# (build 223) VITA_HCS=1, the default: LLVM's hot-cold splitting at ThinLTO's back end, the blocks the profile says
# never run moved out of their functions, so that the code that runs lies together (the draw thread's model touched
# 178 KB of code a picture, 90% of its instructions in 37 KB, against the A9's 32 KB instruction cache: its misses
# 48.6 -> 35.1 K a picture, 17.2 -> 16.6 ms; the GS thread's and the game's the same). Its own cache folder (the
# option is not in the cache's key)
VITA_HCS ?= 1
HCS_FLAGS := -Wl,-mllvm,-hot-cold-split=true
comma := ,
ifneq ($(VITA_LTO),)
VITA_CFLAGS += -flto=thin
VITA_LTO_LDFLAGS := -flto=thin -Wl,--lto-O2 -Wl,--thinlto-jobs=2 \
  $(if $(filter 1,$(VITA_HCS)),$(HCS_FLAGS) -Wl$(comma)--thinlto-cache-dir=$(VITA_DIR)/ltocache-hcs,-Wl$(comma)--thinlto-cache-dir=$(VITA_DIR)/ltocache)
endif
$(VITA_DIR)/iw.elf: $(VITA_OBJS) $(wildcard $(VITAGL_DIR)/libvitaGL.a)
	$(VITA_LINK)
$(VITA_DIR)/eboot.bin: $(VITA_DIR)/iw.elf
	$(VITASDK)/bin/vita-elf-create $< $(VITA_DIR)/iw.velf
	$(VITASDK)/bin/vita-make-fself -c -a 0x2800000000000001 $(VITA_DIR)/iw.velf $@
TITLE_ID := DBIW00001
# (the build's number as the app's version: an install over the last one is an update, the LiveArea read again)
APP_VER ?= 02.36
VITA_ICON := vita/sce_sys/icon0.png
VITA_LA := vita/sce_sys/livearea/contents
# (the LiveArea: the user's assets and template, ad0 style with frame1 — see vita/sce_sys)
VPK_ASSETS := -a $(VITA_ICON)=sce_sys/icon0.png \
              -a $(VITA_LA)/template.xml=sce_sys/livearea/contents/template.xml \
              -a $(VITA_LA)/bg0.png=sce_sys/livearea/contents/bg0.png \
              -a $(VITA_LA)/frame1.png=sce_sys/livearea/contents/frame1.png \
              -a $(VITA_LA)/startup.png=sce_sys/livearea/contents/startup.png \
              -a vita/sce_sys/pic0.png=sce_sys/pic0.png \
              -a vita/boot.z=boot.z \
              $(foreach f,$(wildcard vita/shaders/*.bin),-a $(f)=shaders/$(notdir $(f))) \
              $(if $(SWEEP_DIR),$(foreach f,$(wildcard $(SWEEP_DIR)/list.txt $(SWEEP_DIR)/*.vs $(SWEEP_DIR)/*.fs),-a $(f)=sweep/$(notdir $(f))))
# (SWEEP_DIR=dir, test builds: the shader sweep's sources (tools/vita/gxpsweep.py gen) packed as app0:sweep, compiled on
#  the Vita with env.txt IW_SHADER_SWEEP=1; gs_gles.c shader_sweep logs each program's instruction counts)
# (vita/shaders: the GPU programs a Vita run compiled, from its ux0:data/iw/shaders, packed so that a new install has
#  none to compile: gs_gles.c prog_load looks in app0:shaders after the memory card)
$(VITA_DIR)/iw.vpk: $(VITA_DIR)/eboot.bin $(VITA_ICON) $(wildcard $(VITA_LA)/*) vita/sce_sys/pic0.png vita/boot.z $(wildcard vita/shaders/*.bin)
	$(VITASDK)/bin/vita-mksfoex -s TITLE_ID=$(TITLE_ID) -s APP_VER=$(APP_VER) -d ATTRIBUTE2=12 "DBZ Infinite World" $(VITA_DIR)/param.sfo
	$(VITASDK)/bin/vita-pack-vpk -s $(VITA_DIR)/param.sfo -b $(VITA_DIR)/eboot.bin $(VPK_ASSETS) $@
# (the profile a prerequisite: objects of two profiles do not link, ThinLTO's ProfileSummary)
$(VITA_DIR)/$(GEN)/%.o: $(GEN)/%.c $(RT)/iwcpu.h $(VITA_PGO)
	@mkdir -p $(dir $@)
	$(VITA_CC_C) $(VITA_CFLAGS) -c $< -o $@
$(VITA_DIR)/%.o: %.c $(RT)/iwcpu.h $(RT)/rt.h $(VITA_PGO)
	@mkdir -p $(dir $@)
	$(VITA_CC_C) $(VITA_CFLAGS) -c $< -o $@

# (build 206) make armrep: the PC build's program compiled as the Vita's code is (clang, Cortex-A9, NEON, the Vita's
# options and profile) for ARM Linux, to run under qemu-arm: the draw thread's recorded fight replayed (IW_DQPLAY)
# with QEMU's cache plugin counting instructions and misses (tools/prof/armbench.sh): builds and options compared
# without the Vita. Static; the GL calls left unresolved (IW_GPU_NULL=1 makes none).
ARM_DIR ?= build/arm-rep
ARM_CLANG ?= /root/llvm21/LLVM-21.1.8-Linux-X64/bin/clang
ARM_CFLAGS := --target=arm-linux-gnueabihf -std=gnu11 -O2 -fno-strict-aliasing -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb \
              -munaligned-access -I$(RT) -I$(GEN) -I$(RT)/gsref -DIW_GSREF -DIW_NO_PC_DEBUG -DIW_DQPLAY_BUILD -DIW_NO_FNPROF -w -Wno-everything -MMD -MP
ARM_EXTRA ?=
ARM_CFLAGS += $(ARM_EXTRA) $(SP_RAW_FLAG)
ifneq ($(ARM_PGO),)
ARM_CFLAGS += -fprofile-instr-use=$(abspath $(ARM_PGO))
endif
ARM_HCS ?= 1
ifneq ($(ARM_LTO),)
ARM_CFLAGS += -flto=thin
ARM_LTO_LDFLAGS := -flto=thin -Wl,--lto-O2 -Wl,--thinlto-jobs=2 \
  $(if $(filter 1,$(ARM_HCS)),$(HCS_FLAGS) -Wl$(comma)--thinlto-cache-dir=$(ARM_DIR)/ltocache-hcs,-Wl$(comma)--thinlto-cache-dir=$(ARM_DIR)/ltocache)
endif
ARM_OBJS := $(patsubst $(HOST_DIR)/%,$(ARM_DIR)/%,$(HOST_OBJS)) $(ARM_DIR)/tools/prof/armrep_glstub.o
armrep: $(ARM_DIR)/iw
$(ARM_DIR)/iw: $(ARM_OBJS)
	$(ARM_CLANG) --target=arm-linux-gnueabihf -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb -static -fuse-ld=lld $(ARM_LTO_LDFLAGS) $(ARM_LDEXTRA) \
	  -Wl,--wrap=F_002383a0 -Wl,--wrap=F_00203470 -Wl,--wrap=F_0011def8 -Wl,--wrap=F_0011dd40 -Wl,--wrap=F_0027b450 -Wl,--wrap=F_0013b760 -Wl,--wrap=F_001281a0 \
	  -o $@ $^ -lpthread -lm
$(ARM_DIR)/%.o: %.c $(RT)/iwcpu.h $(RT)/rt.h $(ARM_PGO)
	@mkdir -p $(dir $@)
	$(ARM_CLANG) $(ARM_CFLAGS) -c $< -o $@
$(ARM_DIR)/$(GEN)/vu1_rec.o $(ARM_DIR)/$(GEN)/vu1_native.o: ARM_CFLAGS += -funsafe-math-optimizations
$(ARM_DIR)/$(GEN)/vu1_native_p%.o: ARM_CFLAGS += -funsafe-math-optimizations

.PHONY: host vita armrep declcheck
# the compiled VU1 programs: NEON for float vectors needs this on ARMv7 (NEON is not IEEE; neither is the VU)
$(VITA_DIR)/$(GEN)/vu1_rec.o $(VITA_DIR)/$(GEN)/vu1_native.o: VITA_CFLAGS += -funsafe-math-optimizations
$(VITA_DIR)/$(GEN)/vu1_native_p%.o: VITA_CFLAGS += -funsafe-math-optimizations
# the GS / GPU / VU code optimised on the PC too (it is what the host tests measure)
$(HOST_DIR)/$(RT)/gsref/%.o $(HOST_DIR)/$(RT)/gpu/%.o $(HOST_DIR)/$(GEN)/vu1_rec.o $(HOST_DIR)/$(GEN)/vu1_native.o: HOST_CFLAGS += -O2
$(HOST_DIR)/$(GEN)/vu1_native_p%.o: HOST_CFLAGS += -O2
# header dependencies (written by -MMD)
-include $(HOST_OBJS:.o=.d) $(VITA_OBJS:.o=.d)
