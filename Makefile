TARGET   := engine_template
BUILD    := build
INCLUDES := .

DEVKITPRO ?= /opt/devkitpro
DEVKITARM ?= $(DEVKITPRO)/devkitARM
LIBGBA    ?= $(DEVKITPRO)/libgba

CC      := $(DEVKITARM)/bin/arm-none-eabi-gcc
OBJCOPY := $(DEVKITARM)/bin/arm-none-eabi-objcopy

ARCH    := -mthumb -mthumb-interwork
CFLAGS  := -g -Wall -O2 -mcpu=arm7tdmi -mtune=arm7tdmi $(ARCH) -I$(INCLUDES) -I$(LIBGBA)/include
LDFLAGS := -g $(ARCH)

SRCS := $(wildcard *.c)
OBJS := $(patsubst %.c,$(BUILD)/%.o,$(SRCS))

.PHONY: all clean

all: $(TARGET).gba

$(BUILD):
	@mkdir -p $@

$(BUILD)/%.o: %.c | $(BUILD)
	@echo "  CC  $<"
	@$(CC) $(CFLAGS) -c $< -o $@

$(TARGET).elf: $(OBJS)
	@echo "  LD  $@"
	@$(CC) $(LDFLAGS) -specs=gba.specs $^ -L$(LIBGBA)/lib -lgba -o $@

$(TARGET).gba: $(TARGET).elf
	@echo "  BIN $@"
	@$(OBJCOPY) -O binary $< $@

clean:
	@rm -rf $(BUILD) $(TARGET).elf $(TARGET).gba
