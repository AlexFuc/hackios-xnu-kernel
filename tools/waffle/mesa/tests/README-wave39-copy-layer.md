# Wave39 - physical texture layer overlap

This is an independent correctness candidate, based on the exact Wave33
`58baac707000ccab780b75e530d40c72d0a7a4af`. It retains the same source pin,
Mesa 26.2.5 plain/O2, 344-byte draw ABI, existing barriers, build flags,
userland, kernel, and source patches. The only production correction is in
the pinned AIR texture-copy overlap predicate. The two earlier display
A/B diagnostics (O3 and dirty-set thresholds) are not included; neither
is Wave36's CPU buffer-to-texture shared backing correction.

## Source-level failure

Pinned upstream: [iola1999/hackios-xnu-userland at 3b33f375](https://github.com/iola1999/hackios-xnu-userland/tree/3b33f37545ece83102a58a774d26643a8dde10ba/tools/mesa/air).
Git object hashes checked against the local pinned tree and returned blob
bytes, not a moving upstream branch:
- `air_metal_copy.inc` = `e5472863ebba21d08478d1da4663ee4e1cabf3bb`
- `air_metal_allocation.inc` = `f9bcc8f8f7c450f57fbdff11bbcda0db8fcc14be`
- `air_metal_texture.inc` = `f7b6b45a31b59a495f2c107d09e015305bda79e1`

The view's first layer is translated by `copy_texture_box` into the
absolute resource z coordinate, and `resource_level` similarly translates
view-relative mips. `do_texture_copy` checks the already translated levels,
but previously compared **relative** slices when determining whether to
elide a self-copy or stage an overlapping copy. For two distinct valid views
of the same 2D-array resource, this can elide a real inter-layer copy (both
relative slices are zero even when physical layers differ), or fail to
stage overlapping data (relative slices differ but physical layer is the
same). Both can give stale or corrupted texels. Compare the already
validated absolute `from.z == to.z` instead.

No new format or texture type is accepted. Cube/3D resource targets remain
unsupported by this copy path; a 2D view of such a resource cannot turn
the underlying target into a 2D array. Origin z must remain zero, extent
depth must remain one; mip, sample count, compression, format and
bounds checks are unchanged. The existing staging ownership, synchronous
finish vs nowait, and no-op semantics remain. This does not attempt to find
aliasing across **different** pipe_resource allocations.

## Host regression

`test-air-copy-layer.py` extracts the actual six functions from the pinned
or patched source, not a reimplementation of the overlap predicate:
`texture_levels`, `resource_level`, `copy_texture_box`, `do_texture_copy`,
`rwa_texture_copy`, and `rwa_texture_copy_nowait`. A deterministic CPU
Gallium double models the copy call, deliberately not making a promise of
safe overlapping hardware copies. The expected full resource is derived
from an independent before-copy snapshot, and counts for copy, temporary
allocation/release, dirty notification and finish are checked.

Observed on the exact original pin:
- Cross-layer copy incorrectly elided: 10100 vs expected 10000; zero copies.
- Same physical layer, different relative indices with overlap: 10100 vs
  expected 10101; one direct copy and no staging.
- Same physical layer and rectangle: incorrectly executes a copy rather
  than the existing genuine self-copy semantics.
- Differing view mip bases but same physical mip and layer: 11100 vs 11101;
  one direct copy and no staging.
- Ten unsupported/invalid/allocation failure cases passed as expected.

Apply `copy-layer.patch` to the pinned source tree (paths under
`src/compiler/air`) using the exact production command:
`gpatch -N --fuzz=0 --batch -d "$src" -p1`. It applied with zero fuzz
on the verified original Git blob. All 20 host cases on the patched
source passed clang `-std=c11 -Wall -Wextra -Werror` with ASan and
UBSan, including both public entry points, separate resources, ordinary
2D copy, genuine no-op, exact physical layer/mip overlap, disjoint
and cross-layer fast paths, unsupported target and invalid bounds.
Original/patched copy file SHA256:
- `d3cd0c015576380e98bc187b6cb6d42de817bd0dd1fd17f98295d8c890f4ae13`
- `01017eacfe46afe6360e61cca4bd3b2063964a90f6853af08fd64fe02d01d014`

The AIR production build invokes this test after applying the patch and
retains both previous host regressions and the 344 byte compile-time
contract. To replay locally:
```sh
ANNIBALE_AIR_DIR=/path/to/patched/src/compiler/air python3 tools/waffle/mesa/tests/test-air-copy-layer.py
# Expected nonzero on the known unpatched source:
ANNIBALE_AIR_DIR=/path/to/pinned/src/compiler/air python3 tools/waffle/mesa/tests/test-air-copy-layer.py --case cross-layer
ANNIBALE_AIR_DIR=/path/to/pinned/src/compiler/air python3 tools/waffle/mesa/tests/test-air-copy-layer.py --case overlap
```

## Device limitation

Actual Wave31-35 desktop corruption and black rectangles behind Control
Center's brightness slider have been reported; the negative O3/threshold
experiments exclude those as standalone visual fixes. This is a concrete
source defect, but no live draw has been shown to exercise these array
view copies. It must **not** be represented as the established visual root
cause. Full native AIR CI and isolated actual device acceptance are still
required. If the symptom persists, first separate whether the same defect
appears in an iOS screenshot versus the physical panel; a separate
fb_rows=0 run or scoped GPU/texture diagnostics may then identify the
presentation path. Do not combine diagnostics or change scanout settings
without separately authorized, controlled A/B acceptance.
