# Pre-copy dirty-run planning

## Objective and existing path

This change improves the calculation of framebuffer copy ranges in the existing
synchronous migration worker. It keeps the migration stream, shared-buffer ABI,
DMA submission path, and cursor publication ordering intact. The common worker
also transfers the final dirty data during stop-copy; it uses the same corrected
range arithmetic.

The source path is:

1. The driver collects dirty bits into the shadow bitmap and includes a snapshot
   in the current frame's private message buffer.
2. `gim_mig_vf_dirty_fb_copy()` selects dirty framebuffer ranges that fit the
   available contiguous part of the migration ring.
3. `amdgv_vf_fb_copy()` submits a synchronous libgv copy for each range.
4. The worker publishes the ring cursor after copy completion and the existing
   DMA/CPU memory barriers. QEMU can then acquire the produced bytes.

The destination uses the same range selection with the copy direction reversed.
It retains each ring range until the synchronous framebuffer import completes.
See [the shared-buffer design](migration-shmem.md) for lease ownership and
session teardown.

## Boundary problem

The previous selector extended a contiguous run only when its byte length was
strictly smaller than the remaining window. A run that exactly filled the
window therefore required an additional copy for its last page. It also formed
the range length from whole pages before applying the starting page's offset;
a partially consumed page requires that offset to be subtracted first.

For four adjacent dirty pages and a window of four pages, starting at offset
zero, the structural copy sequence changes from three pages followed by one
page to one four-page request. This is a reduction from two
`amdgv_vf_fb_copy()` calls to one for that input. It is not a measured GPU
throughput result. libgv can still split work internally, for example when
handling bad pages.

## Planner and invariants

The small production helper `gim_mig_dirty_run_plan()` lives in
`gim/gim_shim/gim_mig_transfer.h` and is compiled directly into the software
tests. Its inputs are:

| Input | Meaning |
| --- | --- |
| `first`, `end` | Half-open interval of consecutive dirty pages |
| `page_size` | The runtime dirty-page size |
| `offset` | Already consumed bytes in the first page |
| `window` | Remaining bytes before the current ring-window boundary |

The calculation is:

- Available dirty bytes: `(end - first) * page_size - offset`.
- Copy length: the smaller of those bytes and `window`.
- Framebuffer offset: `first * page_size + offset`.
- Next page: `first + (offset + length) / page_size`.
- Next page offset: `(offset + length) % page_size`.

The helper requires a nonzero power-of-two page size, an offset inside the page,
a nonempty run, and a nonempty window. It bounds `end` before multiplication so
the byte addresses, available length, and cursor advance fit in 64 bits.
Rejected input leaves the output unchanged. A successful result has a positive
length, stays inside both the dirty run and ring window, and identifies exactly
the fully consumed pages and the possible remaining partial page.

The worker continues to use Linux `find_next_bit()` and `find_next_zero_bit()`.
The zero-bit search stops no later than
`min(bitmap_bits, first + ceil((offset + window) / page_size))`, avoiding a scan
through the rest of a large dirty run when only a smaller ring window is
available. If `offset` is nonzero, the current page must still be dirty; skipping
to a later page in that state is rejected.

## Integration and lifetime

The planner returns values without changing the bitmap or worker cursor. The
worker passes its framebuffer offset and length to the existing synchronous
copy API. Only success clears the fully consumed bitmap bits and commits
`next_bit`/`next_offset`; a partial last page stays dirty for the next window.
The source and destination share this implementation.

The outer ring worker still truncates work at the ring end, observes the
configured dirty-page granularity, and publishes its cursor after the existing
barriers. Abort, closing, and device-death checks remain between copy requests.
Teardown still joins that worker before removing DMA/GART registrations and
dropping buffer references. This change introduces no asynchronous request,
batch submission, new buffer, lock, or ABI field.

The accompanying cleanup removes the write-only `total_bytes_fd` and
`left_bytes_fd` fields, unused `ring.enabled`, unused `is_copy` and state
parameters, an unused size-helper return value, and unreachable statements.
The `stream` object remains the owner of frame accounting. State transitions,
single/multi-lease handling, and lifecycle guards retain their existing behavior.

## Software validation

`test-dirty-runs.c` calls the production planner. Its independent reference
enumerates the original dirty bytes one by one, then checks each planned range
against the next contiguous bytes in that reference. It verifies source ring
contents, destination framebuffer contents, untouched clean bytes, exact cursor
advance, and retention of partially consumed pages. Guard bytes surround the
modeled ring.

Each seed covers 16,065 transfer scenarios, plus arithmetic and invalid-input
checks:

- All 64 six-page bitmaps, every starting offset in an eight-byte modeled page,
  four window sizes, and three ring starting positions; empty bitmaps use
  offset zero.
- Exact fill, one-byte windows, partial pages before a clean gap, ring wrap,
  bitmap word boundaries, and a final partial bitmap word.
- 10,000 randomized bitmaps, page sizes, offsets, window sizes, and ring starts.
- Arithmetic with 4 KiB, 2 MiB and 4 MiB page sizes, the maximum representable
  window, invalid page sizes/offsets, empty runs/windows, and overflow rejection.

Normal and ASan/UBSan runs use the same helper and seeded inputs. The complete
local entry point also runs the existing parser, lease queue and concurrent
transport tests, followed by the 32/64-bit ABI checks. The fork CI runs that
entry point with both fixed seeds and includes this test automatically.

```sh
gim/tests/migration-shmem/run-software-tests.sh
GIM_MIG_SIM_SEED=0x05ac31e7 gim/tests/migration-shmem/run-software-tests.sh
```

The byte oracle executes CPU memory copies; bitmap discovery and GPU submission
are modeled. Kernel module compilation checks the production Linux bitmap
integration. Hardware acceptance measures actual SDMA copy counts, pre-copy
throughput, guest workload impact, and final data integrity separately.

### Validation results

The following checks passed locally on 2026-12-06 with GCC 14.2.0:

| Check | Result |
| --- | --- |
| Seed `0x817ab523`, normal and ASan/UBSan | 16,065 scenarios, 8,874,421 stream bytes, 36,164 ring wraps per run |
| Seed `0x05ac31e7`, normal and ASan/UBSan | 16,065 scenarios, 8,859,765 stream bytes, 36,168 ring wraps per run |
| Existing parser, lease queue and concurrent transport tests | Both seeds passed normally and under ASan/UBSan |
| 32/64-bit ABI sizes, offsets and eight ioctl encodings | Passed; ABI header unchanged and identical to the paired QEMU header |
| Linux 6.12.118 module build with repository `-Werror` flags | Passed, including `gim.ko` linking, MODPOST and BTF generation |

The local sanitizer runs disabled LeakSanitizer in the ptrace environment;
ASan and UBSan remained enabled. The fork workflow enables leak detection.
No GPU performance result is inferred from these software checks.
