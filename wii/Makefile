# DS-WiFi-Assistant for Wii: make (needs devkitPro with devkitPPC and libogc2), make package for the
# Homebrew Channel zip. libwiiinput and libwiiupdate are git submodules.
ifeq ($(strip $(DEVKITPPC)),)
$(error "Please set DEVKITPPC in your environment. export DEVKITPPC=<path to>devkitPPC")
endif

include $(DEVKITPRO)/libogc2/wii_rules

TARGET   := DS-WiFi-Assistant
BUILD    := build
SOURCES  := source libwiiinput/source
INCLUDES := source
LIBS     := -lwiiupdate -lfat -lwiikeyboard -lwiiuse -lbte -logc -lm
LIBDIRS  := $(CURDIR)/libwiiinput $(CURDIR)/libwiiupdate

# Version for the update check: the release tag when CI builds one, else meta.xml
APP_VERSION ?= $(if $(filter refs/tags/%,$(GITHUB_REF)),$(GITHUB_REF_NAME),v$(shell sed -n 's:.*<version>\(.*\)</version>.*:\1:p' $(dir $(abspath $(firstword $(MAKEFILE_LIST))))meta.xml))
CFLAGS   := -O2 -Wall $(MACHDEP) $(INCLUDE) -DAPP_VERSION=\"$(APP_VERSION)\"
LDFLAGS  := $(MACHDEP) -Wl,-Map,$(notdir $@).map

ifneq ($(BUILD),$(notdir $(CURDIR)))
export OUTPUT  := $(CURDIR)/$(TARGET)
export VPATH   := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR := $(CURDIR)/$(BUILD)
CFILES := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
export LD      := $(CC)
export OFILES  := $(CFILES:.c=.o)
export INCLUDE := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                  -I$(LIBOGC_INC) -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib) -L$(LIBOGC_LIB)

.PHONY: all $(BUILD) clean package libwiiupdate-lib

all: $(BUILD)

$(BUILD): libwiiupdate-lib
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

libwiiupdate-lib:
	@$(MAKE) --no-print-directory -C $(CURDIR)/libwiiupdate

clean:
	@rm -fr $(BUILD) $(TARGET).elf $(TARGET).dol dist DS-WiFi-Assistant-Wii.zip

# Homebrew Channel package: apps/DS-WiFi-Assistant/{boot.dol,meta.xml,icon.png}, zipped
package: all
	@rm -rf dist && mkdir -p dist/apps/DS-WiFi-Assistant
	@cp $(TARGET).dol dist/apps/DS-WiFi-Assistant/boot.dol
	@cp meta.xml icon.png dist/apps/DS-WiFi-Assistant/
	@cd dist && rm -f ../DS-WiFi-Assistant-Wii.zip && zip -qr ../DS-WiFi-Assistant-Wii.zip apps

else
DEPENDS := $(OFILES:.o=.d)
$(OUTPUT).dol: $(OUTPUT).elf
$(OUTPUT).elf: $(OFILES)
-include $(DEPENDS)
endif
