# Infinite World, recompiled. make host / make vita
GEN := gen-usa
RT := runtime
GEN_SRC := $(wildcard $(GEN)/code_*.c) $(GEN)/table.c
RT_COMMON := $(RT)/main.c $(RT)/kernel.c $(RT)/hw.c $(RT)/gs.c $(RT)/vif.c $(RT)/mmi.c $(RT)/vu0.c \
             $(RT)/iop.c $(RT)/cdimage.c $(RT)/pad.c $(RT)/mc.c $(RT)/cri.c $(RT)/ams.c $(RT)/audio.c $(RT)/ipu.c $(RT)/padscript.c $(RT)/movie.c $(RT)/hle_libc.c $(RT)/hle_skin.c $(RT)/wide.c $(RT)/upload_replace.c $(RT)/trace.c $(RT)/tasks.c

HOST_DIR := build/host
HOST_CC := gcc
HOST_CFLAGS := -std=gnu11 -O1 -g -fno-strict-aliasing -I$(RT) -I$(GEN) -I$(RT)/gsref -DIW_GSREF -DIW_TRACK_PC -w -MMD -MP
HOST_OBJS := $(patsubst %.c,$(HOST_DIR)/%.o,$(GEN_SRC) $(RT_COMMON) $(RT)/plat_host.c $(RT)/selftest.c \
             $(RT)/gsref/gs_core.c $(RT)/gsref/gs_vu1.c $(RT)/gsref/gsref_shim.c $(RT)/gpu/gs_gles.c $(RT)/gpu/movie_gl.c $(GEN)/vu1_rec.c $(GEN)/vu1_native.c $(wildcard $(GEN)/vu1_native_p*.c) $(wildcard $(GEN)/vu1_words.c))

host: $(HOST_DIR)/iw
$(HOST_DIR)/iw: $(HOST_OBJS)
	$(HOST_CC) -o $@ $^ -lEGL -lGLESv2 -lpthread -lm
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
VITA_CFLAGS += $(VITA_EXTRA)
VITA_OBJS := $(patsubst %.c,$(VITA_DIR)/%.o,$(GEN_SRC) $(RT_COMMON) $(RT)/plat_vita.c $(RT)/vita/debugScreen.c \
             $(RT)/gsref/gs_core.c $(RT)/gsref/gs_vu1.c $(RT)/gsref/gsref_shim.c $(RT)/gpu/gs_gles.c $(RT)/gpu/movie_gl.c $(GEN)/vu1_rec.c $(GEN)/vu1_native.c $(wildcard $(GEN)/vu1_native_p*.c) $(wildcard $(GEN)/vu1_words.c))
# vitaGL built from source (same revision and flags as the SDK package, plus HAVE_SHARK_LOG=1 so shader compile
# errors reach glGetShaderInfoLog): tools/vitagl/build.sh puts it in build/vitagl; without it the SDK's copy is used
VITAGL_DIR := build/vitagl
VITA_LIBS := $(if $(wildcard $(VITAGL_DIR)/libvitaGL.a),-L$(VITAGL_DIR)) -lvitaGL -lvitashark -lSceShaccCgExt -lmathneon -ltaihen_stub -lSceShaccCg_stub \
             -lSceKernelDmacMgr_stub -lSceIme_stub -lSceDisplay_stub -lSceGxm_stub -lSceSysmodule_stub -lSceCtrl_stub -lSceCommonDialog_stub \
             -lSceAppUtil_stub -lSceAppMgr_stub -lScePower_stub -lSceKernelThreadMgr_stub -lSceLibKernel_stub \
             -lSceIofilemgr_stub -lSceAudio_stub -lSceAvPlayer_stub -lSceTouch_stub -lSceProcessmgr_stub -lstdc++ -lpthread -lm -lc

vita: $(VITA_DIR)/iw.vpk
# (__sce_headroom: room between the code and data segments for what vita-elf-create appends to the code one)
$(VITA_DIR)/iw.elf: $(VITA_OBJS) $(wildcard $(VITAGL_DIR)/libvitaGL.a)
	$(VITA_CC) -Wl,-q -Wl,--gc-sections -Wl,--defsym,__sce_headroom=0x4000 -Wl,--wrap=memcpy,--wrap=memset,--wrap=memmove -o $@ $(VITA_OBJS) $(VITA_LIBS)
$(VITA_DIR)/eboot.bin: $(VITA_DIR)/iw.elf
	$(VITASDK)/bin/vita-elf-create $< $(VITA_DIR)/iw.velf
	$(VITASDK)/bin/vita-make-fself -c -a 0x2800000000000001 $(VITA_DIR)/iw.velf $@
TITLE_ID := DBIW00001
VITA_ICON := vita/sce_sys/icon0.png
VPK_ASSETS := -a $(VITA_ICON)=sce_sys/icon0.png
$(VITA_DIR)/iw.vpk: $(VITA_DIR)/eboot.bin $(VITA_ICON)
	$(VITASDK)/bin/vita-mksfoex -s TITLE_ID=$(TITLE_ID) -d ATTRIBUTE2=12 "DBZ Infinite World" $(VITA_DIR)/param.sfo
	$(VITASDK)/bin/vita-pack-vpk -s $(VITA_DIR)/param.sfo -b $(VITA_DIR)/eboot.bin $(VPK_ASSETS) $@
$(VITA_DIR)/$(GEN)/%.o: $(GEN)/%.c $(RT)/iwcpu.h
	@mkdir -p $(dir $@)
	$(VITA_CC) $(VITA_CFLAGS) -c $< -o $@
$(VITA_DIR)/%.o: %.c $(RT)/iwcpu.h $(RT)/rt.h
	@mkdir -p $(dir $@)
	$(VITA_CC) $(VITA_CFLAGS) -c $< -o $@

.PHONY: host vita
# the compiled VU1 programs: NEON for float vectors needs this on ARMv7 (NEON is not IEEE; neither is the VU)
$(VITA_DIR)/$(GEN)/vu1_rec.o $(VITA_DIR)/$(GEN)/vu1_native.o: VITA_CFLAGS += -funsafe-math-optimizations
$(VITA_DIR)/$(GEN)/vu1_native_p%.o: VITA_CFLAGS += -funsafe-math-optimizations
# the GS / GPU / VU code optimised on the PC too (it is what the host tests measure)
$(HOST_DIR)/$(RT)/gsref/%.o $(HOST_DIR)/$(RT)/gpu/%.o $(HOST_DIR)/$(GEN)/vu1_rec.o $(HOST_DIR)/$(GEN)/vu1_native.o: HOST_CFLAGS += -O2
$(HOST_DIR)/$(GEN)/vu1_native_p%.o: HOST_CFLAGS += -O2
# header dependencies (written by -MMD)
-include $(HOST_OBJS:.o=.d) $(VITA_OBJS:.o=.d)
