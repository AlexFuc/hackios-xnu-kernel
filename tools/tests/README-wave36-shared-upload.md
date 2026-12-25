# Wave36: protect verified shared-backing CPU uploads

Independent candidate from W33 fixture-only
`58baac707000ccab780b75e530d40c72d0a7a4af`, **not** Wave34 O3 or Wave35
threshold experiment. W31/W32/W33 exhibited visual desktop corruption;
the owner's Control Center black-block reproduction was specifically W32.
This is a source-level correctness repair for a demonstrated ordering gap,
not proof that the observed phone corruption had this root cause.

## Source and binary evidence

The actual Recovery and W31 AIR symbol tables both lacked
`rwa_buffer_to_texture_nowait` and exported `rwa_buffer_textures_refresh`
and `rwa_buffer_textures_writeback`. Therefore a buffer-to-texture upload can
hit the production CPU fallback in `rw_run_copy`, which reads source
`-contents`. The dirty set keys the *ObjC buffer object*, not underlying
storage. In `annibalemetal_buffer_pipeline.inc`:
- a successful no-copy memory import sets `_contents` to `_callerBytes`;
- an IOSurface buffer retains its IOSurface and uses either direct
  `buffer_from_surface` or backing-page import;
- the fallback copies rejected caller memory to independent storage and
  may mirror textures, so that allocation is not classified as a direct
  shared backing solely because a caller pointer exists.

Consequently two different imported wrappers can name the same pages.
If one wrapper is marked as potentially GPU-dirty and the second is the
CPU-upload source, the second identity can miss the mark. With no other
conservative condition, the old CPU fallback reads without same-context
finish. This is not interchangeable with the GPU-native copy path.

## Change and bounds

Only the CPU fallback is changed. A private `annibaleHasSharedBacking`
query reports actual direct caller-page imports or IOSurface imports
having a Mesa resource. Ordinary private allocation and copied fallback
staging retain their existing fast path. If a newer AIR exports a GPU
buffer-to-texture operation, its existing early-return path is unchanged.

For verified shared backing the CPU fallback must finish when source
and destination belong to the same known AIR device, even if the wrapper
identity is not marked dirty. A missing finish function, mismatching or
absent device, or failed finish is a command error **before** asking for
CPU contents or writing the destination. The existing `rw_commit_lock`
serializes submission; the work already owns its buffer and texture until
completion. No new asynchronous references, release timing, GPU fence
implementation, or barrier changes. A finish solely for shared backing does
not clear the process-global execute dirty set; that would introduce a
new way to clear marks for a different context. Existing legacy finish
conditions retain their original clear behavior.

This establishes only a completion boundary for already-submitted work
on that same AIR context. It does not discover arbitrary backing alias
ranges, synchronize as-yet-unsubmitted or cross-device writers, make
unrelated CPU writes race-free, or establish physical GPU cache coherency
from a host test. No artificial waits are added to ordinary staging or
the GPU-native upload operation. A distinct-device source/destination in
this specific CPU imported-buffer path fails closed.

## Fixture and result

```sh
python3 tools/tests/test-metal-shared-upload.py
python3 tools/tests/test-metal-shared-upload.py --sanitize
```

On Ubuntu 24.04 WSL with clang/libobjc, the fixture compiles the actual
`annibaleHasSharedBacking` method, actual dirty tracker and production
CPU upload block. Only device/backend and reference ownership are host
doubles. It constructs two independent wrapper identities with the same
caller pointer / IOSurface backing; the mock GPU completes the queued
write only during same-device finish. The original W33 block tested using
`--branch-source` reads stale 0x11 rather than 0x27, events RT (CPU read,
texture write). The repair gives FRT (finish, read, write) and correct
0x27 on both kinds of import. It leaves unrelated execute marks intact,
tests the ordinary private and copied caller allocations with no added
finish, and preserves existing dirty finish and GPU-native fast paths.
Missing/failed completion or differing device returns an error with
no CPU read or destination write. Mock work retains imported resources
through upload and releases cleanly. Normal and ASan/UBSan/bounds passed;
ASan runtime leak detection is disabled for GNU ObjC process-lifetime class
metadata, and fixture resource retain/release counts are checked explicitly.

This is a real host-reproduced ordering defect in the source path, not an
actual handset GPU capture or validation of the visual bug. The owner's logs
do not establish that the visible corruption involved imported aliases.

## Next CI/device gate

All four new artifacts on the exact candidate SHA require normal Intel
Xcode26.6/iOS26.5 arm64e CI. The same 344 ABI, current source pins, Mesa
plain/O2 optimization, earlier enlarged dirty thresholds, video/compiler
patches, kernel, camera, battery and motion remain unchanged. Verify
APFS readback, Resident RAM fit, exact identity, and complete visual
A/B on a separate verified candidate. Test static desktop and Control
Center brightness, texture-heavy scrolling, Safari video and sleep/wake.
Check both visible pixels and frame timing because extra imported-only
finishes may cost latency. The user did not run this fixture on device.
