# Wave 31 display/touch verification (PJD110)

This branch retains the Recovery graphics combination. It does not change Mesa/AIR, GPU or battery clocks, thermal limits, swap-queue depth, panel refresh settings, or boot artifacts. The Wave 30 Recovery README records device confirmation for Recovery, not for these new kernel changes. ReleaseR27 there is an unverified comparison image.

## Host checks

* Run test-framebuffer-yuv-composite.py with clang++/ASan/UBSan. Besides pixel and mutation checks, it compiles the actual showLayers method with OS/scanout stubs. It covers two- and three-layer video/HUD/desktop transitions, pillarboxing, full-height growth above 1024 rows, invalid video, and allocation failures. Only pixels inside the new valid rectangle can be reused. Control-only swaps never extend the 300 ms lifetime. Explicit video clears and desktop transitions invalidate the cache.
* test-waffle-syna-poll.py replays real poll logic under simulated ATTN levels and falling edges. It also verifies optional single-CS GPIO reads byte by byte for idle, short, maximum and oversized frames. The default bulk format and all setup/GENI transactions stay unchanged. A simulated 48-byte payload clocks 56 bytes including protocol overhead, versus 268 bytes in the captured bulk configuration. This is not a measured touch latency.
* test-iomfb-selectors.py tests default-off matrix diagnostics, caller, length, duplicates, eight-change cap and unchanged return behavior. Additional existing tests cover flip rows, island, scaling, DPU, frame info, swaps/waits, M2 scaler and the S3910 protocol.

## What still needs a device

1. Compare static homescreen, scrolling, inline and full-screen Safari against Recovery. Record physical refresh rate, input-to-photon latency, HUD flashes, frame times and touch errors. Host tests cannot prove the panel stays at 120 Hz. If paused or the decoder stalls more than 300 ms, old video is deliberately not retained indefinitely.
2. First try typing, single-/multi-touch drags, cold startup and sleep/resume with default settings. In a separate RAM-only test, touch_short_spi=1 enables adaptive reads only on GPIO SPI after setup. Compare good/bad reports, finger transitions and latency; omit the argument to revert.
3. True Tone is not implemented at the panel. Existing traces show backboardd called selector 86 with a 72-byte input and one scalar output. They do not prove field layout, sign or scale. On a diagnostic build, fb_matrix_trace=1 records up to eight changed nine-word payloads from backboardd. Capture a baseline and toggle True Tone or change ambient light. No color registers are written. Verify this ABI and the actual PJD110 DSPP path before programming those values.

### Cached video conversion (host-only performance)

The cached Waffle video band may reuse an already converted row when the subsequent output row maps to the same luma coordinate. Chroma coordinates are consequently identical. Only vertically upscaled private-RAM conversions enable this path; 1:1, downscaled and direct scanout operations stay on the reference path. It does not retain a source pointer or read WC memory. The ASan/UBSan YUV harness compares all pixels and padding for 60 cases (odd sizes, clips, crop, multiple YCbCr matrices and full/video ranges). Run the independent A/B benchmark with the compiler command in bench-waffle-yuv-rows.cpp; it includes all YUV scaling/conversion and row-copy time but not decode, UI composition or panel presentation.

Measured on MSI's WSL Ubuntu host (clang++ -O2, median of seven alternating 16-frame samples, every output matched):

| Source → destination | Reference ms | Optimized ms |
| --- | ---: | ---: |
| 1280×720 → 1440×810 | 10.393 | 9.589 |
| 1280×720 → 1440×3168 | 21.133 | 9.912 |
| 1920×1080 → 1440×810 | 11.388 | 11.351 |
| 1440×810 → 1440×810 | 10.917 | 10.887 |

These are CPU conversion times for synthetic frames, not device frame times or physical FPS.

### True Tone evidence gate

The local source and existing Recovery logs supply neither an Apple color matrix declaration nor actual payload words. The SM8650 MDSS mapping's extent alone does not verify DSPP active routing, coefficient encoding or flush semantics. Before implementing a color transform: (a) record an identity baseline with Night Shift and True Tone disabled, after wake and with fixed brightness; (b) collect separate traces after toggling True Tone with stable warm and cool ambient light, then disable it again; (c) compare the observed words with the expected identity coefficients in the exact framework ABI (including order/sign/scale), and confirm nonidentity changes reverse when it is disabled. Keep the two features separate and repeat the sequence if the eight-sample cap is reached. Once the ABI is known, verify the active DSPP IDs and original PCC values from the device/SM8650 register description before a RAM-only experiment. Require neutral identity on startup and disable, seam-free output on both halves, correct off-diagonal behavior, preservation across sleep/resume and restoration of preexisting PCC state on return. CCT availability by itself does not demonstrate that a color matrix was applied. Without the payload and active routing, changing PCC remains disabled.
