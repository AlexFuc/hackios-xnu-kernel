# Wave45 v3 test-only display diagnostic candidate (local source; not a release)

Base exactly W44 `0d6515c79b1c3972a6590b319d13bc6aa54f1e82`, tree `965db80c85ba92e33964e3dcdb75e16f3da8214d`.
This independent v3 branch `dot/wave45-display-test-only-v3-20261225` directly adds exactly fourteen ordinary files: this test directory and `.github/workflows/waffle-display-diag-test.yml`. The original unpublished local Wave45 and published v2 source/failed run remain separate; v3 does not accept their workflow or provenance.
No kernel, Metal/AIR implementation, existing `waffle_root.py`, production workflow,
credential/account/telephony/camera, boot arguments, or normal root contents are changed.
No autostart, launch daemon, injected library, runtime environment overrides, arbitrary
commands, elevated entitlements, user data, screenshot, camera or microphone.

## Status and strict boundary

* Local arm64e SDK16.5 syntax/type checks under Clang18 `-Wall -Wextra -Werror`
  pass both real-driver and native-reference compile modes with a deliberately **empty**
  shader `WDP_SYNTAX_ONLY` stub. Never deploy that stub. No Apple Metal compile,
  iOS26.5 native link, adhoc signed artifact or device GPU execution exists yet.
* The standalone workflow is push-only on exactly the v3 branch, restricted to
  its own workflow/test paths, and guarded again by exact repository/ref/event and
  first attempt. No default-branch registration or manual dispatch is required.
  A separately approved first exact source push starts only this standalone job;
  ordinary build workflows retain their existing branch filters. If no run is
  acquired, stop for review rather than changing default or production workflows.
  It uses macos-26-intel Xcode26.6 build 17F113/iOS SDK26.5, checks all fourteen
  committed source hashes against actual checkout bytes before compilation and
  again before the manifest, builds six deterministic offscreen diagnostic cases,
  embeds precompiled metallib, checks arm64e and codesign, and publishes only the
  test artifact. Nothing has been pushed as of local source creation.
* Actual expected pixels are fixed arrays, no screen/API/camera/network reads.
  Clear and same shared BGRA texture A->B (overwrite after verified prior completion),
  original 8 l10r expected words with normal/MTLBuffer/IOSurface. Completion callback
  and public status4 precede readback; compare every byte, report SHA256/mismatch and
  black/sentinel/stale-color/wrong-color candidates. The added test executable has no
  args; runs as mobile uid/gid501, removes supplementary groups if launched by root,
  requires hard-identified FD750, rejects unknown/softpipe runtime, no fallback.
* Existing fixed driver initialization itself can synchronize `CAEnableIOSurfaceCompression`
  normal guest preferences (`tools/userland-driver/annibalemetal_device.inc`). Test process
  is not strictly volatile. Standalone/no privileged entitlements does **not** guarantee
  Metal service access under uid501. Unsupported uid/backend, missing shader or access
  returns SKIP/fail closed; do not escalate privileges, broaden entitlements or retry.

## Reproduce all local host checks

From this directory (Windows Python or WSL):

```
python3 -B test_probe_summary.py
python3 -B test_display_diag_artifact.py
WDP_APFS_TOOLS=/mnt/d/IOS-OnePlus12/ref/k90-userland-src/userland/tools/apfs python3 -B test_prepare_root.py
bash -n build_ios.sh
clang -target arm64e-apple-ios16.5 -isysroot /home/david/theos/sdks/iPhoneOS16.5.sdk -fsyntax-only -fobjc-arc -fblocks -Wall -Wextra -Werror -DWDP_SYNTAX_ONLY=1 display_diag_probe.m
# separate second check, add -DWDP_NATIVE_REFERENCE=1
```

APFS tool fixtures create only synthetic files, test actual mkapfs/APFS-reader,
19 known normal-userland path aliases, exact single addition, mode/content changes
refused, pre-existing executable refused, and original resident-fit positive and
negative boundary. `mkapfs.py` may print existing ResourceWarning in host tests;
no production reference code edited. Signature/Mach-O/CI tests use synthetic
headers/metadata, not actual signed binaries or successful CI runs. Summary fixture
and transport mocks never contact phone. Additional raw/native synthetic image
acceptance remains in standalone host output `dot-display-objective-acceptance-20261225`;
not needed in boot root or test-only CI and not copied into this branch.

## Future authorized build and test-only prep (blocked until actual exact artifacts)

1. If explicitly authorized, publish this independent v3 candidate once, without
   force, verify exact remote SHA/tree. Its branch-bound push-only workflow should
   start exactly one standalone `waffle-display-diag-test` run; do not manually
   dispatch, rerun, or change a default/production workflow. If separately approved
   for later packaging, compile the ordinary W45 kernel, rootfs, userland and AIR
   from this exact v3 SHA/tree (production unchanged from W44); all existing build
   checks remain. Verify actual exact source, job success, first current attempt.
   No new workflow run has been executed during v3 local source preparation.
2. CI `display_diag_artifact.py create-ci-artifact` produces a signed arm64e binary,
   embedded shader, expected digest and schema-3 immutable manifest only inside
   the exact repository/branch push first attempt. CI runs official
   `codesign --verify --strict`. Offline verification requires the exact W44 direct
   sole parent, precisely fourteen A-only mode-100644 Git blobs, all committed
   source SHA256s (including the workflow), exact repository name/ID, head repo,
   head branch, push event, commit/tree, first attempt, one reported/current job,
   one reported artifact, canonical artifact identity, raw ZIP SHA256 and byte
   size from actual GitHub metadata, exact successful producer/upload UTC window. Inspect actual LC_BUILD_VERSION iOS26.0/SDK26.5,
   executable entry, mapped readonly embedded metallib, fixed dependencies, ad-hoc
   signature structure, and no entitlement or actual CMS payload. The only valid
   optional signature-slot wrapper is exact slot 0x10000, magic 0xfade0b01,
   total length 8 (header only, zero payload). A nonempty payload of any content,
   wrongly attributed slot/magic, platform/team/privileged CodeDirectory flags,
   executable privileges, unindexed nonzero bytes, XML/DER entitlements, or
   unknown signature slots fail closed. The Apple signature verification stays
   mandatory; its independent display must be unambiguously ad-hoc, no Authority
   and TeamIdentifier not set. CI records only bounded numeric slot/magic/length
   and flags, plus identity-free status; no arbitrary certificate or user data.
   No fallback to unsigned,
   platform-signed, foreign runner/commit, previous artifacts or stale CI. Actual
   trusted freshly fetched current run metadata, first-attempt jobs metadata and
   artifact list must be obtained by owner controller from the actual GitHub API,
   not self-generated. The local validator cannot certify freshness/authenticity
   of offline JSON by itself. Re-check the current run attempt before acceptance:

```
python3 display_diag_artifact.py verify-ci-artifact --repo <W45-worktree> \
 --commit <exact-W45> --tree <exact-tree> --zip <original-test-CI.zip> \
 --run <actual-run.json> --jobs <actual-current-jobs.json> --artifacts <actual-artifacts.json> \
 --output <new-local-verified-test-proof.json>
```

### Why v3 changes this one artifact-format check

The exact v2 push run 51727874162, job 159909711683, built arm64e iOS26.0/SDK26.5
and passed Apple strict verification; its final artifact gate rejected the
presence of slot 0x10000 regardless of length. Upload was skipped (zero
artifacts). The exact raw v2 binary is unavailable; its actual wrapper length
was not logged, so do not claim it was independently measured.

Apple's authoritative [codesign documentation](https://developer.apple.com/documentation/xcode/embedding-a-helper-tool-in-a-sandboxed-app)
identifies the existing unchanged sign "-" command as ad hoc. The published
[Security signer](https://github.com/apple-oss-distributions/Security/blob/main/OSX/libsecurity_codesigning/lib/signer.cpp)
returns zero payload bytes for a null signing identity and still embeds a
signature-slot wrapper when producing Mach-O. [Blob layout](https://github.com/apple-oss-distributions/Security/blob/main/OSX/libsecurity_utilities/lib/blob.h)
and [allocation](https://github.com/apple-oss-distributions/Security/blob/main/OSX/libsecurity_utilities/lib/blob.cpp)
show the header-only representation. [Apple's CodeDirectory/slot constants](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/kern/cs_blobs.h)
and the [dyld writer](https://github.com/apple-oss-distributions/dyld/blob/main/cache_builder/SubCache.cpp)
corroborate the same empty representation. The published source is format
evidence, not an assertion of the exact runner's private implementation;
v3 must measure and pass the real bytes in its own independent CI. Apple's
[signature classification documentation](https://developer.apple.com/documentation/devicemanagement/allowing-and-denying-apps-and-binaries)
also distinguishes ad-hoc display identity from certificate-based Authority.
A valid CMS SignedData over synthetic text, made and verified offline with an
ephemeral test certificate, is an explicit negative fixture even if an
ad-hoc flag is falsely asserted. No genuine CMS, entitlements, platform code,
or non-ad-hoc signed artifact is permitted. No signer, signing flags, runtime
authentication, trust store, existing production source, or device policy
has been modified. No v2 rerun.

Signature parsing is structural in local verifier, not a replacement for actual
successful Apple codesign or a claim of device trust/acceptance. Any unexpected Mach-O/AIR format or unknown entrypoint
fails closed for review; no assumption CI or signature tool will accept.

3. Only after normal W45 package completed and independently provenance-verified
   by the existing pack system, `prepare_test_root.py` can prepare a single test
   root. Requires normal candidate `complete.json`/`prepared.json`/`acceptance.json`
   links, kernel and exact normal root `root-wave45.apfs`, 19 installed userland
   file identities and the same pinned original base and normal staged userland.
   Normal production input artifacts must not already contain diagnostic probe.
   `--firmware` only if the normal build actually used that identical overlay;
   compare output to already verified normal package root. It reuses the existing
   `waffle_root.rebuild` in this isolated Python process with one explicit test
   node addition, never changes that module on disk or default packaging.

```
python3 prepare_test_root.py --repo <W45-worktree> --commit <exact-W45> --tree <tree> \
 --zip <original-test-CI.zip> --run <run.json> --jobs <jobs.json> --artifacts <artifacts.json> \
 --normal-candidate <ordinary-verified-W45-dir> --base-root <exact-original-base.apfs> \
 --input26-artifacts <same-normal-staged-userland> --apfs-tools <pinned-local-k90-apfs-tools> \
 --output-root <new-dir>/root-wave45-display-test.apfs --output-proof <new-dir>/test-root-proof.json
```

Readback must preserve every existing logical path, mode, UID/GID, content size/SHA,
semantic xattr flags/value hashes (including compressed streams). Only new path is
`/annibale/bin/waffle_display_diag`, 0755 root:root, exact immutable binary, no auto-launch.
No claim raw APFS physical layout/UUID or inode numbers unchanged; use normal packer.
Original `pack_waffle.check_resident_fit` on actual kernel+new root must fit; reject
if over budget, do not prune functionality, lower safety limit or bypass fit.
This generates **only prepared test root** and proof, never boot/stage payload or
complete candidate. `release_eligible=false`. The final payload must be newly
packed with its own actual root hash and unique package token, exact loader/kernel,
boot args, CI provenance and installed proof; normal W45 candidate not overwritten.
Update acceptance full userland hash and binary-edge proof with exact diagnostic
entry from `probe_runtime_proof` of test-root proof. Independently rehash final
candidate/actual APFS and fit before seeking informed consent for that exact new SHA.
No real CI binary, APFS test image or boot payload exists here.

4. `probe_mailbox_gate.py` is pure audited host integration, not a launcher.
   Only `extra_allowed` true for literal zero-argument `/annibale/bin/waffle_display_diag`
   and exact prefix/suffix binary-identity reads (`cat /annibale/bin/waffle_display_diag 0`
   and exact pinned suffix offset). The dedicated future acceptance controller must
   (a) consume explicit actual fresh owner consent for final exact test package and
   normal guest writes, (b) hold previous locks, sole physical handset and current
   kernel UUID/osversion/package token + all existing core file identity gates,
   no pending/unresolved mailbox, (c) bind the exact new candidate manifest/verified
   test-root proof, then extend existing `allowed` predicate solely with this
   equality-only helper. Do not permit any generic shell arguments, arbitrary paths,
   device samples, screenshot, camera, audio, telephony or other new commands.
   This module creates no transport. `OneShot.run` must be called only after the
   audited outer controller has verified/consumed permission. It uses existing
   `Fastboot.call` with exact monotonic unique start+exit/drop/later-mailbox gates,
   confirms exact installed executable edge samples before one no-argument GPU call,
   records only bounded fixed receipt fields. It permanently consumes its own session
   before first read; exceptions/timeout/sequence ambiguity/failed hash/failed receipt
   stop, never retry. If actual GPU completion times out (rc124), no later mailbox;
   preserve pending/manual recovery. Existing controller's global consent/USB lock
   remains authoritative; the helper's boolean is not permission by itself.
   Test root preparation or successful host checks are not authority to boot, stage,
   operate or deploy. No actual device/contact/push under this task.