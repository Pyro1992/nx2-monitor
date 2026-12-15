# nx2fps: kaiHEN's attach module plus frame counting (source/main.c).
# Built like kaiHEN's attach/Makefile (GPL-2.0, ouncebrew).
DEVKITPRO ?= /opt/devkitpro
LIBOUNCE ?= $(DEVKITPRO)/libounce
KAIHEN_INC ?= $(DEVKITPRO)/portlibs/switch2/include
include $(LIBOUNCE)/switch2_cpu.mk
PREFIX := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
STAGE ?= 4
OUT ?= build
ARCH := $(SWITCH2_CPU) -mtp=soft -fPIC -mbranch-protection=standard
CFLAGS := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Werror -fvisibility=hidden \
    -ffunction-sections -fno-stack-protector -MMD -MP \
    -DNX2FPS_STAGE=$(STAGE) -D__SWITCH__ -D__SWITCH2__ -I$(LIBOUNCE)/include -I$(KAIHEN_INC)

all: $(OUT)/subsdk

$(OUT):
	mkdir -p $@

$(OUT)/%.o: source/%.c | $(OUT)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@

$(OUT)/%.o: source/%.s | $(OUT)
	$(PREFIX)gcc $(ARCH) -c $< -o $@

$(OUT)/nx2fps.elf: $(OUT)/crt0.o $(OUT)/main.o module.ld
	$(PREFIX)gcc $(ARCH) -nostartfiles -shared -Wl,-T,module.ld -Wl,--gc-sections \
	    -Wl,-z,text -Wl,--build-id=sha1 -Wl,--hash-style=sysv -Wl,-init=nx2fpsInit \
	    -Wl,-Bsymbolic -Wl,--exclude-libs=ALL \
	    $(OUT)/crt0.o $(OUT)/main.o -L$(LIBOUNCE)/lib -lounce_core -lc -lgcc -o $@

$(OUT)/subsdk: $(OUT)/nx2fps.elf
	$(DEVKITPRO)/tools/bin/elf2nso $< $@

clean:
	rm -rf $(OUT)

-include $(OUT)/*.d
.PHONY: all clean
