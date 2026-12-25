# Wave34-AIR-O3: single-variable build diagnostic (not a proven fix)

## Evidence and scope

The PJD110 owner reproduced corrupted/flickering output on Wave31
`0b3c2e5f2ce3e2139453b34e6e622e97a87f9ddc` and Wave32
`293170f45bd54e3a3bf9cfcbf805c50d57d1a69a`, including stationary Home Screen
content and black background rectangles while moving Control Center's brightness
slider. Frame-copy counters alone do not establish visual correctness.
The exact known Recovery APFS exported the same 74 `rwa_*` symbols as W31,
including both barrier functions, but its actual graphics binaries differ.

| Artifact directly read from APFS | AIR build version | Linker tool version |
|---|---|---|
| Recovery AIR `4f518e4ab6fc3d9ebe81cab665f45d73a8318d5052bc65f2428c8d6b532b0c18`, 14,301,248 B | iOS min/sdk 16.5/16.5 | 609.0 |
| Wave31 AIR `d2cb5b8b62d07669ca7ec70a6b9c419bf353ed052236060fb80f7173a6bcb7d9`, 13,481,040 B | iOS min/sdk 26.0/26.5 | 1267.0 |

Both contain Mesa 26.2.5 and have ARM64e Mach-O subtype `0x80000002`.
The two actual AIR LC_UUIDs differ, so the pinned NIR cache's per-library
UUID directory segregates the builds. Recovery and Wave31 Metal both have
min/sdk 26.0/26.5 and linker 1267.0 but distinct binary hashes. This is not
proof of an ABI mismatch or a specific shader fault.

The pinned upstream userland `3b33f37545ece83102a58a774d26643a8dde10ba`
has an upstream legacy `tools/mk-mesa.sh` (Theos iPhoneOS16.5 SDK, ld64,
release build). A locally available K90 tool checkout
`574f0046184415fb3469ccfc6d5f76e9f985d34a` has
`tools/k90auto/setup-mesa-arm64e.py` with Xcode arm64e, iOS deployment
26.0, release, shader-cache enabled, and `build-air.py` copies without
stripping before ad-hoc signing. These are source/configuration evidence,
not authenticated historical R27 build metadata: its exact compiler,
source manifest, linker command and optimization level cannot be recovered
from the binary alone. The legacy build script explicitly warns Mesa does
not reproduce byte for byte. Do not treat an upstream tool checkout as
proof this particular Recovery binary was built by it.

Within this project `ff16f5cb6f62df1fd9ce3e6052136a489c0dfab8` built AIR
with Meson's release configuration. `24120bd72422105b2a431e01bb4c4c6807f43854`
switched it to plain/O2; W31, W32 and W33 retained it. This is an evidence-based,
isolated variable to test, not proof that O2 caused corruption.

The exact parent is W33 fixture-only `58baac707000ccab780b75e530d40c72d0a7a4af`.
The only build behavior changed here is `--buildtype=plain -Doptimization=2`
to `--buildtype=release`, retaining `-Db_ndebug=true`.
No production program, Mesa source/patch pin, explicit barrier, 344-byte
Metal/AIR ABI, video compatibility patch, SDK, architecture, stripping,
signing, userland, kernel, camera, motion, panel or thermal setting changes.
Do not mix an old Recovery binary into this candidate.

## Alternative hypothesis evaluated and not applied

Recovery AIR's actual barrier instructions guard the pipe/callback and
issue their barriers before deferred resource reclamation; W31's patched
AIR instead drains deferred resources first. That alone does not prove a
lost barrier. The authoritative Mesa 26.2.5 archive, SHA256
`794b3d1729075dae7ebd47c7283b7ca0cdb5dec668f7f11cc0a5d82f6138a0a5`,
shows freedreno texture/memory barriers call `fd_context_flush`, selecting
`fd_bc_last_batch(ctx)` across the full batch cache. Reordering adds
flush dependencies for all pending context batches; nonreorder framebuffer
switching flushes the previous batch. The observed deferred drain
difference is insufficient to demonstrate active-batch loss. Preserve
explicit barriers and lifetime/fence behavior; do not remove or reorder
them on this hypothesis.

## Host verification

On Ubuntu 24.04 WSL, Meson **1.12.1** configured and Ninja compiled a minimal
mixed C/C++ executable under both configurations. Both binaries executed.
Actual `compile_commands.json` shows `-DNDEBUG -O2` vs `-DNDEBUG -O3`
for both C and C++; neither has `-g`.
`meson introspect --buildoptions` reported only the two corresponding
options of this single configuration variable changing:
`buildtype plain→release` and `optimization 2→3`.
`debug=false` and `b_ndebug=true` in both. This proves the intended
flag change on the host, not a cross-build or device result.

CI must freshly build every exact-SHA artifact (Intel jobs, Xcode26.6,
iOS SDK26.5, arm64e, existing source pins). Existing AIR shader fixtures,
344 assertion, exports, signing and kernel/userland checks must pass.
Before attempting RAM-only comparison, verify the new raw ZIP/manifest
hashes, APFS rebuild and readback, and actual kernel+ramdisk resident fit
with the unchanged safety margin. O3 can increase compressed image size;
if it does not fit, stop rather than reduce the safety margin.

For visual acceptance compare identical idle desktop, Control Center
brightness slider movement, animation and sleep/wake with W33 under the
same conditions. Capture a system screenshot and an external view if
possible; a normal screenshot with a physically corrupt panel guides
scanout investigation, while corruption in both guides compositor/texture
investigation. Record visible black blocks/flicker, not FPS alone.
Both artifacts must use their own verified acceptance markers. A visually
stable O3 image would support, but not prove, the optimizer-dependence
hypothesis; reproducibility and a repeat comparison are needed. If O3
remains corrupt, do not silently reclassify it as a fix.
