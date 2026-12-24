# Subsequent camera iteration: separate the native PD scratch

This patch is based on the Wave32 camera changes in published a302242
(Wave31 comparison 86a9b6d; userland 3b33f37545ece83102a58a774d26643a8dde10ba).
camera-wave32-zztune.patch applies after camera-wave32-zsl.patch. No ISP
math, colour, exposure, autofocus settling, or kernel/DMA ABI is changed.

## Why the split is safe to test

Both existing native drivers use one uio and consecutive uiomove operations:
wcam_dev_read in xnu/files/bsd/dev/annibale/annibale_camera_waffle.inc, and
cam_native_read in annibale_camera_profile.inc. Each writes the header,
then the completed RAW plane, then optional phase-detection data, subject
to the remaining uio bytes; the former holds its driver lock throughout.
Apple documents that [readv fills each vector in order](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man2/readv.2.html).
One readv after one successful CAMIOC_CAPTURE therefore receives the same
byte sequence, same capture header and same completed DMA slot with two
user-owned destinations. The first vector stops at the current *native
mode* RAW size, not the maximum allocated size. The second vector is one
private synchronous PD scratch. RAW and PD are not read in separate
syscalls, no DMA mapping is exposed to the application, and no kernel
buffer is retained. Only the RAW user allocation is swapped into ZSL.

If the PD scratch cannot be allocated before capture, select the existing
ordinary main-only read path and retain contrast AF. A failed, interrupted,
short or mismatched readv is never retried with read or another capture in
the same request. Reject absent or incomplete PD rather than reading stale
scratch. Oversize but intentionally bounded PD still leaves the main frame
valid; the PD consumer rejects the truncated phase data. The synchronous
AF pass is the only consumer of the separate scratch, before the RAW
allocation can be published to ZSL. Stop joins queues before freeing.

## Validation

Replay all eight camera patches from the same fixed upstream; the new
regression is already in the camera-media-library CI job:

    python3 tools/waffle/tests/test_camera_pd_read.py <userland>/src/services

The fixture compiles the actual new camera_native_frame and actual
wcam_dev_read together against a bounded, vector-aware host uio double.
It checks one DMA-ready slot (not the next writer), lock ownership across
the three uiomove calls, buffer guards, native size changes, absent PD,
oversize/truncated/invalid geometry, ordinary main-only read, hardware
capture failure, read interruption, wrong header/sequence, missing PD
slot and loss of DMA readiness. The ordinary read path is selected only
before a frame read. No short/error path issues another read or ioctl.
The rest of the ZSL real-pthread suite still checks saturation, failed
allocations, readers crossing format invalidation/stop, and restart.

All six camera suites passed on a clean offline replay using Windows GCC
16.1 normally and with UBSan/bounds traps. Windows GCC did not have its
AddressSanitizer library. The existing Ubuntu 24.04 WSL GCC 13.3 environment
did: all six suites also passed with address, undefined and strict bounds
sanitizers, leak detection and non-recovering errors. This is evidence for
the tested source routines/host doubles, not a successful iPhoneOS build
or completed real hardware capture.

## Same-host comparisons

Each ZSL trial used an identical synthetic RAW/PD capture, 4 warm rotations
and 80 measured frames, six balanced permutations across the three variants.
Only the actual record helpers' stages were timed (not input fill or camera
read); memory is counted requested allocation size, not process RSS.

| Capture | Wave31 requested peak | Wave32 prior peak | PD split peak |
|---|---:|---:|---:|
| 4096x3072, max QPD | 82,575,960 B | 98,304,600 B | 82,575,960 B |
| 3280x2464, no PD | 50,660,440 B | 50,660,440 B | 50,660,440 B |

Exactly **15 MiB** of redundant rear-camera phase scratch is removed from
the four ZSL allocations. Wave31 used 15,728,760 B additional RAW copy per
rear frame and 10,132,088 B per front frame. Both current variants use zero
additional ZSL RAW copy and zero allocation in the warmed ring. All versions
skip publication on saturation, no extra copy. In host stage-only timing,
Wave31 was 1.169/0.719 ms per rear/front frame and both later versions were
below approx 1 microsecond; do not infer camera frame rate from this.
Actual readv-vs-read kernel/handset time is unmeasured.

No HDR change was made. Initial ten-pair comparison showed rear
all-rejected synthetic HDR 49.77 -> 54.00 ms, but this did not repeat:
twelve balanced trials of the exact W31, exact W32 and a lazy-LUT candidate
were 52.915 / 52.874 / 53.176 ms. The lazy candidate was also not preferable
on mixed/accepted frames (360.105 / 329.879 / 333.839 and 302.456 / 258.175 /
277.439 ms). All complete outputs were byte-exact. A subsequent all-scenario
retest again did not reproduce the first all-rejected regression. Keep the
existing W32 math rather than optimize timing noise or trade away accepted
burst performance.

Next device gate: capture Mode21 RAW and QPD with native geometry, switch to
shorter movie mode and back, verify sequence, PD validity and autofocus
convergence after each transition, and compare capture/preview timing and
peak memory. This patch does not fix or estimate optical exposure start / IMU
offset, change sensor mode, or claim device-level speedups.
