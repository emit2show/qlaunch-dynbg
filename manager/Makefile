.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment.")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

APP_TITLE   := qlaunch-dynbg Manager
APP_AUTHOR  := emit2show
APP_VERSION := 1.0.$(BUILD_NUM)

TARGET      := qlaunch-dynbg
BUILD       := build
SOURCES     := source
INCLUDES    := source

BUILD_NUM   ?= 1

PORTLIBS    := $(DEVKITPRO)/portlibs/switch
LIBNX       := $(DEVKITPRO)/libnx

ARCH        := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS      := -g -Wall -O2 -ffunction-sections -fdata-sections $(ARCH) $(DEFINES) -DDYNBG_BUILD_NUM=$(BUILD_NUM)
CFLAGS      += $(INCLUDE) -D__SWITCH__ -I$(LIBNX)/include -I$(PORTLIBS)/include
CXXFLAGS    := $(CFLAGS) -fno-rtti -std=gnu++20
ASFLAGS     := -g $(ARCH)
LDFLAGS     := -specs=$(LIBNX)/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map) -Wl,--gc-sections

LIBS        := -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -ljansson -ljpeg -lz -lnx -lm
LIBDIRS     := $(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)
export VPATH    := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR  := $(CURDIR)/$(BUILD)

CFILES          := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES        := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
export OFILES   := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o)
export INCLUDE  := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export LD       := $(CXX)
export NROFLAGS := --nacp=$(CURDIR)/$(TARGET).nacp --icon=$(LIBNX)/default_icon.jpg

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf

else

DEPENDS := $(OFILES:.o=.d)

all: $(OUTPUT).nro

$(OUTPUT).nro: $(OUTPUT).elf $(OUTPUT).nacp
	@elf2nro $(OUTPUT).elf $(OUTPUT).nro $(NROFLAGS)
	@echo "built ... $(notdir $(OUTPUT).nro)"

$(OUTPUT).elf: $(OFILES)

-include $(DEPENDS)

endif
