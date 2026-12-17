PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

CFLAGS = -std=gnu11 -Os -Wall -Wextra -Werror -Ivendor/notify

all: build/gta6weather.elf

build/notify.o: vendor/notify/notify.c
	mkdir -p build
	$(CC) -Wall -Werror -O2 -c $< -o $@

build/gta6weather.elf: src/weather.c src/game.c src/rain.c src/game.h src/log.h src/rain.h build/notify.o
	$(CC) $(CFLAGS) src/weather.c src/game.c src/rain.c build/notify.o -lkernel_sys -lSceSystemService -o $@

clean:
	rm -rf build

.PHONY: all clean
