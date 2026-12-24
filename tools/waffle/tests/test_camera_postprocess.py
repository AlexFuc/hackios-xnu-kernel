"""Compare Wave32 hot loops to frozen Wave31 reference; optional isolated host timing."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def function(source, name):
    i = source.index("\n" + name + "(")
    return source[source.rfind("\n", 0, i) + 1:source.index("\n}", i) + 2]


def check(services, benchmark=False):
    source = (services / "camera_isp.c").read_text(encoding="utf-8")
    header = (services / "annibale_camera.h").read_text(encoding="utf-8")
    frame = header[header.index("struct annibale_camera_frame {"):].split("\n};", 1)[0] + "\n};"
    helpers = "\n".join(function(source, n) for n in ("cell_places", "raw10_px", "raw10_pack4"))
    production = "\n".join(function(source, n) for n in ("isp_hdr_merge_raw10", "isp_still_ltm_y", "isp_still_usm_y"))
    here = Path(__file__).parent
    reference = (here / "camera_postprocess_reference.fixture.c").read_text(encoding="utf-8")
    fixture = (here / "camera_postprocess_host.fixture.c").read_text(encoding="utf-8")
    text = fixture.replace("/* FRAME */", frame).replace("/* HELPERS */", helpers).replace("/* REFERENCE */", reference).replace("/* PRODUCTION */", production)
    assert "isp_still_ltm_y(isp, f," in (services / "camera_device_stream.inc").read_text(encoding="utf-8")
    with tempfile.TemporaryDirectory() as directory:
        d = Path(directory)
        test = d / "postprocess.c"
        binary = d / ("postprocess.exe" if os.name == "nt" else "postprocess")
        test.write_text(text, encoding="utf-8")
        # Do not change floating-point rules to manufacture a speedup. Test the
        # compiler's normal contracted form AND the non-FMA build.
        for fp in ("-ffp-contract=off", "-ffp-contract=fast"):
            subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                            fp, str(test), "-lm", "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)
        if benchmark:
            subprocess.run([str(binary), "--bench"], check=True)


if __name__ == "__main__":
    check(Path(sys.argv[1]), "--bench" in sys.argv[2:])
