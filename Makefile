# Folder that holds this Makefile (works in the build/ sub-make too).
THIS_MK := $(lastword $(MAKEFILE_LIST))
SRCROOT := $(patsubst %/,%,$(dir $(abspath $(THIS_MK))))

.SUFFIXES:

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITARM)/3ds_rules

TARGET		:=	pikmin3ds
BUILD		:=	build
APP_TITLE	:=	Pikmin 3DS
APP_DESCRIPTION	:=	Pikmin - New 3DS port
APP_AUTHOR	:=	@ungernsternberglover
APP_ICON	:=	$(SRCROOT)/tools/cia/icon.png

# HOME Menu (CIA) build: "make cia MAKEROM=... BANNERTOOL=..." (the updater fetches both tools)
MAKEROM		?=	makerom
BANNERTOOL	?=	bannertool
CIADIR		:=	$(SRCROOT)/tools/cia
APP_VER_MINOR	:=	91
# makerom takes a minor version of 0..63 only (M64 broke the CIA step): build N = major 1 + N/64, minor N%64
CIA_MAJOR	:=	$(shell echo $$((1 + $(APP_VER_MINOR) / 64)))
CIA_MINOR	:=	$(shell echo $$(($(APP_VER_MINOR) % 64)))

# The list of game files comes from sources.mk (see tools/gen_sources.py).
include $(SRCROOT)/sources.mk

ARCH	:=	-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft

GAMEDEFS :=	-DPIKI_PC_PORT=1 -DPIKI_USE_DGX=1 -DPIKI_USE_JAUDIO=0 -DPIKI_USE_GLES=0 \
		-DPIKI_PC_SETTINGS_MENU=1 -DPIKI_PC_TOUCH=0 -DPIKI_DEBUG_KEYS=1 \
		-DPIKI_NECTAR_ONLINE=0 -DSDL_MAIN_HANDLED=1 -DVERSION_GPIP01_00 \
		-DDTK_CONFIG_NONMATCHING=1 -DNDEBUG

GAMEINC :=	-Igame/include -Igame/include/Dolphin -Igame/include/Dolphin/GX \
		-Igame/include/Dolphin/OS -Igame/pc_port -Igame/pc_port/gl -Igame/pc_port/launcher \
		-Igame/third_party/stb -Igame/third_party/bcdec -Igame/third_party/xxhash \
		-Igame/third_party/nlohmann/include -Igame/libs/nectar_assets/include \
		-Igame/libs/nectar_assets/src -Igame/libs/nectar_mapcore/include \
		-Igame/libs/nectar_paths/include -Igame/generated -Igame/ctr_shim -Igame \
		-Isource -Ictr_port

# -fno-math-errno: sqrtf and friends become the single FPU instruction (nothing reads errno); the game's
# vector maths calls them thousands of times a frame
CFLAGS	:=	-g -w -O2 -fno-math-errno -mword-relocations -ffunction-sections $(ARCH) -D__3DS__
CXXFLAGS :=	$(CFLAGS) $(GAMEDEFS) -std=gnu++17 -fpermissive -fsigned-char -fno-short-enums \
		-include $(SRCROOT)/game/pc_port/pc_types.h
ASFLAGS	:=	-g $(ARCH)
LDFLAGS	=	-specs=3dsx.specs -g $(ARCH) -Wl,--gc-sections -Wl,-Map,$(notdir $*.map) -Wl,--wrap=malloc,--wrap=free,--wrap=calloc,--wrap=realloc,--wrap=memalign,--wrap=linearAlloc,--wrap=linearMemAlign,--wrap=linearRealloc,--wrap=linearFree,--wrap=linearSpaceFree,--wrap=fflush

LIBS	:=	-lcitro3d -lctru -lm
LIBDIRS	:=	$(CTRULIB)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export VPATH	:=	$(foreach dir,$(SRCDIRS),$(CURDIR)/$(dir)) $(CURDIR)/source
export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	gc_iso.c
export LD	:=	$(CXX)
export OFILES	:=	$(CPPFILES:.cpp=.o) $(CFILES:.c=.o)
export INCLUDE	:=	$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			$(patsubst -I%,-I$(CURDIR)/%,$(GAMEINC)) \
			-I$(CURDIR)/$(BUILD)
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export _3DSXDEPS	:=	$(OUTPUT).smdh
export _3DSXFLAGS += --smdh=$(CURDIR)/$(TARGET).smdh

.PHONY: all clean cia

all: $(BUILD)
	@bash $(CURDIR)/tools/build_logged.sh "$(MAKE)" "$(CURDIR)"
	@bash $(CURDIR)/tools/cia/make_cia.sh

cia: $(BUILD)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile $(OUTPUT).cia

$(BUILD):
	@mkdir -p $@

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).3dsx $(OUTPUT).smdh $(TARGET).elf

else

# The game itself is what a plain "make" builds here. Without this the first rule below (the object files' dependency
# on flags.stamp) became the default, so "make" only checked Padclamp.o and the .3dsx was never rebuilt (since M25).
.DEFAULT_GOAL := $(OUTPUT).3dsx

DEPENDS	:=	$(OFILES:.o=.d)

# flags.stamp changes when the compiler flags change: everything is rebuilt once
$(OFILES): $(TOPDIR)/flags.stamp
$(OUTPUT).smdh: $(APP_ICON) $(TOPDIR)/flags.stamp

# --- HOME Menu app (CIA) ---
banner.bnr: $(CIADIR)/banner.png $(CIADIR)/banner.wav
	@echo making the HOME Menu banner
	@"$(BANNERTOOL)" makebanner -i "$(CIADIR)/banner.png" -a "$(CIADIR)/banner.wav" -o banner.bnr

icon.icn: $(APP_ICON)
	@echo making the HOME Menu icon
	@"$(BANNERTOOL)" makesmdh -s "$(APP_TITLE)" -l "$(APP_DESCRIPTION)" -p "$(APP_AUTHOR)" -i "$(APP_ICON)" -o icon.icn

$(OUTPUT).cia: $(OUTPUT).elf banner.bnr icon.icn $(CIADIR)/pikmin3ds.rsf
	@echo making $(notdir $@)
	@"$(MAKEROM)" -f cia -o "$@" -elf "$(OUTPUT).elf" -rsf "$(CIADIR)/pikmin3ds.rsf" -target t -exefslogo \
		-icon icon.icn -banner banner.bnr -major $(CIA_MAJOR) -minor $(CIA_MINOR) -micro 0

$(OUTPUT).3dsx	:	$(OUTPUT).elf $(_3DSXDEPS)
$(OUTPUT).elf	:	$(OFILES)

# Everything, including the files renamed from .c, is C++ (see notes in README).
# The game's own objects get their new[] renamed, so game arrays live as long as the console heap they were made in
# (ctr_game_new_array in sysNew.cpp).
$(GAMEOBJS): GAME_OBJ := 1
%.o: %.cpp
	@echo $(notdir $<)
	@$(CXX) -MMD -MP -MF $(DEPSDIR)/$*.d $(CXXFLAGS) $(INCLUDE) -c $< -o $@
	@$(if $(GAME_OBJ),$(PREFIX)objcopy --redefine-sym _Znaj=ctr_game_new_array $@)

# the renderer's hot loops get the strongest optimisation
ctr_gfx.o ctr_raster.o: CXXFLAGS += -O3 -fno-math-errno -funroll-loops
# the per-draw state and command code of the GPU renderer
ctr_gpu.o ctr_gpu_tev.o: CXXFLAGS += -O3

-include $(DEPENDS)

endif
