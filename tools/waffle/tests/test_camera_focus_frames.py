"""Real AF frame gate, command handling and peak fallback on host-tested control traces."""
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


def check(services):
    worker = (services / "camera_device_worker.inc").read_text(encoding="utf-8")
    header = (services / "annibale_camera.h").read_text(encoding="utf-8")
    structs = structure(header, "annibale_camera_frame") + "\n" + structure(worker, "af")
    functions = "\n".join(function(worker, n) for n in ("af_bounds", "af_go", "af_peak", "af_accept_frame"))
    af = function(worker, "af_frame")
    assert af.index("if (!af_accept_frame(af, f)) return;") < af.index("sharpness = isp_sharpness")
    assert "af->pos[0] = f->focus;" in af
    entry = function(worker, "worker")
    assert "af_stable, f->focus, focus_cmdid, want_objects" in entry
    assert "af.position_matched && af.sharpness > 0" in entry
    fixture = Path(__file__).with_name("camera_focus_frames_host.fixture.c").read_text(encoding="utf-8")
    text = fixture.replace("/* STRUCTS */", structs).replace("/* FUNCTIONS */", functions)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        src = root / "focus.c"
        binary = root / ("focus.exe" if os.name == "nt" else "focus")
        src.write_text(text, encoding="utf-8")
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                        str(src), "-lm", "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    check(Path(sys.argv[1]))
