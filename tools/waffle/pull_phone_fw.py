#!/usr/bin/env python3
"""Read-only OnePlus 12 (waffle) ColorOS firmware extraction & staging validator.

Pulls Iris VPU3.3 firmware (vpu33_4v.mbn), OPLUS ALS library (oemconfig.so),
and optional NXP SpeakerBoost v4 DSP modules from a connected OnePlus 12 via
read-only `adb pull` (zero writes to the phone), verifies ELF/MBN magic headers
and SHA-256 digests, and prints exact iOS VFS / ramdisk staging targets.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

DEFAULT_OUT = Path(__file__).resolve().parents[4] / "work" / "phone-fw"

CORE_FILES = [
    (
        "vpu33_4v.mbn",
        "/vendor/firmware/vpu33_4v.mbn",
        "/annibale/fw/vpu33_4v.mbn (or ramdisk fw/vpu33_4v.mbn)",
        "Iris VPU3.3 Stage-2 hardware video decode/encode firmware",
    ),
    (
        "oemconfig.so",
        "/odm/lib/rfsa/adsp/oemconfig.so",
        "/odm/lib/rfsa/adsp/oemconfig.so",
        "OPLUS ADSP ambient light sensor (ALS) dynamic library",
    ),
]

NXP_FILES = [
    (
        "libtfadsp_sb4_0_rx.so",
        "/odm/lib/rfsa/adsp/libtfadsp_sb4_0_rx.so",
        "/odm/lib/rfsa/adsp/libtfadsp_sb4_0_rx.so",
        "NXP SpeakerBoost v4 RX AMDB module (0x1700b911)",
    ),
    (
        "libtfadsp_sb4_0_tx.so",
        "/odm/lib/rfsa/adsp/libtfadsp_sb4_0_tx.so",
        "/odm/lib/rfsa/adsp/libtfadsp_sb4_0_tx.so",
        "NXP VI-sense TX AMDB module (0x1700b912)",
    ),
]


def find_adb(explicit):
    if explicit:
        p = Path(explicit).resolve()
        return str(p) if p.is_file() else None
    found = shutil.which("adb")
    if found:
        return found
    local_app = os.environ.get("LOCALAPPDATA", "")
    candidates = [
        Path(local_app) / "Android" / "Sdk" / "platform-tools" / "adb.exe" if local_app else None,
        Path("C:/platform-tools/adb.exe"),
        Path("D:/platform-tools/adb.exe"),
        Path("C:/Program Files/Android/platform-tools/adb.exe"),
        Path("/usr/bin/adb"),
        Path("/usr/local/bin/adb"),
    ]
    for c in candidates:
        if c and c.is_file():
            return str(c)
    return None


def sha256_file(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_elf_file(path):
    if not path.is_file():
        return False, "missing"
    size = path.stat().st_size
    if size < 52:
        return False, f"truncated ELF ({size} bytes)"
    with path.open("rb") as f:
        ident = f.read(16)
    if ident[:4] != b"\x7fELF" or ident[4] not in (1, 2) or ident[5:7] != b"\x01\x01":
        return False, "expected a little-endian ELF32 or ELF64 file"
    if ident[4] == 2 and size < 64:
        return False, f"truncated ELF64 ({size} bytes)"
    return True, f"ELF OK, {size} bytes, sha256={sha256_file(path)}"


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--adb", help="explicit path to adb binary")
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT, help="local output staging dir")
    ap.add_argument("--with-nxp", action="store_true", help="also pull NXP SpeakerBoost v4 .so modules")
    ap.add_argument("--dry-run", action="store_true", help="print planned read-only adb pull commands without executing")
    ap.add_argument("--check-local", action="store_true", help="verify already-pulled files in --out without calling adb")
    args = ap.parse_args()

    targets = list(CORE_FILES) + (list(NXP_FILES) if args.with_nxp else [])

    if args.check_local:
        print(f"[check-local] Verifying firmware files in {args.out}:")
        ok_all = True
        for name, _src, stage, desc in targets:
            dst = args.out / name
            ok, msg = verify_elf_file(dst)
            status = "PASS" if ok else "MISSING/FAIL"
            print(f"  [{status}] {name}: {msg}")
            print(f"           stage -> {stage} ({desc})")
            ok_all = ok_all and ok
        return 0 if ok_all else 1

    adb = find_adb(args.adb)
    if args.dry_run:
        print(f"[dry-run] adb={adb or 'NOT FOUND (install Android platform-tools or pass --adb)'}")
        print(f"[dry-run] output dir: {args.out}")
        for name, src, stage, desc in targets:
            print(f"  adb pull {src} {args.out / name}")
            print(f"    -> stage to {stage} ({desc})")
        return 0

    if not adb:
        print("ERROR: adb not found in PATH or standard platform-tools directories. Pass --adb <path>.", file=sys.stderr)
        return 2

    dev_out = subprocess.run([adb, "devices", "-l"], capture_output=True, text=True, check=False)
    if dev_out.returncode != 0:
        print(f"ERROR: adb devices failed: {dev_out.stderr.strip()}", file=sys.stderr)
        return 1
    devices = [fields[0] for line in dev_out.stdout.splitlines()[1:]
               if len(fields := line.split()) >= 2 and fields[1] == "device"]
    if len(devices) != 1:
        print(f"ERROR: Expected one authorized Android/ColorOS device, found {len(devices)}", file=sys.stderr)
        return 1

    args.out.mkdir(parents=True, exist_ok=True)
    manifest_lines = []
    with tempfile.TemporaryDirectory(dir=args.out) as tmp:
        staging = Path(tmp)
        for name, src, stage, desc in targets:
            dst = staging / name
            res = subprocess.run([adb, "-s", devices[0], "pull", src, str(dst)],
                                 capture_output=True, text=True, check=False)
            if res.returncode != 0:
                print(f"[FAIL] {name} ({src}): {res.stderr.strip() or res.stdout.strip()}", file=sys.stderr)
                return 1
            ok, msg = verify_elf_file(dst)
            print(f"[{'PASS' if ok else 'FAIL'}] {name}: {msg}")
            print(f"       stage -> {stage} ({desc})")
            if not ok:
                return 1
            manifest_lines.append(f"{sha256_file(dst)}  {name}")

        manifest = staging / "manifest.sha256"
        manifest.write_text("\n".join(manifest_lines) + "\n", encoding="utf-8")
        for name, *_ in targets:
            (staging / name).replace(args.out / name)
        manifest.replace(args.out / manifest.name)
        print(f"Wrote SHA-256 manifest: {args.out / manifest.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
