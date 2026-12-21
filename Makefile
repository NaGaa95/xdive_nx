#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

#---------------------------------------------------------------------------------
# Windows / msys2 host workaround: msys2 'make' does NOT pass TMP/TEMP through to
# recipe environments, so the Windows devkitA64 toolchain (cc1/as) can't create
# its intermediate files and aborts with "Cannot create temporary file in
# C:\WINDOWS\: Permission denied". Hand the recipes an explicit writable temp dir.
# Override if your msys2 lives elsewhere:  make NXTMP=D:/msys64/tmp
#---------------------------------------------------------------------------------
ifeq ($(shell uname -o 2>/dev/null),Msys)
NXTMP ?= C:/msys64/tmp
export TMPDIR := $(NXTMP)
export TMP    := $(NXTMP)
export TEMP   := $(NXTMP)
$(shell mkdir -p "$(NXTMP)" 2>/dev/null)
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

#---------------------------------------------------------------------------------
TARGET		:=	xdive_nx
APP_TITLE	:=	Mega Man X DiVE
APP_AUTHOR	:=	naga
APP_VERSION	:=	1.0.1
BUILD		:=	build
SOURCES		:=	source
DATA		:=	data
INCLUDES	:=	include
#ROMFS	:=	romfs

#---------------------------------------------------------------------------------
# options for code generation
#---------------------------------------------------------------------------------
ARCH	:=	-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

MESA	?=	26
export MESA

CFLAGS	:=	-g -Wall -O2 -ffunction-sections \
			$(ARCH) $(DEFINES)

CFLAGS	+=	$(INCLUDE) -D__SWITCH__ -DXDIVE_MESA_MAJOR=$(MESA)

CXXFLAGS	:= $(CFLAGS)

ASFLAGS	:=	-g $(ARCH)
LDFLAGS	=	-specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)

#---------------------------------------------------------------------------------
# Mesa selection.
#   MESA=26 (default)  unified-horizon Mesa 26.2.1 SDK: EGL/GLES -> zink ->
#                      NVK (libvulkan) -> nouveau_horizon winsys on libnx nv*.
#                      Unpacked outside the devkitPro prefix so the installed
#                      switch-mesa package stays untouched; override the prefix
#                      with  make MESA26_PREFIX=/path/to/portlibs/switch
#   MESA=20            previous switch-mesa 20.1 in $(PORTLIBS) over drm_nouveau.
#---------------------------------------------------------------------------------
MESA26_DEFAULT := $(TOPDIR)/../../mesa-26.2.1-sdk/opt/devkitpro/portlibs/switch
ifeq ($(wildcard $(MESA26_DEFAULT)/lib/libEGL.a),)
MESA26_PREFIX ?= $(PORTLIBS)
else
MESA26_PREFIX ?= $(MESA26_DEFAULT)
endif
export MESA26_PREFIX
export MESA20_PREFIX

ifeq ($(MESA),26)
# The static Horizon stack is heavily circular (zink <-> nvk <-> nir <-> util),
# so the mesa archives have to be resolved as one group.
MESA26_NVK_RS := $(if $(wildcard $(MESA26_PREFIX)/lib/libnvk_rs.a),-lnvk_rs,)
MESA_LIBS	:= -Wl,--start-group \
			-lEGL -lGLESv2 -lGLESv1_CM -lglapi \
			-lvulkan -lvulkan_util -lnvk $(MESA26_NVK_RS) -lnil -llibnil_format_table \
			-lnak -lnak_rs -lnouveau_ws -lnouveau_horizon -lnouveau_mme \
			-lnvidia_headers_c -lnir -lvtn -lcompiler -lcompiler_c_helpers \
			-lmesa_util -lmesa_util_c11 -lmesa_util_simd -lblake3 -lxmlconfig \
			-Wl,--end-group
MESA_DEPS	:= -lexpat -lelf -lzstd -lstdc++
MESA_DIR	:= $(MESA26_PREFIX)
else
MESA_LIBS	:= -lEGL -lGLESv2 -lglapi -ldrm_nouveau
MESA_DEPS	:=
MESA_DIR	:= $(MESA20_PREFIX)
endif

# switch-mesa provides EGL/GLESv2/glapi; the il2cpp/unity/cri/burst libs ship in
# the APK and are loaded at runtime (not linked).
LIBS	:= $(MESA_LIBS) $(MESA_DEPS) -lnx -lm -lz

#---------------------------------------------------------------------------------
# $(MESA_DIR) is first so its EGL/GLES headers and archives win over the ones in
# the installed portlibs prefix.
#---------------------------------------------------------------------------------
LIBDIRS	:= $(MESA_DIR) $(PORTLIBS) $(LIBNX)

#---------------------------------------------------------------------------------
ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)

export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
			$(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES	:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES	:=	$(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

#---------------------------------------------------------------------------------
export LD	:=	$(CXX)

export OFILES_BIN	:=	$(addsuffix .o,$(BINFILES))
export OFILES_SRC	:=	$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES 	:=	$(OFILES_BIN) $(OFILES_SRC)
export HFILES_BIN	:=	$(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
			$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
			-I$(CURDIR)/$(BUILD)

export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

ifeq ($(strip $(ICON)),)
	icons := $(wildcard *.jpg)
	ifneq (,$(findstring $(TARGET).jpg,$(icons)))
		export APP_ICON := $(TOPDIR)/$(TARGET).jpg
	else
		ifneq (,$(findstring icon.jpg,$(icons)))
			export APP_ICON := $(TOPDIR)/icon.jpg
		endif
	endif
else
	export APP_ICON := $(TOPDIR)/$(ICON)
endif

ifeq ($(strip $(NO_ICON)),)
	export NROFLAGS += --icon=$(APP_ICON)
endif

ifeq ($(strip $(NO_NACP)),)
	export NROFLAGS += --nacp=$(CURDIR)/$(TARGET).nacp
endif

ifneq ($(APP_TITLEID),)
	export NACPFLAGS += --titleid=$(APP_TITLEID)
endif

ifneq ($(ROMFS),)
	export NROFLAGS += --romfsdir=$(CURDIR)/$(ROMFS)
endif

.PHONY: $(BUILD) clean all

#---------------------------------------------------------------------------------
all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

#---------------------------------------------------------------------------------
clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf

#---------------------------------------------------------------------------------
else
.PHONY:	all

DEPENDS	:=	$(OFILES:.o=.d)

#---------------------------------------------------------------------------------
all	:	$(OUTPUT).nro

$(OUTPUT).nro	:	$(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf	:	$(OFILES)

$(OFILES_SRC)	: $(HFILES_BIN)

#---------------------------------------------------------------------------------
%.bin.o	%_bin.h :	%.bin
#---------------------------------------------------------------------------------
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPENDS)

#---------------------------------------------------------------------------------------
endif
#---------------------------------------------------------------------------------------
