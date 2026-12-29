# On the device or an arm64 machine: make
# On a PC: make CROSS=aarch64-linux-gnu-
CROSS ?=
CC := $(CROSS)gcc
CFLAGS ?= -O3
ARCHFLAGS := $(if $(findstring aarch64,$(shell $(CC) -dumpmachine)),-mcpu=cortex-a53)
SRC := $(wildcard src/*.c)

zerokvm: $(SRC) $(wildcard src/*.h) Makefile
	$(CC) -std=gnu11 $(CFLAGS) $(ARCHFLAGS) -Wall -Wextra -static -s -o $@ $(SRC) -lm

deb: zerokvm
	packaging/build-deb.sh

clean:
	rm -rf zerokvm dist
.PHONY: deb clean
