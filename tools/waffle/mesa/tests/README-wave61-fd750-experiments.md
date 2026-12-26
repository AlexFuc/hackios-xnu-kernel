# Wave61 FD750 source experiments (not the golden runtime)

The known-good observed Wave61 graphics set remains Wave29 Metal bundle/dylib
and exact R27 AIR. These experiments are **not** that set, and must never
silently replace it. They use the Wave55 build recipe: Mesa 26.2.5 archive
SHA256 794b3d1729075dae7ebd47c7283b7ca0cdb5dec668f7f11cc0a5d82f6138a0a5,
AIR upstream 244fa89a4d30276fde0fdf285762d20eb5b4b221, FD750 early preamble
and FS texture prefetch disabled, and 344-byte draw ABI.

- `gmem-import`: conservative external linear subregion protection.
  Existing 0005 marks sysmem only when whole BO size is smaller than the
  padded layout. A subimage in a larger BO can still lack ownership of the
  following 4-row padding. Mark odd block-height and mipmapped LINEAR
  imports sysmem-only; carry the existing flag and pitch guard into the
  depth attachment path. Do not force tiled/UBWC or aligned ordinary images
  into sysmem.
- `rog-order`: AIR records ROG metadata but the runtime didn't pass the
  coherent bit. A6xx ignored explicit blend_coherent when a shader had no
  framebuffer-fetch output. Forward the flag and preserve the coherent
  request in the primitive-mode selection. Normal coherent framebuffer
  fetch modes remain identical. Register mode correctness is **not** proof
  of ordered texture/UAV accesses or cache coherency on hardware.
- `baseline`: default, does not apply either patch; the source fixture
  documents the original decisions.

`test-fd750-graphics-contract.py --mesa-dir <patched tree> --mode <mode>`
extracts the production import function, actual GMEM attachment decision
block and actual primitive-mode statements into a minimal C++ harness.
The driver layout allocator, BO object and GPU are mocked; no GPU simulation
or claims of visual correctness. Ordinary read/write color descriptors use
pipeline colorAttachmentPixelFormat count, not shader output count, and the
draw binds every supplied attachment. Missing read-only attachments cannot
be fabricated from shader metadata: real format/attachment diagnostics and a
device pixel test are needed before changing this API behavior. In particular
the upstream source documents that refusing certain CoreAnimation pipelines
previously caused backboardd respawns.

The gmem-import patch adapts the publicly available MIT licensed
[upstream 0049 in e221e51](https://github.com/iola1999/hackios-xnu-userland/commit/e221e5118146af55d37a993cbc244e9b58ca8185).
Attribution and license:

Copyright (c) 2026 OOSEX GANG

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

**Device gate (not executed):** OnePlus 12/A750, same kernel and userland as
Wave61. Compare gold vs Wave55 AIR-only baseline vs each experiment separately,
using native Wave29 Metal if ABI/entry-point compatibility is established.
Use upstream `tools/air/fbfetch-mrt.m/.metal`, including wrong-DATA1 negative
control, 8 pixel-exact MRT cases, large surfaces and MSAA, on explicit
GMEM/sysmem paths. Include an imported LINEAR odd-height/offset/mip/depth
guard-zone case and a ROG overlapping-triangle raster test; verify actual
color/output attachment, layout, fence and mode counters. Exercise Control
Center open/close/repeated blur, Settings, app round-corner transitions,
multitasking, Safari and camera video/texture paths. Device and render-cache
state should be controlled. Do not claim a fix until repeated readback passes
on the actual GPU. Never flash or boot without specific user approval.
