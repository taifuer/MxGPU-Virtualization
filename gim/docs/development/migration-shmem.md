# Shared migration buffers

This experimental extension lets a paired QEMU access the existing GIM migration
ring through a separate buffer file. It removes `copy_to_user()` and
`copy_from_user()` for the large migration payload. The GPU still transfers VRAM
through SDMA, the network stack still has its normal transport costs, and the
small manifest is copied into a private kernel buffer for validation and import.
The MIG_VERSION=1 migration byte stream is unchanged.

The implementation is based on GIM 9.4.0.K. The migration-capable VF IDs in
`amd-vfio-pci` are `1002:74b6`, `1002:75b0`, and `1002:75b8`. The existing ASIC,
firmware, guest driver, IOMMU dirty tracking, and migration setup requirements
continue to apply. This extension does not add migration support to another GPU
family.

## Scope and negotiation

The private interface is defined in `gim/inc/gim_mig_shmem.h`. Its ioctl type and
signature are project-specific; they are not a Linux VFIO upstream ABI. Both
repositories must use the same header. The original mode supports the normal
QEMU migration channel with one outstanding span per data fd. The additive
`CAP_MULTI` extension allows several spans for parallel transport channels.
Both modes require whole-span completion. A transport failure cancels the
complete session; partial commits remain unsupported.

A migration data fd initially uses the existing read/write stream interface.
Shared mode is selected before transferring payload:

1. `QUERY` returns the signature, version, direction, session generation, buffer
   size, maximum transfer size, and supported features.
2. `GET_BUFFER` returns a close-on-exec buffer fd for the requested generation.
3. Map the entire buffer with `MAP_SHARED`, offset zero. The source uses
   `PROT_READ`; the destination uses `PROT_READ | PROT_WRITE`.
4. `SET_MODE(SHARED)` switches payload access to the span interface.

For parallel transport, require `CAP_MULTI`, issue `QUERY_MULTI` with the current
generation, and select `SET_MODE(SHARED_MULTI)` instead. `QUERY_MULTI` reports
`max_leases`, currently 64. The original 48-byte `QUERY`, 40-byte span structures,
and version number remain unchanged. Old clients can ignore the new capability
and retain the original single-span behavior.

The ring is 32 MiB. Each returned span is contiguous and at most 1 MiB. All
control requests carry an exact `argsz`, zero input flags, and the current
session generation. `GET_BUFFER` and `SET_MODE` also require zero reserved
fields. The mapping must be established before switching modes. A successful
switch is irreversible for that session; switching between the two shared modes
or calling read/write returns `EBUSY`. If multifd will be used after pre-copy,
select `SHARED_MULTI` when the initial data fd is opened. It can also serve a
sequential main-channel phase. Without a successful switch, legacy read/write
remains available.

## Span protocol

| Direction | Acquire | Completion | Readiness |
| --- | --- | --- | --- |
| Source | `PEEK` | `RELEASE` | `POLLIN` |
| Destination | `RESERVE` | `COMMIT` | `POLLOUT` |

An acquire request supplies the desired length and zero token/offset. On
success, the driver returns a nonzero token, the generation, offset, and length.
Completion must echo all four fields exactly with zero flags. A stale
generation, wrong token, shifted offset, partial completion, duplicate
completion is rejected without advancing the ring. A second outstanding acquire
in `SHARED` returns `EBUSY`. In `SHARED_MULTI`, acquiring beyond the queue capacity
returns `EAGAIN`. The user may access only its outstanding spans; a destination
mapping must not be modified after `COMMIT` or outside a reserved span.

`EAGAIN` means the worker must make progress. Poll the data fd and retry the
same acquire operation. `ENOMSG` means the source pre-copy round is temporarily
exhausted. Final source EOF is a successful `PEEK` with `SPAN_EOF` and zero
length, offset, and token. Only STOP_COPY can produce final EOF. A failed
`copy_to_user()` while returning a new lease leaves no outstanding lease.

A source span is released after QEMU's write has consumed its pointer. The
normal channel flushes before `RELEASE`; asynchronous socket zero-copy requires
a different completion mechanism. On the destination, QEMU fills the complete
span before `COMMIT`. The driver drains WC stores before publishing the write
cursor. The worker advances the read cursor only after synchronous GPU import
has finished.

## Parallel span ordering

The multi-span interface keeps allocation in byte-stream order. A single
userspace producer issues source `PEEK` or destination `RESERVE` in that order;
transport workers may finish the acquired spans in any order. The kernel does
not know a multifd packet's index. The receiver must admit packets in the
existing per-device wire index order before assigning their spans.

Each session has a bounded descriptor queue and a separate claim/reservation
cursor. The original GPU producer and consumer cursors keep their existing
meaning:

| Direction | New cursor | Published cursor | Completion rule |
| --- | --- | --- | --- |
| Source | Next byte to claim with `PEEK` | `ring.rptr`, storage available for GPU reuse | Advance across the contiguous prefix of released spans |
| Destination | Next byte to reserve for network input | `ring.wptr`, data visible to the GPU worker | Advance across the contiguous prefix of committed spans |

A successful out-of-order completion transfers ownership back to the driver,
but its descriptor and bytes remain pinned until all earlier spans finish. It
cannot be completed twice or modified again. The parser processes only the
completed prefix, preserving length fields split between channels or across a
ring wrap. Target finalization rejects any remaining descriptor, including a
completed suffix behind a missing prefix. Source final EOF and temporary
pre-copy exhaustion also wait for the outstanding queue to drain.

Each target `COMMIT` executes a WC write barrier before marking that entry done,
even if an earlier span is missing. A later committing CPU cannot drain another
CPU's pending WC stores. The thread filling a span must complete its memory
writes before handing it to a different completion thread; normal multifd
workers commit their own receive buffers.

The ring remains 32 MiB and each span remains at most 1 MiB. A span never crosses
the physical end of the ring. A packet may therefore require several spans, and
a wire packet may exceed the ring's capacity. Receive it incrementally:
reserve a span, read that span fully, commit it, and continue as credits return.
Do not wait to reserve an entire large packet before allowing reads/commits.
Admission of the next wire index waits until every reservation for the current
packet has been established, so another packet cannot occupy its missing tail.
Parallel payload completion can continue independently after admission.

Readiness includes both descriptor capacity and bytes available at the new
cursor. A full descriptor queue, fully claimed source data, or a fully reserved
destination ring does not report readiness merely because a GPU cursor has not
yet advanced. Closing or failing a session wakes all waiters; it cancels the
whole queue without publishing holes. The existing buffer fd/VMA lifetime and
DMA teardown rules apply to every outstanding span.

The GPU copy worker remains serialized. This extension pipelines the network
channels over the same GPU ring; it does not add simultaneous SDMA producers or
change the migration byte stream.

## Memory and lifetime

There are three independently managed objects:

- The per-VF migration session owns control state, the stream parser, the worker,
  and the current DMA/GART registrations. Each migration allocates a fresh
  session and generation. The active VF and data fd have independent references.
- The buffer object owns individually allocated, zeroed pages. Their direct-map
  attributes are changed to WC before creating a matching WC kernel `vmap`.
  The user VMA also uses WC. The private manifest uses the same allocator and is
  never exported.
- The buffer fd owns a page-object reference. VMAs retain the file reference, so
  they remain valid after both data and buffer fds are closed. Closing the data
  fd first cancels the session and removes DMA/GART access; the surviving VMA
  refers only to the old session's pages. A subsequent session gets fresh pages.

The existing `amdgv_map_sysmem()` external-VA path registers these pages without
assuming ownership. Teardown joins the worker, unregisters GPU/DMA access, and
then releases the session's page references. If libgv reports an unmap failure,
the driver warns and permanently retains the affected buffer's page reference:
the failure may occur before DMA/GART removal, so those pages must not return to
the allocator. Session fields are detached without retrying a potentially
partially completed unmap. The final VMA/file release after a successful unmap removes
the WC kernel mapping, restores the direct-map pages to WB, and frees them. If
cache-attribute restoration fails, the pages are quarantined rather than returned
to the allocator with the wrong attributes.

Shared capability is advertised only if `dma_need_sync()` is false for every
mapped page in every DMA scatterlist segment, for both the ring and manifest.
This version therefore requires coherent mappings without a bounce buffer that
needs explicit CPU/device synchronization. The check covers merged DMA segments,
not only the first scatterlist entry. Source publication orders completed DMA
and CPU writes before the consumer cursor becomes visible. Destination
publication drains WC stores before the worker can submit a GPU read.

The source mapping rejects writes, executable mappings, private mappings,
partial mappings, and nonzero offsets. Later `mprotect(PROT_WRITE)` is also
rejected. All mappings prohibit execution, copying on fork, expansion, and core
file inclusion. Ring cursors, tokens, frame metadata used for control, and DMA
addresses remain in kernel memory.

## Cancellation, reset, and device removal

State transitions serialize per VF. Payload ioctls/read/write serialize per
session; a separate producer lock protects hardware copy and frame generation.
The worker never takes the VF state lock. Teardown sets `closing` and wakes both
wait queues before joining the worker, without holding either the session or
producer lock. A new session is attached only after the previous worker and DMA
registrations have been removed.

Explicit `VFIO_DEVICE_RESET` uses a per-VF begin/end guard around the VFIO core
reset. It revokes the current session and rejects new migration operations until
the reset finishes. Other VFs continue migrating. A successful reset leaves the
VF in RUNNING; a failed reset reports ERROR. Old data fds remain revoked and poll
with an error even after a new session is created.

`VFIO_DEVICE_PCI_HOT_RESET` may affect several PFs. Version 1 conservatively
returns `EBUSY` while any registered GIM VF has an active session, another reset,
or a state other than RUNNING or GIM's initial/default state. With no such VF,
a global migration-start gate is held around the core hot reset. The VFIO core
still checks the request's permissions and affected devices. This policy avoids
canceling another VF's migration because of an invalid hot-reset request.

Closing the VFIO device and VF removal revoke its session. PF removal and system
shutdown remove the PF from the migration registry, revoke every session, join
all workers, wait for existing hardware accessors, and then detach libgv. Old
fds hold a reference to the detached software context but cannot access hardware.
The worker checks libgv's abort flag at 100 ms idle intervals and between GPU
transfers. Cancellation of an already submitted transfer waits for libgv's
synchronous completion or hardware timeout.

Asynchronous AER, sysfs reset, and recovery initiated outside the explicit VFIO
ioctl path retain the underlying driver's recovery behavior. Their hardware
ordering must be validated separately; the periodic abort query does not serve
as a pre-reset DMA fence. Deployment should use the guarded VFIO reset path for
migration recovery until these external paths have dedicated integration tests.

## Stream and state completion

Legacy read/write and shared spans use the same fragmentation accounting.
A length field split across calls or the ring boundary is assembled before it
is interpreted. Frame length is bounded by the manifest plus VF VRAM size and
must match the GPU page granularity. Multiple frames can be handled in one call.

The destination first copies the manifest into private kernel memory and
validates version, checksum, sequence, fixed section locations and sizes, bitmap
granularity, and the VRAM byte count before importing it. STOP requires a complete
stream, no outstanding lease, an empty ring, and completed worker processing.
For a nonempty migration, context, static state, and final dynamic state must all
have been imported. An empty stream retains the existing unused-VF skip behavior.

A successfully drained target drops its session at RESUMING-to-STOP but retains
libgv's target-import marker until STOP-to-RUNNING. The resume operation performs
`rb_decouple` setup and marks guest initialization complete; only then is the
migration state returned to DEFAULT. A new export from this intermediate STOP
state returns `EBUSY` until the imported VF has been resumed or reset. Source
cancellation restores a VF that was suspended before a failed STOP_COPY update.
An allocation/setup failure without an exported session restores a retryable
libgv migration state.

## Build and software tests

The [pre-copy dirty-run planner](migration-precopy-runs.md) documents contiguous
range selection, partial-page boundaries, its production helper integration,
and the independent byte-reference tests.

Use the repository's normal DKMS preparation step and the selected kernel build
directory. The development build was checked against Linux 6.12.118 headers with
the existing `-Werror` build flags, including module linking and BTF generation.
For distributions with separate source headers and generated build headers,
pass both directories to the DKMS preparation step so header detection uses the
source tree. The module build uses the generated build directory.

```sh
gim/dkms/pre-build.sh --with-linux=/path/to/kernel/source --with-linux-obj=/path/to/kernel/build
make -C /path/to/kernel/build M="$PWD/gim" modules
make -C gim/tests/migration-shmem all check abi-check
make -C gim/tests/migration-shmem sanitize
```

`test-transfer.c` compiles the actual production parser and span/ring helpers.
It covers every split position of a frame, byte-at-a-time headers, 10,000 random
fragmentation runs, multiple frames per call, wrap-around ring accounting,
malformed and overflowing lengths, incomplete frames, stale generations, and
mismatched/duplicate/partial lease completion. The sanitizer target uses ASan
and UBSan. `test-queue.c` exercises the production lease queue with all 120
completion orders of a fragmented frame and 80 randomized source/destination
ring simulations. Independent absolute byte counters check wrap-around and
credit accounting; additional cases cover descriptor exhaustion, a completed
suffix behind a hole, canceled generations, malformed deferred headers, and
the single-span queue limit.

`test-dirty-runs.c` verifies the production framebuffer run planner against an
independent byte reference, including exact-fill ranges, partial pages, clean
gaps, ring wrap, exhaustive small bitmaps and 10,000 randomized cases per seed.
Its design and validation results are in the planner document above.

### Concurrent transport simulation

`test-concurrent.c` runs the production queue, span matching, ring arithmetic,
and fragmented-stream parser with pthreads. Each simulated session has a device
worker, an ordered acquirer, and four independent transport completion workers.
Payload accesses happen outside the control mutex; cursors advance only after
the corresponding transfer completes. Independent absolute byte positions and
byte-for-byte payload comparison check the modulo ring and publication order.
Payload bytes mix in the high absolute-position bits so a stale payload at the
same ring offset is distinguishable across wraps.

The default seed and eight rounds execute 148 modeled sessions, including 50
cancellations, with lease limits 1, 4 and 64. They cover:

- Random fragment sizes, ring wrap, out-of-order completion and duplicate or
  wrong-generation acknowledgements during concurrent producer/consumer work.
- Partial transport failure, cancellation of the whole queue, late completions
  after cancellation, and a complete new generation after every randomized
  partial-transfer failure.
- A deliberately stalled oldest lease with all 63 later entries complete.
  Both directions exercise saturation, resumed progress, and cancellation while
  the completed suffix remains pinned behind that hole.
- Reuse of identical token/offset/length values in a new generation, verifying
  that every old-generation acknowledgement is rejected.

Workload seeds are reproducible; pthread scheduling varies between runs.
Failures print the seed, generation, direction, queue limit and assertion.
Condition waits and a per-session timeout turn stalled progress into a test
failure. Set `GIM_MIG_SIM_SEED` and `GIM_MIG_SIM_ROUNDS` to reproduce or extend a
run. Normal and sanitizer binaries use the same production helpers.

The device transfer and session-closing scaffold are test models. These runs
exercise CPU memory and pthread synchronization, not GPU SDMA, WC memory
ordering, kernel krefs, VFIO file operations, module removal or AER/sysfs reset.
The actual driver lifetime and hardware acceptance remain covered by the
hardware procedures below; no recovery hook is changed by the simulation work.

### Local entry point and ABI checks

The complete software entry point builds the hardware utility without running
it, runs all helper tests, checks the ABI, then repeats the helper tests under
ASan and UBSan. It needs an x86 Linux C toolchain with pthread/sanitizer support,
Linux UAPI headers, GNU make, Bash and binutils; a GPU and kernel build tree are
not needed.

```sh
gim/tests/migration-shmem/run-software-tests.sh
GIM_MIG_SIM_SEED=0x05ac31e7 GIM_MIG_SIM_ROUNDS=8 \
    gim/tests/migration-shmem/run-software-tests.sh
```

In environments running the process under ptrace, use
`ASAN_OPTIONS=detect_leaks=0:halt_on_error=1` to disable LeakSanitizer while
retaining ASan and UBSan. The hosted workflow enables leak detection.

`check-abi.sh` compiles `abi-check.c` separately with `-m32` and `-m64`, asserting
five structure sizes, 15 field offsets and all eight fixed ioctl encodings.
It compares the emitted constant tables byte-for-byte and prints the header
SHA-256. The check is compile-only and needs no 32-bit libc/linker. It validates
this repository's header; comparing the paired QEMU header is a separate
integration check.

### Fork CI

`.github/workflows/migration-shmem.yml` runs only in
`taifuer/MxGPU-Virtualization`. Pushes and pull requests touching the migration
helpers, ABI, tests or documentation trigger it; manual dispatch is also
available. Two fixed seeds run the complete local entry point on Ubuntu 24.04.

The workflow uses `contents: read`, disables checkout credential persistence,
and pins the checkout and artifact actions to commits. It checks out only this
repository and performs no repository writes. Build/test output is retained as
an artifact for 14 days, including compiler identification, seeds, simulated
session counters and ABI results. Hardware tests and kernel-module loading are
outside this workflow.

## Hardware ABI selftest

Use a dedicated VF already bound to `amd-vfio-pci`, with its IOMMU group available
to the test. The utility opens a legacy VFIO container/group, moves the device
through migration states, and cancels or resets it. It must be run without a VM
using that VF. Substitute its PCI BDF:

```sh
sudo gim/tests/migration-shmem/build/hardware-abi 0000:41:00.1 target 100
sudo gim/tests/migration-shmem/build/hardware-abi 0000:41:00.1 source 100
sudo gim/tests/migration-shmem/build/hardware-abi 0000:41:00.1 target 100 reset
sudo gim/tests/migration-shmem/build/hardware-abi 0000:41:00.1 target 100 multi
sudo gim/tests/migration-shmem/build/hardware-abi 0000:41:00.1 source 100 multi
sudo gim/tests/migration-shmem/build/hardware-abi 0000:41:00.1 target 100 multi reset
```

The utility checks negotiation, mapping restrictions, permanent source read-only
access, failed result-copy rollback, one-lease exclusivity, mismatched and
duplicate completion, fragmented-prefix COMMIT, read/write exclusion, VMA
survival after both fds close, old/new buffer isolation, repeated generations,
and explicit VF reset revocation. Unsupported coherent DMA capability exits
with status 77. A source VF with no initialized workload may produce final EOF
without a payload; the utility accepts that existing skip behavior.

The `multi` variant fills the descriptor queue with one-byte spans, completes
the suffix in reverse order, and checks that acquisition and poll remain blocked
behind the oldest lease. Completing that lease returns capacity. The test leaves
a new lease outstanding for the close/reset checks. On the target it commits a
valid but incomplete length prefix, less than one GPU page, then cancels before
hardware import. The original invocation continues to test the single-span ABI.

This utility does not validate guest execution or full VRAM restoration. The
hardware acceptance run also needs the paired QEMU build and two compatible
hosts, with shared migration enabled at both ends:

- Compare legacy and shared paths using identical guest workloads and transfer
  settings. Verify application checksums, restored VRAM, guest progress after
  resume, total duration, downtime, CPU utilization, and bytes transferred.
- Run pre-copy and direct STOP_COPY, cancellation during source PEEK and target
  RESERVE, a blocked destination, connection failure, and at least 100 repeated
  migrations. Check dynamic-state restoration and `rb_decouple` on the target.
- Retain old buffer VMAs while starting a new session. Exercise data-fd-first and
  VMA-first closure, abrupt process exit, and VF reset while a lease is outstanding.
- Inject page allocation, anon-inode allocation, and user-copy failures and retry
  without reloading the module. Exercise PF unbind and shutdown with an exported
  VMA. Run with KASAN, lockdep, DMA-API debugging, and kmemleak where available.
- Check that an ordinary VF reset leaves another VF's migration intact and that
  a hot reset is rejected while any protected migration/state is present.
- Exercise multifd with a slow first channel, later channels completing first,
  a packet larger than the ring, a packet split at the ring end, descriptor
  exhaustion, and connection failure while completed spans remain behind a
  hole. Confirm that the migration SYNC boundary waits for all earlier source
  completions and that the target never publishes bytes from a later wire index
  ahead of an earlier packet.

The implementation has software build/test results. Physical GPU migration,
performance, fault-injection, AER, and removal acceptance results require the
hardware runs above.
