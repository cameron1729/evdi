# Experimental GPU capture branch

This branch preserves the EVDI changes developed alongside
[Vino's `gpu-encoder-prototype` branch](https://github.com/cameron1729/Vino/tree/gpu-encoder-prototype).
The [driver overview](https://github.com/cameron1729/Vino/blob/gpu-encoder-prototype/docs/gpu-handover.md)
records the current integration status and next work. Its EVDI base is upstream `v1.15.1`, commit
`33b7b3c9f7c77157c2b1b0c5a40cebe19b8ba110`. All 41 module source files at
that base matched the installed package and the isolated build input exactly.

## Capture options

- `copy_batch_rows` batches CPU copies of full-width rows. Zero preserves
  the existing copy path.
- Experimental shared capture ABI 2 lets Vino copy the imported framebuffer
  to private GPU storage without a CPU pixel copy. It requires a matching
  ABI 2 worker. A version 1 acquire request fails before any state changes.

### Experimental ABI 2

Only the connected painter with `CAP_SYS_ADMIN` in the initial user
namespace may acquire the original AMDGPU DMA-buf. Its file may be
writable and may outlive the capture token. The managed Vino supervisor
performs ACQUIRE on the worker's DRM file and passes the buffer and fence
only to its trusted desktop worker. The worker uses the original as a GPU
copy source. After GPU completion it asks the supervisor to issue RELEASE
on the same DRM file. The kernel checks are unchanged.
The kernel accepts only linear, single-plane XRGB8888 at
1920×1080, with zero offset, bounded row and allocation padding and
separate cursor events.

The acquire ioctl snapshots previous writers in a ready sync file.
The worker must check the source buffer's implicit synchronisation policy,
wait for readiness, submit the GPU copy on the same Radeon using the
original reservation, wait for completion and release the token before
publishing the private snapshot. This design relies on AMDGPU command
submission ordering the copy with other GPU users of that reservation.
Explicit synchronisation, CPU writers and submissions that bypass the
reservation are unsupported.

The one-second timer can acknowledge a pending flip independently of the
worker. Expiry or cancellation invalidates the snapshot. Holding the file
open no longer holds a software read fence on the compositor. The timer
does not complete GPU work. GPU job lifetime and recovery remain the
responsibility of the graphics driver. Normal desktop use cannot establish
ordering and recovery under every compositor or GPU failure.

## ABI 2 checks on 28 December 2026

The isolated build for `7.0.0-44-generic` matched this branch's modified
sources. The candidate source version is `325B3E6F728B1837DC1F897`.
All 69 host checks passed under ASan and UBSan, including stale releases
after terminal switches. The VT callback invalidates a lease without
sleeping or joining the timer. The temporary module then loaded under
DisplayLinkManager with batching disabled. Both screens retained their
layout and shared capture passed read-only preflight on cards 0 and 2.
The temporary test left the installed stock module unchanged.

Vino observed a pending copy fence on a private AMDGPU allocation and
checked the result after completion on the Radeon 780M. Its dual private
benchmark saw 90% lower calling-thread CPU time for the copy alone.
See [the build and measurements](https://github.com/cameron1729/Vino/tree/gpu-encoder-prototype/docs/results/gpu-capture-20261228)
in the companion working tree.

The first one-minute ABI 2 desktop run completed 6,499 GPU copies across
the Dell and BenQ with zero CPU repairs or Vulkan validation errors.
DisplayLinkManager resumed and the saved layout returned automatically.
Vino measured 0.24 CPU ms per capture against 2.52 ms on the earlier
stock EVDI run. Desktop activity and power profiles differed. See
[Vino's shared capture results](https://github.com/cameron1729/Vino/blob/gpu-encoder-prototype/docs/gpu-shared-capture.md)
for counters and limitations.

The managed service also drove both displays with an unprivileged worker
and a privileged supervisor. Protocol 2 keeps recurring capture ioctls
in the supervisor. This resolved the initial stutter on the test laptop.
Real GPU resets and stalled clients still need testing. Vino stages a
private DKMS build for future boots and keeps the vendor module available
for fallback. See the [daily service](https://github.com/cameron1729/Vino/blob/gpu-encoder-prototype/docs/gpu-daily.md)
and [module guide](https://github.com/cameron1729/Vino/blob/gpu-encoder-prototype/docs/gpu-daily-module.md)
for activation, supported kernels, outstanding boot checks and rollback.

## Preserved ABI 1 validation

The October proxy implementation matched Vino's isolated
`prepared-proxy/after` build byte for byte. The original and candidate kernel builds passed on
`7.0.0-34-generic`, along with 47 host fault-injection and lifetime checks under
ASan and UBSan. The candidate source version was `9F72611562082A8AFD64D95`.

On 23 December 2026 both modules also built in isolation for `7.0.0-44-generic`.
The rebuilt original matched the installed and loaded EVDI source version.
The candidate retained the source version above, matched the ABI 1 module
sources and passed all 47 host checks. The installed module remained loaded.
Copy batching has had live desktop trials. The ABI 1 proxy had private
DMA-buf checks only.

## Companion files

The companion Vino checkout retains the following integration, build and
recovery tools, fault harness and reports.

- `tools/gpu/evdi-copy-batching.patch`
- `tools/gpu/evdi-shared-capture.patch`
- `tools/gpu/evdi-shared-capture.h`
- `tools/gpu/evdi-shared-capture-test.c`
- `tools/gpu/prepare-evdi-shared.py`
- `tools/gpu/evdi-module-trial.py`
- `docs/gpu-shared-capture.md`
- `docs/results/gpu-capture-20261228/kernel-build-report.json`
- `docs/results/gpu-shared-capture-20261021/kernel-build-report.json`

This branch contains source only. Creating it does not install a module or
change the active display stack.
