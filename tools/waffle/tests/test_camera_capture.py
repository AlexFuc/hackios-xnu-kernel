"""Compile production camera routines against small host doubles (no Apple SDK/device required)."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile


def function(source, name):
    # This codebase puts the return type on its own line.
    i = source.index("\n" + name + "(")
    return source[source.rfind("\n", 0, i) + 1:source.index("\n}", i) + 2]


def check(services):
    device = (services / "camera_device.c").read_text(encoding="utf-8")
    stream = (services / "camera_device_stream.inc").read_text(encoding="utf-8")
    worker = (services / "camera_device_worker.inc").read_text(encoding="utf-8")
    isp = (services / "camera_isp.c").read_text(encoding="utf-8")
    header = (services / "annibale_camera.h").read_text(encoding="utf-8")
    struct = header[header.index("struct annibale_camera_frame {"):].split("\n};", 1)[0] + "\n};"
    names = [(device, ("replace_output_handler", "update_output_handler", "set_output_handlers", "config_number", "output_pool_attrs", "configured_format", "output_pixel_format", "discard_stale_pool")),
             (isp, ("cell_places", "raw10_px", "raw10_pack4", "isp_hdr_merge_raw10", "crop", "isp_frame_intrinsics")),
             (stream, ("zsl_matches", "still_deliver", "still_run", "still_dispatch"))]
    functions = "\n".join(function(src, name) for src, group in names for name in group)
    # Exercise both real still-renderer entry points, including allocator failure.
    functions += "\n#define malloc(n) test_alloc(n)\n"
    functions += "\n".join(function(isp, n) for n in ("isp_render_full_nv12", "isp_render_still_nv12"))
    functions += "\n#undef malloc\n"
    # Validate that exercised entry points are actually wired into capture/property dispatch.
    assert "return set_output_handlers(s, value);" in function(device, "stream_set_property")
    assert "discard_stale_pool(merged, values[i]);" in function(device, "stream_set_property")
    assert "out_pf[i] = output_pixel_format(" in function(device, "stream_copy_property")
    assert "still_prepare(s, out, &isp, f," in function(worker, "worker")
    assert "j->capture_epoch = s->capture_epoch" in function(stream, "still_prepare")
    assert "++s->capture_epoch" in function(stream, "stream_stop_locked")
    assert "zsl_matches(zf, shutter," in function(stream, "still_prepare")
    assert "isp_frame_intrinsics(" in function(stream, "attach_frame_intrinsics")
    assert "attach_frame_intrinsics(" in function(stream, "deliver_unlocked")
    faces_fn = function(stream, "build_detected_objects_info")
    assert '"AngleInfoRoll"' in faces_fn and '"AngleInfoYaw"' in faces_fn
    assert 'put(fd, "AngleInfoRoll"' in faces_fn and 'put(hd, "AngleInfoRoll"' in faces_fn
    fixture = Path(__file__).with_name("camera_capture_host.fixture.c").read_text(encoding="utf-8")
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)
        test = path / "test.c"
        test.write_text(fixture.replace("/* FRAME */", struct).replace("/* FUNCTIONS */", functions), encoding="utf-8")
        binary = path / ("capture.exe" if os.name == "nt" else "capture")
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                        str(test), "-lm", "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    check(Path(sys.argv[1]))
    print("Camera callbacks, pool formats, shutter/HDR, RAW alignment, fallback raster and per-frame crop intrinsics passed.")
