# Wave35 dirty-set threshold A/B (not a proven visual fix)

This candidate is based on exact W33 fixture-only
`58baac707000ccab780b75e530d40c72d0a7a4af`, not the separate O3 candidate.
The owner saw static desktop corruption and black background rectangles when
moving the Control Center brightness slider on both W31 and W32.
No live log connects those rectangles to an actual dirty-set lookup or backing
alias, so this is a narrowly testable synchronization hypothesis.

Direct examination of actual Recovery and Wave31 AIR Mach-O symbols found
neither exports `_rwa_buffer_to_texture_nowait`. Both do export
`_rwa_buffer_textures_refresh` and `_rwa_buffer_textures_writeback`.
Consequently `rw_run_copy` can fall through to CPU texture upload and relies
on whether the source buffer is marked potentially GPU-dirty to decide
whether to call Mesa finish first. The stable Wave29 Metal source
`1ee4053` used linear trackers of 256 execute and 1024 render entries.
A duplicate did not overflow; the next distinct object made every query
conservatively dirty (until execute clear, never automatically for render).
W31 enlarged the thresholds to 384 and 3072 when adopting open addressing.

This candidate restores **only** old conservative saturation thresholds,
256 execute and 1024 render, preserving the hash allocation, collision
handling, locks, ownership, current copy paths, explicit barriers, GPU fences,
ordinary staging fast path, shader cache, AIR O2 build and all other W33 code.
Before saturation it recognizes precisely the same objects. No row/scanout,
panel, camera, motion, battery, ABI or boot change is included.

There is a plausible reason earlier saturation could mask a pre-existing gap:
two independently created buffers can import the same caller-owned memory
or IOSurface (see `annibalemetal_buffer_pipeline.inc`), but the tracker keys
the ObjC wrapper identity, not backing storage. A CPU texture upload through
one wrapper can miss a write recorded through another unless another
conservative condition forces finish. Earlier saturation does not solve alias
correctness universally; it can only change when the old conservative
fallback triggers. Do not infer that this specific alias occurred on device.

## Actual extracted fixture

```sh
python3 tools/tests/test-metal-dirty-threshold.py
python3 tools/tests/test-metal-dirty-threshold.py --sanitize
```

The test extracts the actual set constants, storage, insertion, lookup and
public internal wrappers from production source, with a sequential lock
double. It compares actual hashing to the old linear policy for adversarial
colliding keys, all entries through saturation, missing/duplicate keys,
257th execute and 1025th render distinct key, zero identity, execute clear
and sticky render behavior. A previous larger threshold source is tested
independently under `--source path --kind exec` and `--kind render`; it
must fail at the old saturation boundary. Host ASan/UBSan/bounds tests do not
establish actual Metal GPU visibility, cross-device fence correctness or
phone output.

## Existing process-scoped environment diagnostic (not activated)

The current Metal source already supports `ANNIBALE_BLIT_FINISH=1` in
`rw_blit_force_finish`. The source's `rw_runtime_env` reads per-process
entries in `kern.annibale.env`; the documented entry form is
`PROCESS:NAME=VALUE`. If separately authorized, scope it to a single specific
compositor/rendering process, e.g. `backboardd:ANNIBALE_BLIT_FINISH=1`, in
a separate RAM-only diagnostic on the same verified image, not systemwide,
and do not combine it with the threshold or O3 experiment. The value is
cached once on first use, so a new process instance must read it before
rendering (do not restart a live compositor without an approved device
procedure). Remove that entry for the normal comparison. The broad flag
can harm frame timing; it is a diagnostic, not a default. This work did not
set the variable, restart anything or operate a device.

## Device acceptance (future, after CI and resident-fit gates)

Fresh exact-SHA four CI artifacts must pass signing/ABI, APFS readback and
resident-fit. Compare W33 and Wave35 with the same process lifecycle,
idle desktop, repeated Control Center brightness slider, scrolling,
and normal sleep/wake. Record screenshots/visible corruption and GPU wait
or frame timings separately. If Wave35 remains corrupt, do not call it a
fix. If stable, repeat the comparison before pursuing a narrowly designed
resource/backing synchronization safeguard. No mixed prior binary is allowed.
