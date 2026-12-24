# Waffle camera: Wave 31 acceptance

## Offline reproduction

Apply the normal userland patches in lexical order to userland commit
`3b33f37545ece83102a58a774d26643a8dde10ba` (the revision in
`waffle-input26.yml`). In the kernel/release checkout, run:

    python3 tools/waffle/tests/test_camera_capture.py <patched-userland>/userland/src/services
    python3 tools/waffle/tests/test_camera_exposure.py <patched-userland>/userland/src/services/camera_isp.c

Set `CC=gcc` in a Windows shell if `cc` is not on PATH. The first fixture compiles
production camera bridge/ISP functions, including still dispatch, RAW10 merge,
both demosaic render entries and crop logic. CoreFoundation, hardware queues
and the inner raster used to exercise allocation fault injection are host doubles.
The fixture checks reference ownership, incremental handler/pool renegotiation,
dropping a queued shot after mode/session replacement, shutter versus HDR-base time, Bayer alignment on equal-score textures, stride
guards, per-frame intrinsics and continued output/recovery after allocation failure.
This is not a Photos, CoreMedia, Metal or arm64 integration test.

## Interpreting the recordings

Wave 29 records real pool failures (`allocateOrReuseBufferPoolsFromSourceNode: -> -12780`)
and repeated format 10/24 restarts. An error code alone does not identify
a colour space or SIFR bit as the root cause. This patch retires an incompatible
old pool on incremental format/size changes. It does not force a colour space or
remove capture modes to hide the failure.

A successful HDR merge can choose an older RAW source for sharpness. Its pixels
are valid, but its timestamp is not the shutter timestamp. The camera now preserves
the current capture timestamp for delivery. It is the host-observed DMA completion
in this driver, **not** calibrated exposure midpoint or a measured camera/IMU offset.
The delivered intrinsic matrix uses the actual frame dimensions, ISP crop and
zoom, with nominal lens FoV; it is not a replacement for calibration data.

## Isolated host timing (not handset performance)

Using GCC -O2 on Windows x86, a 4096x3072 × 3 alternate-frame synthetic RAW10
burst was fed to the old and new merge functions in alternating order. One warmup
and five measured runs per case; all output bytes checked against the reference.
Median merge CPU times: all tiles accepted 170 -> 165 ms, one third rejected
173 -> 145 ms (noisy), all rejected 97 -> 54 ms. The latter skips the unnecessary
per-pixel blend. These cases are not a camera workload distribution or an
end-to-end shutter benchmark.

## On-device acceptance still pending

Use one build identity for kernel, userland, profile and root. Check that the
intended wide profile actually reports mode 21, 4096x3072, not a legacy mode 7.
The following checks are intentionally not reported as host test passes:

| UI path | Evidence required |
| --- | --- |
| Rear/front photo, bright and dim | Fresh photos open from Photos, not just a preview callback; record shutter PTS, encoder completion and asset creation. |
| Rear/front photo -> video -> photo | Each transition produces the selected format/range, no pool rejection/restart loop, and a saved playable clip containing frames and expected audio. |
| Selfie and Portrait | Confirm face metadata appears/disappears on a real subject in both orientations; compare lighting modes with a subject and an empty scene. Face rectangles do not prove semantic mattes or metric depth. The existing face-shaped depth approximation is not a measured map; this patch does not advertise it as one. |
| Panorama | Time-correlate ordered gyro samples and camera frames; verify the arrow tracks actual motion and the result is saved. No constant delay is assumed. |
| Quality and latency | Same target, light and exposure: compare RAW and saved crops, consecutive-frame timing, queue/render duration and motion artefacts. Do not infer ColorOS-quality parity or a speed-up from unit tests. |

If video still fails, collect the requested output/pool FourCC, dimensions and range for the exact failing transition before changing format tables. If a photo callback succeeds but no asset appears, inspect encoder/Photos handoff separately.
