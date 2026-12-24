"""Single-capture RAW/PD scatter I/O and short/mismatched frame regression."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def function(source, name):
    i = source.index("\n" + name + "(")
    return source[source.rfind("\n", 0, i) + 1:source.index("\n}", i) + 2]


def structure(source, name):
    return source[source.index("struct " + name + " {"):].split("\n};", 1)[0] + "\n};"


def check(services, sanitize=False):
    native = (services / "camera_device_native.inc").read_text(encoding="utf-8")
    worker = (services / "camera_device_worker.inc").read_text(encoding="utf-8")
    header = (services / "annibale_camera.h").read_text(encoding="utf-8")
    structs = "\n".join(structure(header,n) for n in ("annibale_camera_frame","annibale_camera_profile","annibale_camera_capture"))
    cap_at = header.index("ANNIBALE_CAM_CAPTURE_NO_PROFILE")
    enum_begin = header.rfind("enum {",0,cap_at)
    macro_end = header.index("/* CAMIOC_CAPTURE",cap_at)
    constants = header[enum_begin:macro_end]
    functions = "\n".join(function(native,n) for n in ("camera_native_frame","camera_native_pd_payload"))
    entry = function(worker,"worker")
    assert "bytes = main_bytes;" in entry
    assert entry.index("pd_buffer = malloc(pd_alloc)") < entry.index("while (s->state == CAM_STREAM_ACTIVE)")
    assert "camera_native_frame(device, &profile, buffer, bytes, pd_buffer, pd_alloc, &capture)" in entry
    assert entry.index("camera_native_pd_payload(f, pd_buffer, pd_alloc, main_bytes, received)") < entry.index("af_frame(device, &af, f, raw, pd_raw")
    assert entry.index("af_frame(device, &af, f, raw, pd_raw") < entry.index("zsl_worker_slot = zsl_record_frame(s, buffer")
    assert entry.index("dispatch_sync(s->still_deliver_queue") < entry.index("free(pd_buffer)")
    assert "pd_buffer" not in function(worker,"zsl_record_frame")
    assert native.count("readv(device, segments, 2)") == 1
    assert "n = read(device, buffer, main_total);" in function(native,"camera_native_frame")
    kernel_path = Path(__file__).resolve().parents[3] / "xnu/files/bsd/dev/annibale/annibale_camera_waffle.inc"
    kernel = function(kernel_path.read_text(encoding="utf-8"), "wcam_dev_read")
    assert kernel.index("lck_mtx_lock(wcam_dev_lock);") < kernel.index("uiomove((caddr_t)&frame")
    assert kernel.index("uiomove((caddr_t)&frame") < kernel.index("uiomove((caddr_t)src") < kernel.index("uiomove((caddr_t)pd_src")
    fixture = Path(__file__).with_name("camera_pd_read_host.fixture.c").read_text(encoding="utf-8")
    text = fixture.replace("/* STRUCTS */",structs).replace("/* STATES */",constants).replace("/* FUNCTIONS */",functions).replace("/* KERNEL */",kernel)
    with tempfile.TemporaryDirectory() as tmp:
        d=Path(tmp);src=d/"pd_read.c";exe=d/("pd_read.exe" if os.name=="nt" else "pd_read")
        src.write_text(text,encoding="utf-8")
        flags = ["-fsanitize=undefined","-fsanitize-undefined-trap-on-error"] if sanitize else []
        subprocess.run([os.environ.get("CC","cc"),"-std=c11","-O2","-Wall","-Wextra","-Werror",*flags,str(src),"-o",str(exe)],check=True)
        subprocess.run([str(exe)],check=True)


if __name__=="__main__":
    check(Path(sys.argv[1]),"--ubsan" in sys.argv[2:])
