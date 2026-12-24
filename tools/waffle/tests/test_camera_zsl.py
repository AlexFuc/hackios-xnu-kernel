"""Compile actual ZSL ownership/rotation and still-release functions with real pthreads."""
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
    dev = (services / "camera_device.c").read_text(encoding="utf-8")
    worker = (services / "camera_device_worker.inc").read_text(encoding="utf-8")
    stream = (services / "camera_device_stream.inc").read_text(encoding="utf-8")
    header = (services / "annibale_camera.h").read_text(encoding="utf-8")
    structs = structure(header, "annibale_camera_frame") + "\n" + structure(dev, "zsl_frame")
    functions = "\n".join(function(stream, n) for n in ("zsl_release_locked", "still_release_zsl", "zsl_matches"))
    functions += "\n" + "\n".join(function(worker, n) for n in ("zsl_record_frame", "zsl_invalidate_all"))
    entry = function(worker, "worker")
    assert "zsl_worker_slot = zsl_record_frame(" in entry
    assert entry.index("still_dispatch(s, pending_stills[k], buffer);") < entry.index("zsl_release_locked(s, zsl_worker_slot);")
    assert "buffer = next_buffer;" in entry
    assert "zf->epoch != s->capture_epoch" in function(stream, "still_prepare")
    assert "memcpy(s->still_pool[j->slot_idx].buf, frame, j->frame_bytes);" in function(stream, "still_dispatch")
    assert "s->zsl_ring[i].readers == 0" in function(stream, "stream_stop_locked")
    assert "memcpy(" not in function(worker, "zsl_record_frame")
    fixture = Path(__file__).with_name("camera_zsl_host.fixture.c").read_text(encoding="utf-8")
    text = fixture.replace("/* STRUCTS */", structs).replace("/* FUNCTIONS */", functions)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        src = root / "zsl.c"
        binary = root / ("zsl.exe" if os.name == "nt" else "zsl")
        src.write_text(text, encoding="utf-8")
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-pthread", str(src), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    check(Path(sys.argv[1]))
