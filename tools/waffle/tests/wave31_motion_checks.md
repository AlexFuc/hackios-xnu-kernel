# Wave 31: motion and graphics verification

The production paths are `input26-service → virtual HID` for system clients and the existing process-gated Compass/CoreMotion bridge for supported apps. No new daemon is injected.

## Offline checks

- `python3 tools/waffle/tests/test_wave31_motion.py`: exercises the production S/12 transport and the input service's actual timer entry point with a simulated sensor fd. Tests chronological interleaving, independent cursors, duplicates, no-data and ENOTTY fallback, overrun, bounded report-rate scheduling, and GPU hash collisions/wrap/overflow.
- `python3 tools/waffle/tests/test_r36.py WaffleTests.test_compass_filter WaffleTests.test_lift`: exercises production filter and gesture functions, including out-of-order interleaving, stalled clocks, repeated heading reads, safe proximity/gap rejection and a 30–45° natural pickup.
- `python3 tools/tests/test-metal-rotation-resolve.py`: the Linux path checks the 344-byte draw ABI. It does not execute Metal on this phone.
- Both complete sensor C translation units compiled to arm64e Mach-O objects with Clang, iOS 26 deployment target, `-Os -fblocks -Wall -Wextra -Werror`, against a locally available iPhoneOS 16.5 SDK. A local experimental dylib link warned of incompatible arm64e compiler ABI; **do not deploy it**. Use the macOS Xcode workflow to build and sign release binaries.
- Weather and explicit synchronization patches were applied to a temporary clean copy of AIR sources at pinned upstream `3b33f37545ece83102a58a774d26643a8dde10ba`. No reversed patches were accepted when reapplied with `-N --fuzz=0`. The Mesa build, final exports and rendering were not tested on this machine.
- Linux has no Apple Foundation/Metal host runtime or xcrun. The matched sync and G31 trace executables still need the macOS workflow. No CI run or physical-device test is implied.

## Regression constraints

Keep Weather's cache salt specific to Weather, the source/ABI pin, normal texture binding, and the memory/texture barrier exports. Removing only those exports makes this driver's submission loop silently skip explicit Metal synchronization requests. No frame-rate claim follows from a dirty-buffer microbenchmark.

A host C benchmark over 3,000,000 lookups in 240 active buffers (approximately half hits, 5 runs per implementation, GCC -O2) produced identical hit counts; median process CPU time was 277 ms on the linear baseline vs 23 ms on the hash set. This is an isolated algorithm comparison, not real-device or end-to-end performance.

## Remaining acceptance

On a known matched build, compare Compass rotations flat and pitched upright; verify monotonic raw motion timestamps and no backlog after jank; test Raise to Wake both uncovered and pocketed; verify ARKit independently reaches tracking-normal with valid camera frames while moving. Camera–IMU extrinsics and exposure calibration are not derived here. Verify real Weather rain rendering, graphics synchronization and sustained refresh with the matched AIR/Metal pair. Do not treat source checks, local linking or host timings as substitute evidence.
