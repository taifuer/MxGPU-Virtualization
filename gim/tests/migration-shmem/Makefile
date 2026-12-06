# SPDX-License-Identifier: MIT
CC ?= cc
CPPFLAGS += -I../../inc -I../../gim_shim
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

.PHONY: all check sanitize clean
all: build/test-transfer build/test-queue build/hardware-abi

build:
	mkdir -p $@

build/test-transfer: test-transfer.c ../../gim_shim/gim_mig_transfer.h ../../inc/gim_mig_shmem.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@

build/test-queue: test-queue.c ../../gim_shim/gim_mig_queue.h ../../gim_shim/gim_mig_transfer.h ../../inc/gim_mig_shmem.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@

build/hardware-abi: hardware-abi.c ../../inc/gim_mig_shmem.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@

check: build/test-transfer build/test-queue
	./build/test-transfer
	./build/test-queue

sanitize: | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer test-transfer.c -o build/test-transfer-sanitize
	./build/test-transfer-sanitize
	$(CC) $(CPPFLAGS) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer test-queue.c -o build/test-queue-sanitize
	./build/test-queue-sanitize

clean:
	rm -rf build
