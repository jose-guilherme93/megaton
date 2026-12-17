#---------------------------------------------------------------------------------
# fo3.nro: Fallout 3 recompiled for the Switch 1. The lifted shards (out/recomp/recomp_NN.cpp, tools/recomp.py), the
# platform layer, host_posix.cpp in its __SWITCH__ form, host_window_switch.cpp and the Vulkan renderer, linked with
# vkd3d-shader (tools/switch/build_vkd3d.sh) and Mesa NVK's loaderless libvulkan.a from the switch-dev image.
#
# Build in the Switch 1 toolchain container:
#   sh tools/switch/build.sh port/switch/fo3 make -j6
# The game files are not inside the NRO: put the NRO next to Fallout3.exe and Data/ in sdmc:/switch/megaton/.
#
# The Switch 1 application has about 3.2 GB, so the guest window is 2 GB (FNV_GUEST_WINDOW_MB) and the native thread
# stacks are smaller than the Switch 2 build's. The upper heap is clipped to the window in host_posix.cpp. A 2.5 GB
# window left too little host heap for NVK (vkAllocateMemory failed), so the guest heap comes from shrinking the
# unused half of the fixed-address area instead (see kFixedHi in host_posix.cpp).
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
APP_JSON := $(TOPDIR)/npdm.json
include $(DEVKITPRO)/libnx/switch_rules

APP_TITLE	:=	Megaton (Fallout 3)
APP_AUTHOR	:=	jose-guilherme93
APP_VERSION	:=	0.2
# Release tag this build reports to the self-update check (megaton_updater.cpp); bump with each release.
VERSION_TAG	?=	v0.4.1-alpha
TARGET		:=	fo3
BUILD		:=	build
INCLUDES	:=

REPO	:=	$(abspath $(TOPDIR)/../../..)
RECOMP	:=	$(REPO)/out/recomp
PORTSRC	:=	$(REPO)/port/recomp
VKD3D	:=	$(REPO)/local/dl/vkd3d/switch/vkd3d-1.19

SOURCES	:=	$(RECOMP) $(PORTSRC)
SHARDS	:=	$(notdir $(wildcard $(RECOMP)/recomp_[0-9][0-9].cpp))
PORT	:=	fnv_recomp_rt.cpp fnv_intrinsics.cpp pal_kernel.cpp fo3_memmgr.cpp pal_fs_std.cpp pal_com.cpp pal_user.cpp \
			pal_input.cpp pal_start.cpp pal_dsound.cpp pal_d3d9.cpp pal_d3dx.cpp pal_dshow.cpp pal_bink.cpp \
			guest_heap.cpp host_posix.cpp host_window_switch.cpp renderer_vk.cpp megaton_ui.cpp megaton_updater.cpp \
			megaton_perf.cpp fo3_bsadbg.cpp

# No LTO for the first Switch 1 build: 64 shards plus the platform layer already make a large link, and the console's
# CPU budget is tight enough that a working binary is worth more than the last few percent. Add -flto=8 to OPT later.
OPT		?=	-O3
# Memory split, in MB: the guest window (the game's heap lives inside it) and the host heap (Mesa, stacks, the
# renderer). Measured, not guessed: 2176 + 992 = 3168 MB is what the kernel accepted. Change here, or on the command
# line: make WINDOW_MB=2048 HOST_MB=1024.
WINDOW_MB	?=	2176
HOST_MB	?=	992
EXTRA	?=
# Developer-only launcher test mode: `make DEV_LAUNCHER_ONLY=1` compiles in a bypass that boots the launcher with no
# game files when the marker file sdmc:/switch/megaton/dev_launcher_only exists. This is for emulator/UI smoke tests,
# never for a release build (leave at 0; release builds must stay 0).
DEV_LAUNCHER_ONLY	?=	0
export TSO	?=	0
ARCH	:=	-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS	:=	$(OPT) -ffunction-sections -fdata-sections $(ARCH) -w \
			-fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks \
			-DFNV_GUEST_BASE_RUNTIME -DFNV_HAVE_VORBIS -DFNV_HAVE_MPG123 -DFNV_HAVE_FFMPEG -DFNV_TSO_BUILD=$(TSO) \
			-DFNV_GUEST_WINDOW_MB=$(WINDOW_MB) -DFNV_HOST_HEAP_MB=$(HOST_MB) -DFNV_GAME_STACK_MB=128 -DFNV_HOST_STACK_MB=4 \
			-DMEGATON_VERSION_TAG=\"$(VERSION_TAG)\" $(EXTRA)
CFLAGS	+=	$(INCLUDE) -D__SWITCH__ -I$(PORTSRC) -I$(VKD3D)/include -I$(PORTLIBS)/include -DCURL_STATICLIB
ifeq ($(strip $(DEV_LAUNCHER_ONLY)),1)
CFLAGS	+=	-DMEGATON_DEV_LAUNCHER_ONLY=1
endif
# Profile-guided optimization. PGO=gen builds with counters (slow, for one training session; the profiles are written to
# /src/local/pgo, which on the console is sdmc:/src/local/pgo). Pull that folder to local/pgo (so the container sees it as
# /src/local/pgo) and build PGO=use: the same sources compiled with the real branch and call counts.
PGO	?=	off
ifeq ($(PGO),gen)
CFLAGS	+=	-DFNV_PGO_GEN
endif
ifeq ($(PGO),use)
CFLAGS	+=	-fprofile-use=/src/local/pgo -fprofile-correction -Wno-missing-profile
endif
CXXFLAGS	:= $(CFLAGS) -std=gnu++17
ASFLAGS	:=	$(ARCH)
LDFLAGS	=	-specs=$(DEVKITPRO)/libnx/switch.specs $(ARCH) $(OPT) -Wl,--gc-sections -Wl,-Map,$(notdir $*.map) \
			-Wl,--wrap=nvGpuChannelCreate -Wl,--wrap=nvGpuChannelAppendEntry
ifeq ($(PGO),gen)
LDFLAGS	+=	-fprofile-generate=/src/local/pgo           # links the counter runtime (libgcov)
endif
LIBS	:=	$(VKD3D)/.libs/libvkd3d-shader.a -lvulkan -lzstd -lexpat -lvorbisfile -lvorbis -logg -lmpg123 \
			-lavformat -lavcodec -lswresample -lavutil -ldav1d -lbz2 -lcurl -lz -lnx
LIBDIRS	:=	$(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))
export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export VPATH	:=	$(SOURCES)
export DEPSDIR	:=	$(CURDIR)/$(BUILD)
export LD	:=	$(CXX)
export OFILES	:=	$(SHARDS:.cpp=.o) $(PORT:.cpp=.o)
export INCLUDE	:=	$(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(CURDIR)/$(BUILD)
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export APP_ICON	:=	$(CURDIR)/icon.jpg
export NROFLAGS	+=	--icon=$(APP_ICON) --nacp=$(CURDIR)/$(TARGET).nacp

.PHONY: $(BUILD) clean all
all: $(BUILD)
$(BUILD):
	@[ -n "$(SHARDS)" ] || { echo "no lifted shards in $(RECOMP): run tools/recomp.py first"; exit 1; }
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
clean:
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf
else
DEPENDS	:=	$(OFILES:.o=.d)
all	:	$(OUTPUT).nro
$(OUTPUT).nro	:	$(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf	:	$(OFILES)
-include $(DEPENDS)
# VERSION_TAG lives in this Makefile and is compiled into megaton_updater.cpp: rebuild it when the tag changes.
megaton_updater.o: $(TOPDIR)/Makefile
# x86 store order for the game's own code (fnv_recomp.h FNV_TSO_STORES): its spinlocks release with plain stores, and
# without this the FNV port crashed after ~8 min on the Switch. `make TSO=0` builds without it.
ifeq ($(PGO),gen)
# only the game's shards are instrumented: the platform layer runs before/around the game and profiling it is not worth
# the risk; the shards are where the frame time goes
recomp_%.o: CXXFLAGS += -fprofile-generate=/src/local/pgo -fprofile-update=atomic
endif
ifeq ($(TSO),1)
recomp_%.o: CXXFLAGS += -DFNV_TSO_STORES
endif
endif
