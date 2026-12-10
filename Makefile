TARGET := engine_template
BUILD := build
SOURCES := .
INCLUDES := .

ARCH := -mthumb -mthumb-interwork
CFLAGS := -g -Wall -O2 $(ARCH)
LDFLAGS := -g $(ARCH) -Wl,--gc-sections

.PHONY: all clean

all: $(TARGET).gba

clean:
	rm -rf $(BUILD) $(TARGET).elf $(TARGET).gba $(TARGET).map

include $(DEVKITARM)/gba_rules
