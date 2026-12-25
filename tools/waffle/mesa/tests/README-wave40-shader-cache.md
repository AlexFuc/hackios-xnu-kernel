# Wave40 - Mesa shader-cache feature parity (one-variable visual A/B)

This diagnostic is based on exact Wave33 `58baac707000ccab780b75e530d40c72d0a7a4af`.
Its only production change is `-Dshader-cache=enabled` to
`-Dshader-cache=disabled` in `tools/waffle/mesa/build-air.sh`. Keep Mesa
26.2.5, original upstream pin, all existing patches, 344-byte draw ABI,
plain/O2, native iOS 26.0 deployment / SDK 26.5, compiler and source,
Metal driver, kernel, other functions and Recovery boot conditions.
Wave34-O3, Wave35 thresholds, Wave36 shared upload and Wave39 physical
copy-layer changes are intentionally **not included**. No old binary is
reused in a new candidate.

## Why this independent hypothesis is useful

Actual visual reports say Wave31-36 desktop corruption persists, including
the black rectangles behind Control Center's brightness slider across the
separate O3, dirty-threshold and shared-upload diagnostics. A screenshot
versus physical-panel observation is still necessary to determine whether
corruption occurs in GPU composition or the final presentation path.

The known stable Recovery image was Wave29 Metal (`1ee4053`) plus a
separately built R27 AIR. Its old AIR dylib was read **only from the
hash-verified Recovery APFS** for comparison:

- R27 AIR: 14,301,248 bytes, SHA256
  `4f518e4ab6fc3d9ebe81cab665f45d73a8318d5052bc65f2428c8d6b532b0c18`.
- exact Wave33 CI AIR: 13,481,040 bytes, SHA256
  `b434992ee61444cb9c5563f86909ed3e2a0340d47d4372986312f17cb29ed679`.

The old AIR has local symbols but lacks the normal Mesa disk-cache
create/get/put/destroy symbols; it lacks the NUL-terminated identifiers
`MESA_DISK_CACHE_DATABASE`, `MESA_DISK_CACHE_SINGLE_FILE`,
`MESA_SHADER_CACHE_MAX_SIZE` and `MESA_SHADER_CACHE_DISABLE`. All four
are present in the exact new library. Both have `RWA_NIR_CACHE` and
`RWA_NIR_CACHE_DIR`. Do not infer functionality from an isolated
`MESA_SHADER_CACHE_DIR` string alone.

The SHA-pinned upstream `3b33f37545ece83102a58a774d26643a8dde10ba`
legacy [tools/mk-mesa.sh](https://github.com/iola1999/hackios-xnu-userland/blob/3b33f37545ece83102a58a774d26643a8dde10ba/tools/mk-mesa.sh)
Git blob `5b272b3451577314ed9d4a80ea8e5ed015394434` explicitly specifies
`-Dshader-cache=disabled`, unlike the current native build. The old actual
R27 Mach-O minimum/SDK are 16.5/16.5, and its toolchain/version and strip
behavior also differ. The upstream legacy recipe targets arm64, uses a
Theos SDK and cross linker, and strips; this is not an exact provenance
record for the R27 ARM64e unstripped binary. **Do not claim full source or
byte reproduction of R27.** This isolates one evidenced feature difference.

The verified Mesa 26.2.5 archive (pinned SHA256 in the production recipe)
declares `shader-cache` as a feature in meson.options, and meson.build only
defines ENABLE_SHADER_CACHE when it is enabled. In src/util/disk_cache.h
the disabled implementation returns a NULL cache object, NULL lookup, and
false key presence. IR3 uses disk_cache_create in ir3_disk_cache_init; this
is distinct from AIR's NIR cache. The exact pin's
air_metal_nircache.inc Git blob `3488370c1651b2b42fd70404f83e7770f89a5275`
uses RWA_NIR_CACHE/RWA_NIR_CACHE_DIR and the binary LC_UUID in its key;
it has no ENABLE_SHADER_CACHE macro or disk_cache_create call. That source
and its runtime settings remain unchanged.

The evidence establishes a compiled feature difference, **not** that the
new Mesa disk cache was actually active during a corrupt frame, or that any
cached shader was wrong. Disabling it can increase shader compilation on
cold starts. It is a diagnostic, not a default optimization recommendation;
do not delete or alter the user's existing cache or persistent files.

## Verification performed (host only)

`test-shader-cache-profile.py` verifies the exact source one-option delta
by reversing the option and matching the Wave33 build script SHA256, and
verifies both pinned upstream source Git blobs and both actual AIR files.
It reads the exact verified Mesa archive and extracts the real three
option declarations, feature-configuration block and disabled stubs into
a temporary C host project. Meson 1.12.1 builds enabled and disabled
using plain/O2 and NDEBUG. Both builds executed; only enabled had
-DENABLE_SHADER_CACHE in its actual compiler command. The disabled
compilation exercised the actual create/get/has-key stubs and verified
the no-cache return values. The host probe is not a full Mesa GPU build.

After native CI, inspect the new AIR's actual source+compile provenance,
arm64e minimum/SDK, 344 ABI and export contract. Inspect compiled cache
identifiers as corroborating evidence, retaining RWA NIR support. A
possible incidental stub or generic string is not by itself evidence of
an active cache. Mandatory unchanged artifact source, APFS readback
and resident fit gates remain. Do not mix earlier binaries.

Example offline replay using the verified local evidence paths (WSL):
```sh
python3 -B tools/waffle/mesa/tests/test-shader-cache-profile.py \
  --mesa-tar /var/tmp/dot-wave34-barrier-src/mesa-26.2.5.tar.xz \
  --meson /var/tmp/dot-wave34-barrier-src/meson-venv/bin/meson \
  --pinned-nircache /mnt/d/IOS-OnePlus12/out/wave40-shader-cache-evidence/air_metal_nircache.inc \
  --pinned-old-recipe /mnt/d/IOS-OnePlus12/out/wave40-shader-cache-evidence/mk-mesa.sh \
  --r27-air /mnt/d/IOS-OnePlus12/out/wave39-copy-layer-evidence/R27-AIR.bin \
  --w33-air /mnt/d/IOS-OnePlus12/out/wave33-candidate-58baac7/staged-userland/libannibaleair.dylib
```

No phone, installation, boot, persistent write, or native shader-cache
runtime check was performed here. If iOS's own screenshot shows the
corruption, one isolated visual A/B of this profile may be useful; if
the screenshot is clean but the physical screen is not, prioritize
the orthogonal existing row-skip/scanout diagnostics instead. Compare
screenshots, desktop idle, brightness slider and normal animations with
the same workload, including cold/warm response; do not combine variants.
