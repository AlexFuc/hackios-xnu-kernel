# Wave32 localized video compiler compatibility

Source: https://github.com/iola1999/hackios-xnu-userland/commit/a8aad6da9c08d0066ecdf65d6de26584b6804463 (upstream 2026-12-24).
Upstream reported correcting sampler PHI lowering for GLSL blur / conditional samplers and the private GL primitive enum mapping used by AppleMetalGLRenderer on K90 Bilibili playback. This targeted backport and the two adapted tests keep the existing R27 AIR source pin 3b33f37545ece83102a58a774d26643a8dde10ba, Mesa 26.2.5, the 344-byte draw ABI, Weather specialization and texture/barrier protections.

Run the offline patch check using a checkout containing the pinned upstream commit:

    python3 tools/waffle/mesa/tests/check-pinned-video-patch.py /path/to/pinned/hackios-xnu-userland

It reads five pristine Git blobs, applies the exact localized patch without fuzz to a temporary tree, and runs both host ASan/UBSan fixtures. AIR CI also runs the fixtures against the actually patched sources. This checks mapping 0..6 and refusal outside those values, dynamic/same/loop-carried sampler PHIs, invalid resource classes and unreachable edges. It does not compile full Mesa cross-target or establish Waffle physical video playback; those remain CI and RAM-only device acceptance requirements. No GL/GPU hardware configuration, ABI structures, or barrier policy changes are made by this patch.
