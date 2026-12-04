# DS-WiFi-Probe: make (needs devkitPro with devkitPPC and libogc2). Output: DS-WiFi-Probe.zip for the Homebrew Channel.
DEVKITPRO ?= /opt/devkitpro
DEVKITPPC ?= $(DEVKITPRO)/devkitPPC
export DEVKITPRO DEVKITPPC
include $(DEVKITPRO)/libogc2/wii_rules

VERSION := $(shell cat VERSION)
CFLAGS  := -O2 -Wall $(MACHDEP) -I$(LIBOGC_INC) -DAPP_VERSION=\"$(VERSION)\"
APP     := apps/DS-WiFi-Probe

DS-WiFi-Probe.zip: app
	rm -f $@ && zip -qr $@ apps

app: $(APP)/boot.dol $(APP)/meta.xml $(APP)/icon.png

$(APP)/boot.dol: build/boot.dol
	mkdir -p $(APP) && cp $< $@

$(APP)/meta.xml: meta.xml VERSION
	mkdir -p $(APP) && sed 's/@VERSION@/$(VERSION)/' meta.xml > $@

$(APP)/icon.png: icon.png
	mkdir -p $(APP) && cp $< $@

build/boot.elf: build/main.o build/wd.o build/ahbprot.o
	$(CC) $(MACHDEP) $^ -L$(LIBOGC_LIB) -lfat -lwiiuse -lbte -logc -lm -o $@

build/%.o: source/%.c source/wd.h VERSION
	mkdir -p build && $(CC) $(CFLAGS) -c $< -o $@

test: source/main.c source/wd.c source/ahbprot.c source/wd.h  # Dolphin build: presses the buttons by itself
	mkdir -p build/test && $(CC) $(CFLAGS) -DAUTOTEST source/main.c source/wd.c source/ahbprot.c -L$(LIBOGC_LIB) -lfat -lwiiuse -lbte -logc -lm -o build/test/probe.elf

.PHONY: app test clean
clean:
	rm -rf build apps DS-WiFi-Probe.zip
