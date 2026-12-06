# SPDX-License-Identifier: MIT
CC ?= cc
CPPFLAGS += -I../../inc -I../../gim_shim
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Werror -UNDEBUG

.PHONY: all check sanitize abi-check clean
all: build/test-transfer build/test-queue build/test-concurrent build/test-dirty-runs build/hardware-abi

build:
	mkdir -p $@

build/test-transfer: test-transfer.c ../../gim_shim/gim_mig_transfer.h ../../inc/gim_mig_shmem.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@

build/test-queue: test-queue.c ../../gim_shim/gim_mig_queue.h ../../gim_shim/gim_mig_transfer.h ../../inc/gim_mig_shmem.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@

build/test-concurrent: test-concurrent.c ../../gim_shim/gim_mig_queue.h ../../gim_shim/gim_mig_transfer.h ../../inc/gim_mig_shmem.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread $< -o $@

build/test-dirty-runs: test-dirty-runs.c ../../gim_shim/gim_mig_transfer.h ../../inc/gim_mig_shmem.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@

build/hardware-abi: hardware-abi.c ../../inc/gim_mig_shmem.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@

check: build/test-transfer build/test-queue build/test-concurrent build/test-dirty-runs
	./build/test-transfer
	./build/test-queue
	./build/test-concurrent
	./build/test-dirty-runs

abi-check:
	CC="$(CC)" ./check-abi.sh

sanitize: | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer test-transfer.c -o build/test-transfer-sanitize
	./build/test-transfer-sanitize
	$(CC) $(CPPFLAGS) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer test-queue.c -o build/test-queue-sanitize
	./build/test-queue-sanitize
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -fsanitize=address,undefined -fno-omit-frame-pointer test-concurrent.c -o build/test-concurrent-sanitize
	./build/test-concurrent-sanitize
	$(CC) $(CPPFLAGS) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer test-dirty-runs.c -o build/test-dirty-runs-sanitize
	./build/test-dirty-runs-sanitize

clean:
	rm -rf build
