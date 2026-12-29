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

# The DisplayLink part, on this machine, no hardware needed. For the device's:
# make test-dl CROSS=aarch64-linux-gnu- RUN=qemu-aarch64-static
RUN ?=
DL_FILES := test/dl_test.c src/dl.c src/dl.h src/frame.h
test-dl: $(DL_FILES)
	mkdir -p dist
	$(CC) -std=gnu11 $(CFLAGS) $(ARCHFLAGS) -Wall -Wextra -static -o dist/dl_test $<
	$(RUN) dist/dl_test
ifeq ($(CROSS),)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -fsanitize=address,undefined \
		-fno-sanitize-recover=all -o dist/dl_fuzz $<
	dist/dl_fuzz
	dist/dl_fuzz fuzz
endif

clean:
	rm -rf zerokvm dist
.PHONY: deb clean test-dl
