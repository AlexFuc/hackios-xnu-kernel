#!/usr/bin/env python3
"""Automated end-to-end test of the waffle_faced Vision pipeline on macOS.

Compiles tools/waffle/userland/src/waffle_faced.mm as a host binary
(-DWAFFLE_FACED_HOST_TEST: /dev/annibale-face ioctls and Darwin notifications
go to tools/tests/waffle_faced_host_harness.mm, which records them) and drives
the real Vision stack (VNDetectFaceRectanglesRequest +
VNGenerateImageFeaturePrintRequest + computeDistance) through:

  version/status -> enroll (2 still images) -> list -> positive match + notify
  -> impostor rejection -> unarmed arm=0 path -> inconsistent enrollment
  -> non-face rejection -> threshold override -> template tamper detection
  -> forget/drop -> selftest PASS -> selftest PARTIAL (arm=0) -> cleanup

Fixture images (same person A1/A2/A3, different person B1, no-face JPEG) are
looked up in --fixtures / WAFFLE_FACE_FIXTURES / <workspace>/assets/fixtures/faceid.
Missing fixtures => SKIP (exit 0) so CI without the local fixture stays green.
"""
from pathlib import Path
import argparse
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "tools/waffle/userland/src/waffle_faced.mm"
CORE = ROOT / "tools/waffle/userland/src/waffle_face_core.mm"
HARNESS = ROOT / "tools/tests/waffle_faced_host_harness.mm"
NO_FACE = Path("/System/Library/CoreServices/DefaultBackground.jpg")


def find_fixtures(explicit: str | None) -> Path | None:
    cands = []
    if explicit:
        cands.append(Path(explicit))
    env = os.environ.get("WAFFLE_FACE_FIXTURES")
    if env:
        cands.append(Path(env))
    cands.append(ROOT.parent / "assets/fixtures/faceid")
    for c in cands:
        if all((c / n).is_file() for n in ("faceA1.jpg", "faceA2.jpg", "faceA3.jpg", "faceB1.jpg")):
            return c
    return None


def build_host(build: Path, state_dir: Path) -> Path:
    exe = build / "waffle_faced_host"
    cmd = [
        "xcrun", "--sdk", "macosx", "clang++",
        "-std=c++17", "-O1", "-fobjc-arc", "-fblocks",
        "-Wall", "-Wextra", "-Werror",
        "-DWAFFLE_FACED_HOST_TEST",
        "-DWAFFLE_FACED_VERSION=\"1.0.0\"",
        f'-DWFFACE_FACE_DIR="{state_dir}"',
        "-I", str(ROOT / "tools/waffle/userland/src"),
        str(CORE), str(SRC), str(HARNESS),
        "-framework", "Foundation", "-framework", "AVFoundation",
        "-framework", "Vision", "-framework", "CoreMedia",
        "-framework", "CoreVideo", "-framework", "CoreGraphics",
        "-framework", "CoreImage", "-framework", "ImageIO",
        "-o", str(exe),
    ]
    subprocess.run(cmd, check=True)
    return exe


class Runner:
    def __init__(self, exe: Path, events: Path, force_local: bool = False,
                 backend: str | None = None):
        self.exe = exe
        self.events = events
        self.force_local = force_local
        self.backend = backend
        self.events.write_text("", encoding="utf-8")

    def clear(self):
        self.events.write_text("", encoding="utf-8")

    def events_text(self) -> str:
        return self.events.read_text(encoding="utf-8")

    def run(self, *args: str, arm: bool = True):
        env = dict(os.environ)
        env["WAFFLE_FACED_HOST_EVENTS"] = str(self.events)
        if self.backend is not None:
            env["WAFFLE_FACE_BACKEND"] = self.backend
            env.pop("WAFFLE_FACE_FORCE_LOCAL_EMBED", None)
        else:
            env.pop("WAFFLE_FACE_BACKEND", None)
            if self.force_local:
                env["WAFFLE_FACE_FORCE_LOCAL_EMBED"] = "1"
            else:
                env.pop("WAFFLE_FACE_FORCE_LOCAL_EMBED", None)
        if not arm:
            env["WAFFLE_FACED_HOST_ARM"] = "0"
        else:
            env.pop("WAFFLE_FACED_HOST_ARM", None)
        p = subprocess.run([str(self.exe), *args], capture_output=True, text=True,
                           env=env, timeout=120)
        return p.returncode, p.stdout, p.stderr


def expect(cond: bool, msg: str, *, rc=None, out="", err=""):
    if not cond:
        detail = f"\n  rc={rc}\n  stdout={out[-1500:]!r}\n  stderr={err[-2500:]!r}"
        raise AssertionError(msg + detail)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--fixtures", default=None)
    args = ap.parse_args()

    fx = find_fixtures(args.fixtures)
    if fx is None:
        print("waffle_faced vision host tests: SKIP (fixture images not found)")
        return 0

    with tempfile.TemporaryDirectory(prefix="waffle-faced-vision-") as td:
        td = Path(td)
        state = td / "face"
        exe = build_host(td, state)
        events = td / "events.log"
        r = Runner(exe, events)
        tmpl = state / "uid-501.bin"
        tmpl5099 = state / "uid-5099.bin"

        # 1. version / status
        rc, out, err = r.run("version")
        expect(rc == 0 and out.strip() == "1.0.0", "version", rc=rc, out=out, err=err)
        rc, out, err = r.run("status")
        st = json.loads(out.strip())
        expect(rc == 0 and st["registered"] == 1 and st["abi"] == 1, "status", rc=rc, out=out, err=err)

        # 2. enroll from two still images -> 0600 template under 0700 dir
        #    Default auto backend uses Apple native VNCreateFaceprintRequest (ANFRv4_MD2).
        rc, out, err = r.run("enroll", "--input-image", str(fx / "faceA1.jpg"),
                             "--input-image", str(fx / "faceA2.jpg"))
        expect(rc == 0 and "saved 2 templates" in err and "intra-template worst distance" in err and
               "Apple VNCreateFaceprintRequest active" in err and "threshold 0.560" in err,
               "enroll from images (ANFR)", rc=rc, out=out, err=err)
        expect(tmpl.is_file(), "template file missing")
        expect(stat.S_IMODE(tmpl.stat().st_mode) == 0o600, "template mode != 0600",
               rc=None, err=oct(tmpl.stat().st_mode))
        expect(stat.S_IMODE(state.stat().st_mode) == 0o700, "face dir mode != 0700",
               rc=None, err=oct(state.stat().st_mode))
        expect(tmpl.read_bytes()[:8] == b"WFFACET1", "template magic")

        # 3. list
        rc, out, err = r.run("list")
        expect(rc == 0 and "templates=2" in out and "crc=ok" in out, "list", rc=rc, out=out, err=err)

        # 4. positive match (variant A3, not enrolled) -> MATCH for_unlock=1 + notify
        r.clear()
        rc, out, err = r.run("match-once", "--input-image", str(fx / "faceA3.jpg"), "--notify")
        expect(rc == 0 and "armed bio unlock" in err, "positive match", rc=rc, out=out, err=err)
        ev = r.events_text()
        expect("match uid=501 unlock=1 cred=0 armed=1" in ev, "MATCH request fields", rc=rc, err=ev)
        expect("notify com.annibale.face.unlock" in ev, "notify posted", rc=rc, err=ev)
        expect("cred=1" not in ev, "must never ask for ACM credential context", rc=rc, err=ev)

        # 5. different person B1 -> rejected, gate untouched
        r.clear()
        rc, out, err = r.run("match-once", "--input-image", str(fx / "faceB1.jpg"))
        expect(rc == 4 and "rejected" in err, "impostor rejection", rc=rc, out=out, err=err)
        expect(r.events_text().strip() == "", "impostor must not reach the gate/notify",
               rc=rc, err=r.events_text())

        # 6. arm=0 path: gate accepted, not armed -> rc 3, no notify
        r.clear()
        rc, out, err = r.run("match-once", "--input-image", str(fx / "faceA3.jpg"), "--notify", arm=False)
        expect(rc == 3 and "not armed" in err, "armed=0 path", rc=rc, out=out, err=err)
        ev = r.events_text()
        expect("match uid=501 unlock=1 cred=0 armed=0" in ev and "notify " not in ev,
               "arm=0 must not notify", rc=rc, err=ev)

        # 7. inconsistent enrollment A1+B1 must fail and write nothing
        rc, out, err = r.run("enroll", "-u", "502", "--input-image", str(fx / "faceA1.jpg"),
                             "--input-image", str(fx / "faceB1.jpg"))
        expect(rc == 1 and "inconsistent" in err, "inconsistent enrollment", rc=rc, out=out, err=err)
        expect(not (state / "uid-502.bin").exists(), "rejected enrollment must not write file")

        # 8. no-face image handling (if the OS background JPEG exists)
        if NO_FACE.is_file():
            rc, out, err = r.run("match-once", "--input-image", str(NO_FACE))
            expect(rc == 4 and "no face" in err, "no-face match", rc=rc, out=out, err=err)
            rc, out, err = r.run("enroll", "-u", "502", "--input-image", str(NO_FACE))
            expect(rc == 1 and "no face" in err, "no-face enroll", rc=rc, out=out, err=err)

        # 9. threshold override: A3 (best ~0.11) must be rejected at 0.05
        r.clear()
        rc, out, err = r.run("match-once", "--input-image", str(fx / "faceA3.jpg"), "--threshold", "0.05")
        expect(rc == 4 and "rejected" in err, "threshold override", rc=rc, out=out, err=err)
        expect(r.events_text().strip() == "", "threshold reject must not reach gate",
               rc=rc, err=r.events_text())

        # 10. tampered template -> load failure, no match
        data = bytearray(tmpl.read_bytes())
        data[40] ^= 0xff
        tmpl.write_bytes(data)
        r.clear()
        rc, out, err = r.run("match-once", "--input-image", str(fx / "faceA3.jpg"))
        expect(rc == 5 and ("failed header validation" in err or "unarchive failed" in err),
               "tamper detection", rc=rc, out=out, err=err)
        expect(r.events_text().strip() == "", "tampered template must not reach gate",
               rc=rc, err=r.events_text())

        # 11. wrong mode -> refused
        tmpl.chmod(0o644)
        rc, out, err = r.run("list")
        expect(rc != 0 and "mode 0600" in err, "template mode check", rc=rc, out=out, err=err)
        tmpl.chmod(0o600)

        # 12. forget + drop
        rc, out, err = r.run("forget")
        expect(rc == 0 and not tmpl.exists(), "forget", rc=rc, out=out, err=err)
        expect("drop" in r.events_text(), "forget drops grant", rc=rc, err=r.events_text())
        rc, out, err = r.run("list")
        expect(rc == 1, "list after forget", rc=rc, out=out, err=err)

        # 13. selftest PASS (grants, notification, cleanup, dedicated uid)
        r.clear()
        rc, out, err = r.run("selftest", "--fixtures", str(fx), "--notify")
        expect(rc == 0, "selftest PASS", rc=rc, out=out, err=err)
        res = json.loads(out.strip().splitlines()[-1])
        expect(res["selftest"] == "PASS" and res["uid"] == 5099 and res["kernel_gate"] == 1 and
               res["camera_probe"] == -2 and res["negative_rc"] == 4 and res["positive_rc"] == 0,
               "selftest json", rc=rc, out=out, err=err)
        ev = r.events_text()
        expect("match uid=5099 unlock=1 cred=0 armed=1" in ev, "selftest uses uid 5099", rc=rc, err=ev)
        expect("notify com.annibale.face.unlock" in ev, "selftest notify", rc=rc, err=ev)
        expect("drop" in ev, "selftest drops grant", rc=rc, err=ev)
        expect(not tmpl5099.exists(), "selftest must clean up its template")

        # 14. selftest PARTIAL when the boot/policy gate refuses the arm
        rc, out, err = r.run("selftest", "--fixtures", str(fx), arm=False)
        expect(rc == 10, "selftest PARTIAL rc", rc=rc, out=out, err=err)
        res = json.loads(out.strip().splitlines()[-1])
        expect(res["selftest"] == "PARTIAL" and res["positive_rc"] == 3,
               "selftest PARTIAL json", rc=rc, out=out, err=err)

        # 15. Verify secondary backend: VNGenerateImageFeaturePrintRequest (SceneNet_v5)
        rs = Runner(exe, events, backend="sceneprint")
        rc, out, err = rs.run("enroll", "--input-image", str(fx / "faceA1.jpg"),
                              "--input-image", str(fx / "faceA2.jpg"))
        expect(rc == 0 and "saved 2 templates" in err and "threshold 0.360" in err,
               "sceneprint enroll", rc=rc, out=out, err=err)
        rs.clear()
        rc, out, err = rs.run("match-once", "--input-image", str(fx / "faceA3.jpg"), "--notify")
        expect(rc == 0 and "armed bio unlock" in err, "sceneprint positive match",
               rc=rc, out=out, err=err)
        rs.clear()
        rc, out, err = rs.run("match-once", "--input-image", str(fx / "faceB1.jpg"))
        expect(rc == 4 and "rejected" in err, "sceneprint impostor rejection",
               rc=rc, out=out, err=err)
        # Cross-backend safety: ANFR probe against SceneNet template must fail cleanly (rc=5)
        r.clear()
        rc, out, err = r.run("match-once", "--input-image", str(fx / "faceA3.jpg"))
        expect(rc == 5 and "distance computation failed" in err,
               "cross-backend mismatch must not match", rc=rc, out=out, err=err)
        expect(r.events_text().strip() == "", "cross-backend must not reach gate")
        rc, out, err = rs.run("forget")
        expect(rc == 0, "sceneprint forget", rc=rc, out=out, err=err)

        # 16. Repeat end-to-end enroll/match/impostor/tamper/selftest under the
        #     pure-C local face embedding fallback (no-weights fallback path).
        rl = Runner(exe, events, force_local=True)
        rc, out, err = rl.run("enroll", "--input-image", str(fx / "faceA1.jpg"),
                              "--input-image", str(fx / "faceA2.jpg"))
        expect(rc == 0 and "saved 2 templates" in err and "threshold 0.440" in err,
               "local embed enroll", rc=rc, out=out, err=err)
        rl.clear()
        rc, out, err = rl.run("match-once", "--input-image", str(fx / "faceA3.jpg"), "--notify")
        expect(rc == 0 and "armed bio unlock" in err, "local embed positive match",
               rc=rc, out=out, err=err)
        expect("notify com.annibale.face.unlock" in rl.events_text(), "local embed notify")
        rl.clear()
        rc, out, err = rl.run("match-once", "--input-image", str(fx / "faceB1.jpg"))
        expect(rc == 4 and "rejected" in err, "local embed impostor rejection",
               rc=rc, out=out, err=err)
        expect(rl.events_text().strip() == "", "local embed impostor must not reach gate")
        # Tamper inside the local embedding payload -> CRC32 / unarchive rejection
        ldata = bytearray(tmpl.read_bytes())
        ldata[len(ldata) // 2] ^= 0xff
        tmpl.write_bytes(ldata)
        rc, out, err = rl.run("match-once", "--input-image", str(fx / "faceA3.jpg"))
        expect(rc == 5 and "unarchive failed" in err, "local embed tamper",
               rc=rc, out=out, err=err)
        rc, out, err = rl.run("forget")
        expect(rc == 0, "local embed forget", rc=rc, out=out, err=err)
        rl.clear()
        rc, out, err = rl.run("selftest", "--fixtures", str(fx), "--notify")
        expect(rc == 0, "local embed selftest PASS", rc=rc, out=out, err=err)
        res = json.loads(out.strip().splitlines()[-1])
        expect(res["selftest"] == "PASS" and res["negative_rc"] == 4 and res["positive_rc"] == 0,
               "local embed selftest json", rc=rc, out=out, err=err)

    print("waffle_faced vision host tests: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
