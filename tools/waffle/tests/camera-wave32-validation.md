# Wave 32 camera: performance, ownership and focus validation

Baseline: published Wave31 kernel integration 3cd483d, userland
3b33f37545ece83102a58a774d26643a8dde10ba plus the five Wave31 camera patches.
The two Wave32 patches apply after those. The normal camera build runs all
five host tests before the iphoneos arm64e compilation:

    python3 tools/waffle/tests/test_camera_capture.py <userland>/src/services
    python3 tools/waffle/tests/test_camera_postprocess.py <userland>/src/services
    python3 tools/waffle/tests/test_camera_zsl.py <userland>/src/services
    python3 tools/waffle/tests/test_camera_focus_frames.py <userland>/src/services
    python3 tools/waffle/tests/test_camera_exposure.py <userland>/src/services/camera_isp.c

Here <userland> means the upstream repository's inner userland directory.
All seven camera patches were replayed offline onto the pinned upstream
revision, and all five suites ran against that clean result. Set CC=gcc
on Windows. The postprocess fixture uses a frozen Wave31 scalar reference
and compares entire output buffers under both -ffp-contract=off/fast:
all four CFA layouts, edge dimensions, odd height/strides, clipping and
gain boundaries, HDR aliasing and missing candidates, Y-plane padding,
and the LTM second-allocation failure. These host tests do not execute
the iOS framework or qualify the handset's image/profile calibration.

## Host performance (not handset / end-to-end speed)

Run test_camera_postprocess.py with an additional --bench to reproduce.
Windows x86 GCC -O2, one warmup then six alternating measured trials per
case; timing includes only the indicated mathematical routine. The
outputs of each measured pair were also checked byte-for-byte.

| Routine | 4096x3072, old -> new | 3280x2464, old -> new |
|---|---:|---:|
| RAW10 merge (three candidates, synthetic texture/noise) | 159.5 -> 146 ms | 101 -> 93.5 ms |
| Local tone map Y | 59 -> 39 ms | 57.5 -> 45 ms |
| Unsharp Y | 70.5 -> 61 ms | 54.5 -> 50.5 ms |

The merge precomputes the exact 1024 reciprocal weights, LTM precomputes
per-column interpolation (falls back to the original formula if optional
allocation fails or the width is outside the supported table limit), and
USM reuses exact integer vertical sums. No quality knobs, frame drops,
colour matrices, or approximated reciprocal instructions were used.

In a separate disposable benchmark the two actual ZSL record routines
handled two 240-frame warm runs each, 4096x3072 RAW10 and maximum QPD
allocation. Synthetic input fill, not part of the measured stage, was
identical. Old memcpy insertion took 1.23–1.27 ms per frame on this host;
new insertion was below 1 microsecond, near the timing resolution.
This excludes kernel capture/read, ISP, rendering, encoding, scheduler,
real scene motion and thermal effects.

## RAW ownership contract

Frame memory is ordinary user-owned allocations (no DMA mapping, no new
kernel ABI). A successful capture swaps its completed allocation with an
available ring slot's spare, allocating/expanding a spare only on demand.
While the worker uses the frame it has one counted reader; an async
still job acquires its own counted readers under the stream lock.
The next read always uses the worker's exclusively owned spare. A held
slot is never overwritten. When all slots are held, capture parameters
are invalid, the graph epoch changed, video is recording, or allocation
fails with no adequate spare, the worker keeps its original buffer.
Preview and the independent still RAW reservation/copy remain available.
Old geometry/epoch is invalidated without destroying storage held by
readers; stop joins worker and still queues before final free. HDR will
not mix frames with different reported focus control positions.

The pthread regression holds the frame across real parallel producer
rotations, format invalidation, stop and restart, exercises two separate
still readers, full-ring and allocation failures (including alternate
spare), and checks final reclamation. Four warmed slots stop allocating or
copying. At Mode21 each RAW10 plane is 15 MiB; the native capture buffer
may also include 3.75 MiB QPD, so the four ring allocations may cost
roughly 15 MiB more than the original RAW-only ring. The extra memory is a
bounded trade for eliminating the per-frame 15 MiB copy. It is not a
zero-copy DMA-to-encoder claim; the kernel-to-user copy and still-job copy
remain. Watch allocation fallback and peak resident memory on handset.

**Subsequent PD-split iteration:** camera-wave32-zztune.patch removes the
extra 15 MiB of per-slot PD capacity described above, leaving a single
worker-owned scratch. See [the follow-up validation](camera-wave32-pd-split-validation.md).

## AF validity and attention to actual sensor timing

Wave29 ramtest-verify/log-live.txt (9277, 9889, 12964) recorded three
17-move CDAF cycles of 2.124, 2.199 and 2.208 seconds. Those are older
build timings, not Wave32 results. Wave32 rejects a capture whose reported
DAC does not match the requested position, even after the old four-frame
wait. A failed motion command or prolonged mismatch abandons the invalid
search and returns to the frame-associated reported DAC without adding a
fake score. An accepted score needs nonzero exposure/gain/timing, and
two-frame accumulations reset when those controls differ. Duplicate
positions/degenerate parabolas fall back to the actual best sampled point.
Retain at least the existing settle waits; report actual frame-associated
focus rather than the requested target.

The reported DAC in the current kernel is a lagged successful-write
echo (wcam_dev_shown), not measured Hall position or verified optical
settling. Do not declare faster PDAF/CDAF or change VCM safety limits yet.
Require live AF sequences with valid phase data, motion/CCI failures and
focus charts to evaluate success rate, overshoot and convergence latency.
The kernel's camera timestamp is the host observation of DMA completion;
Wave32 does not guess exposure start, rolling-shutter center, or an IMU
offset. Adaptive AE-stats decimation, true sensor-control frame mapping,
and camera/IMU temporal calibration remain gated on measured device
traces with compatible time domains. No real device or Apple SDK build
was performed in the Windows environment; arm64e/Apple integration is
the normal CI stage. No changes to Wave31 or device state.
