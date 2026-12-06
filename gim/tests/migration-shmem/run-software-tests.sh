#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

test_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
export GIM_MIG_SIM_SEED=${GIM_MIG_SIM_SEED:-0x817ab523}
export GIM_MIG_SIM_ROUNDS=${GIM_MIG_SIM_ROUNDS:-8}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}
printf 'Shared migration software checks: seed=%s rounds=%s\n' \
    "$GIM_MIG_SIM_SEED" "$GIM_MIG_SIM_ROUNDS"
"${CC:-cc}" --version
make -C "$test_dir" all check abi-check
make -C "$test_dir" sanitize
