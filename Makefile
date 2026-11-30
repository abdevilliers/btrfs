# toy-btrfs
#   make          build everything into build/
#   make test     run the automated tests
#   make demo     run the narrated demo (good for a screen recording)
#   make shell    interactive shell on disk.img
#   make clean

CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -g -O1
INC     := -Icore -Ifeatures/checkpoint -Ifeatures/duplication -Ifeatures/recovery
SRC     := $(wildcard core/*.c) $(wildcard features/*/*.c)
HDR     := $(wildcard core/*.h) $(wildcard features/*/*.h)

all: build/tests build/crash-test build/stress-test build/demo build/demo-checkpoints build/btrfs-shell build/fs-shell

build/tests: tests/tests.c $(SRC) $(HDR) | build
	$(CC) $(CFLAGS) $(INC) -o $@ $(SRC) $<

build/crash-test: tests/crash_test.c $(SRC) $(HDR) | build
	$(CC) $(CFLAGS) $(INC) -o $@ $(SRC) $<

build/stress-test: tests/stress_test.c $(SRC) $(HDR) | build
	$(CC) $(CFLAGS) $(INC) -o $@ $(SRC) $<

build/demo: demo/demo.c $(SRC) $(HDR) | build
	$(CC) $(CFLAGS) $(INC) -o $@ $(SRC) $<

build/demo-checkpoints: demo/demo_checkpoints.c $(SRC) $(HDR) | build
	$(CC) $(CFLAGS) $(INC) -o $@ $(SRC) $<

build/btrfs-shell: tools/btrfs-shell.c $(SRC) $(HDR) | build
	$(CC) $(CFLAGS) $(INC) -o $@ $(SRC) $<

build/fs-shell: tools/fs-shell.c $(SRC) $(HDR) | build
	$(CC) $(CFLAGS) $(INC) -o $@ $(SRC) $<


build:
	mkdir -p build

test: build/tests build/crash-test build/stress-test build/btrfs-shell
	./build/tests
	./build/crash-test
	./build/stress-test
	./tests/shell_test.sh

demo: build/demo build/demo-checkpoints
	./build/demo
	./build/demo-checkpoints all

shell: build/btrfs-shell
	./build/btrfs-shell disk.img

clean:
	rm -rf build disk.img

.PHONY: all test demo shell clean
