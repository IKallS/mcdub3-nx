# The Switch launcher NRO (source/main.c), built by switch/build_launcher.sh
# inside devkitPro's container. libnx's standard rules; the game's names
# come in from the environment (APP_TITLE, LAUNCHER_* below).
ifeq ($(strip $(DEVKITPRO)),)
$(error "DEVKITPRO not set: build through switch/build_launcher.sh")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

TARGET      ?= launcher
BUILD       ?= build
SOURCES     := source
INCLUDES    :=
APP_TITLE   ?= Midnight Club 3
APP_AUTHOR  ?= mcdub3-nx
APP_VERSION ?= dev
# ICON: a 256x256 JPEG, given by build_launcher.sh; else libnx's
ICON        ?=
ifeq ($(strip $(ICON)),)
override ICON := $(DEVKITPRO)/libnx/default_icon.jpg
endif

LAUNCHER_TITLE    ?= $(APP_TITLE)
LAUNCHER_SUBTITLE ?=
LAUNCHER_APP      ?= mcdub3
LAUNCHER_DIR      ?= mcdub3-nx
# UPDATE_REPO=<owner>/<repo>: look for updates in that GitHub repository's
# releases; PUBLIC=1: the release's launcher (the updater, then the game).
UPDATE_REPO       ?=
PUBLIC            ?= 0
FIXED_DIR         ?= 0

ARCH     := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS   := -g -Wall -Wextra -Wno-unused-parameter -O2 -ffunction-sections $(ARCH) $(DEFINES) \
            $(INCLUDE) -D__SWITCH__ \
            -DLAUNCHER_TITLE='"$(LAUNCHER_TITLE)"' -DLAUNCHER_SUBTITLE='"$(LAUNCHER_SUBTITLE)"' \
            -DLAUNCHER_APP='"$(LAUNCHER_APP)"' -DLAUNCHER_DIR='"$(LAUNCHER_DIR)"' \
            -DLAUNCHER_VERSION='"$(APP_VERSION)"' \
            $(shell $(DEVKITPRO)/portlibs/switch/bin/aarch64-none-elf-pkg-config --cflags freetype2)
ASFLAGS  := -g $(ARCH)
LDFLAGS   = -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)
LIBS     := $(shell $(DEVKITPRO)/portlibs/switch/bin/aarch64-none-elf-pkg-config --libs freetype2) -lnx -lm
ifneq ($(strip $(UPDATE_REPO)),)
CFLAGS   += -DLAUNCHER_UPDATE_REPO='"$(UPDATE_REPO)"'
LIBS     := -lcurl -lz $(LIBS)
endif
ifeq ($(FIXED_DIR),1)
CFLAGS   += -DLAUNCHER_FIXED_DIR=1
endif
ifeq ($(PUBLIC),1)
CFLAGS   += -DLAUNCHER_PUBLIC=1
endif
LIBDIRS  := $(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))
export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)
export VPATH    := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR  := $(CURDIR)/$(BUILD)
CFILES          := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
export LD       := $(CC)
export OFILES   := $(CFILES:.c=.o)
export INCLUDE  := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                   $(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export APP_ICON := $(ICON)
export NROFLAGS += --icon=$(APP_ICON) --nacp=$(CURDIR)/$(TARGET).nacp
export CFLAGS LDFLAGS LIBS APP_TITLE APP_AUTHOR APP_VERSION

.PHONY: $(BUILD) clean all
all: $(BUILD)
$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
clean:
	@rm -rf $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf
else
DEPENDS := $(OFILES:.o=.d)
all: $(OUTPUT).nro
$(OUTPUT).nro: $(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf: $(OFILES)
-include $(DEPENDS)
endif
