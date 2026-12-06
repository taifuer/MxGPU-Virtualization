#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

test_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
compiler=${CC:-cc}
objcopy_tool=${OBJCOPY:-objcopy}
build_dir="$test_dir/build/abi"
mkdir -p "$build_dir"

# Linux x86 UAPI asm headers serve both compiler modes. Distribution multilib
# libc is unnecessary because the fixture is freestanding and never linked.
includes=(-I"$test_dir/../../inc")
machine=$("$compiler" -dumpmachine)
if [[ -d "/usr/include/$machine" ]]; then
    includes+=(-isystem "/usr/include/$machine")
fi
if [[ -d /usr/include/x86_64-linux-gnu && "$machine" == x86_64* ]]; then
    includes+=(-isystem /usr/include/x86_64-linux-gnu)
fi
for bits in 32 64; do
    "$compiler" -std=c11 -Wall -Wextra -Werror -ffreestanding -m"$bits" \
        -DABI_BITS="$bits" "${includes[@]}" -c "$test_dir/abi-check.c" \
        -o "$build_dir/abi-$bits.o"
    "$objcopy_tool" --only-section=.rodata -O binary \
        "$build_dir/abi-$bits.o" "$build_dir/abi-$bits.bin"
    test "$(wc -c < "$build_dir/abi-$bits.bin")" -eq 52
    printf 'PASS: ABI -m%s static assertions (5 sizes, 15 offsets, 8 ioctls)\n' "$bits"
done
cmp "$build_dir/abi-32.bin" "$build_dir/abi-64.bin"
printf 'PASS: 32/64-bit ABI constant tables are byte-identical\n'
sha256sum "$test_dir/../../inc/gim_mig_shmem.h"
