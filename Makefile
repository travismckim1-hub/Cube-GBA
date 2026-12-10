TARGET := engine_template
BUILD := build
SOURCES := .
INCLUDES := .

ARCH := -mthumb -mthumb-interwork
CFLAGS := -g -Wall -O2 $(ARCH)
LDFLAGS := -g $(ARCH) -Wl,--gc-sections

include $(DEVKITARM)/gba_rules
