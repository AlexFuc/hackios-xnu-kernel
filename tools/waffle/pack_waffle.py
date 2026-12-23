#!/usr/bin/env python3
"""Unified OnePlus 12 (waffle / SM8650 / iOS 26 23G90) payload packer CLI.

Packs verified xnuloader payloads with built-in safety assertions:
  1. Mach-O resident headroom check: kern_hi + ramdisk <= 0x4fc0000 (limit 0x5000000)
  2. Boot cmdline length check: len(cmdline) <= 849 bytes (ASCII)
  3. Input SHA-256 pinning (--require) and post-pack verbatim cmdline verification
"""

from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import struct
import subprocess
import sys

RESIDENT_BASE = 0xFFFFFFF007000000
RESIDENT_LIMIT = 0x5000000
RESIDENT_SAFE_MAX = 0x4FC0000
CMDLINE_MAX_LEN = 849

WORKSPACE_ROOT = pathlib.Path(__file__).resolve().parents[4]
DEFAULT_MKPAYLOAD = pathlib.Path(__file__).resolve().parents[2] / "xnuloader" / "mkpayload.py"
DEFAULT_OUTDIR = WORKSPACE_ROOT / "stageB" / "payload"
DEFAULT_BT_ADDR = os.environ.get("WAFFLE_BT_ADDR", "")

COMMON_ARGS = (
    "cpus=8 bootcpu=7 boot_defaults=2 root_apfs=ufs_darwin "
    "launchd_unsecure_cache=1 ufs=2 ufs_native=1 dl_max=1 "
    "island_w=920 island_h=310 island_top=67"
)

WIFI_ARGS_BASE = "pcie=10"

PROFILE_SPECS: dict[str, str] = {
    "verify": (
        "waffle_mic=3 waffle_cam=5 waffle_cam_rear=1 waffle_iris=1 waffle_periph=1 "
        "waffle_modem=1 waffle_ipa=1 autounlock=1 loader_return_after=72"
    ),
    "full": (
        "waffle_mic=4 cam=5 waffle_cam=2 waffle_cam_dev=1 torch=3 waffle_iris=2 "
        "waffle_iris_lazy=1 waffle_iris_bcm=1 "
        "waffle_periph=1 waffle_modem=2 waffle_ipa=2 waffle_bb=1 modem_nas_usage=2 autounlock=1 loader_return_after=85"
    ),
    "live": (
        "waffle_mic=4 cam=5 waffle_cam=2 waffle_cam_dev=1 torch=3 waffle_iris=2 "
        "waffle_iris_lazy=1 waffle_iris_bcm=1 "
        "waffle_periph=1 waffle_modem=2 waffle_ipa=2 waffle_bb=1 modem_nas_usage=2 "
        "autounlock=1"
    ),
    "live_nomodem": (
        "waffle_mic=4 cam=5 waffle_cam=2 waffle_cam_dev=1 torch=3 waffle_iris=2 "
        "waffle_periph=1 autounlock=1"
    ),
}


def build_cmdline(
    profile: str,
    *,
    bt_addr: str = DEFAULT_BT_ADDR,
    ifpc: bool = False,
    wifi_idle_poll_ms: int | None = None,
    perf: bool = False,
    extra_args: list[str] | None = None,
) -> str:
    """Assemble the boot cmdline for a profile while keeping all profiles within CMDLINE_MAX_LEN."""
    parts = [COMMON_ARGS, WIFI_ARGS_BASE]
    if bt_addr and profile != "verify":
        parts.append(f"bt_addr={bt_addr}")
    if ifpc:
        parts.append("adreno8_ifpc=1")
    if wifi_idle_poll_ms is not None:
        parts.append(f"wifi_idle_poll_ms={wifi_idle_poll_ms}")
    if perf:
        if "waffle_iris_lazy=" not in PROFILE_SPECS[profile]:
            parts.append("waffle_iris_lazy=1")
        if "waffle_iris_bcm=" not in PROFILE_SPECS[profile]:
            parts.append("waffle_iris_bcm=1")
    if profile in ("live", "full") and not any(
        arg.startswith("bb_sim_activation=") for arg in " ".join(extra_args or []).split()
    ):
        parts.append("bb_sim_activation=1")
    if profile in ("live", "full") and not any(
        arg.startswith("wifi_awdl=") for arg in " ".join(extra_args or []).split()
    ):
        parts.append("wifi_awdl=1")
    parts.append(PROFILE_SPECS[profile])
    if extra_args:
        parts.extend(a.strip() for a in extra_args if a.strip())
    return " ".join(parts)


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def check_resident_fit(kernel_path: pathlib.Path, ramdisk_path: pathlib.Path) -> tuple[int, int, int]:
    """Assert Mach-O kernel high VA + ramdisk size <= RESIDENT_SAFE_MAX (0x4fc0000)."""
    with kernel_path.open("rb") as f:
        header = f.read(32)
        if len(header) < 32:
            raise ValueError(f"Kernel too small to be a 64-bit Mach-O: {kernel_path}")
        magic, cputype, _, _, ncmds, sizeofcmds, _, _ = struct.unpack("<IIIIIIII", header)
        if magic != 0xFEEDFACF:
            raise ValueError(f"Unexpected Mach-O magic {magic:#x} in {kernel_path} (expected 0xfeedfacf)")
        if cputype != 0x0100000C or ncmds > sizeofcmds // 8:
            raise ValueError(f"Invalid arm64 Mach-O header: {kernel_path}")
        if sizeofcmds > os.fstat(f.fileno()).st_size - len(header):
            raise ValueError(f"Truncated Mach-O load commands: {kernel_path}")
        cmds = f.read(sizeofcmds)

    off = 0
    vmax = 0
    for _ in range(ncmds):
        if off + 8 > len(cmds):
            raise ValueError("Truncated Mach-O load command")
        cmd, cmdsize = struct.unpack_from("<II", cmds, off)
        if cmdsize < 8 or cmdsize % 8 or off + cmdsize > len(cmds):
            raise ValueError(f"Invalid Mach-O load command size: {cmdsize}")
        if cmd == 0x19:  # LC_SEGMENT_64
            if cmdsize < 72:
                raise ValueError("Truncated LC_SEGMENT_64")
            _, vmaddr, vmsize = struct.unpack_from("<16sQQ", cmds, off + 8)
            if vmsize:
                if vmaddr < RESIDENT_BASE or vmaddr + vmsize > 1 << 64:
                    raise ValueError("Mach-O segment falls outside the kernel address range")
                vmax = max(vmax, vmaddr + vmsize)
        off += cmdsize
    if off != sizeofcmds or not vmax:
        raise ValueError("Mach-O does not contain a complete kernel segment table")

    rel_hi = vmax - RESIDENT_BASE
    rd_size = ramdisk_path.stat().st_size
    rd_aligned = (rd_size + 0x3FFF) & ~0x3FFF  # match loader_05_layout_run_kernel.inc 16 KiB PAGE_SIZE_MAX align
    total = rel_hi + rd_aligned
    headroom = RESIDENT_LIMIT - total
    print(
        f"layout check: kern_hi={rel_hi:#x} + ramdisk={rd_size:#x} = {total:#x} "
        f"(limit {RESIDENT_LIMIT:#x}, safe_max {RESIDENT_SAFE_MAX:#x}, "
        f"headroom={headroom:#x} = {headroom // 1024} KiB)"
    )
    if total > RESIDENT_SAFE_MAX:
        raise AssertionError(
            f"OVERLAP RISK: kern_hi + ramdisk = {total:#x} exceeds safe max {RESIDENT_SAFE_MAX:#x}"
        )
    return rel_hi, rd_size, headroom


def validate_cmdline(profile: str, cmd: str) -> None:
    try:
        raw = cmd.encode("ascii")
    except UnicodeEncodeError as exc:
        raise AssertionError(f"[{profile}] cmdline contains non-ASCII characters") from exc
    print(f"[{profile}] cmd len={len(raw)} (limit {CMDLINE_MAX_LEN})")
    if any(byte < 32 or byte == 127 for byte in raw):
        raise ValueError(f"[{profile}] cmdline contains control characters")
    if len(raw) > CMDLINE_MAX_LEN:
        raise AssertionError(f"[{profile}] cmdline too long: {len(raw)} > {CMDLINE_MAX_LEN}")


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Unified OnePlus 12 (waffle) xnuloader payload packer with Mach-O headroom, cmdline, and SHA-256 checks."
    )
    parser.add_argument("--kernel", type=pathlib.Path, required=True, help="Path to Mach-O kernel.bin")
    parser.add_argument("--root", type=pathlib.Path, required=True, help="Path to root APFS ramdisk (e.g. root-r27.apfs)")
    parser.add_argument("--flashboot", type=pathlib.Path, required=True, help="Path to flashboot.apfs rdimage")
    parser.add_argument(
        "--apfs-tools", type=pathlib.Path,
        help="Path to the K90 userland tools/apfs directory used for firmware validation",
    )
    parser.add_argument(
        "--outdir",
        type=pathlib.Path,
        default=DEFAULT_OUTDIR,
        help=f"Output directory for packed payloads (default: {DEFAULT_OUTDIR})",
    )
    parser.add_argument(
        "--profile",
        choices=["verify", "full", "live", "live_nomodem", "all"],
        default="all",
        help="Payload profile to build (default: all)",
    )
    parser.add_argument(
        "--prefix",
        default="stageWaffle",
        help="Output filename prefix (default: stageWaffle -> stageWaffle_<profile>.bin)",
    )
    parser.add_argument(
        "--mkpayload",
        type=pathlib.Path,
        default=DEFAULT_MKPAYLOAD,
        help=f"Path to xnuloader mkpayload.py (default: {DEFAULT_MKPAYLOAD})",
    )
    parser.add_argument(
        "--bt-addr",
        default=DEFAULT_BT_ADDR,
        help="Bluetooth MAC address for non-verify profiles (env: WAFFLE_BT_ADDR; pass '' to omit)",
    )
    parser.add_argument(
        "--ifpc",
        action="store_true",
        help="Append adreno8_ifpc=1 for GPU idle power collapse",
    )
    parser.add_argument(
        "--wifi-idle-poll-ms",
        type=int,
        default=None,
        help="Append wifi_idle_poll_ms=<ms> (e.g. 10) to reduce idle Wi-Fi wakeups",
    )
    parser.add_argument(
        "--perf",
        action="store_true",
        help="Enable verified Iris perf/efficiency args (waffle_iris_lazy=1, waffle_iris_bcm=1); keep adreno8_ifpc=1 and wifi_idle_poll_ms opt-in",
    )
    parser.add_argument(
        "--extra-arg",
        action="append",
        default=[],
        help="Extra boot-arg token to append (repeatable)",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Validate inputs, Mach-O headroom, cmdline limits, and SHA-256 without writing payload binaries",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)

    for label, path in [("kernel", args.kernel), ("root", args.root), ("flashboot", args.flashboot)]:
        if not path.is_file():
            print(f"ERROR: {label} file not found: {path}", file=sys.stderr)
            return 2

    if not args.dry_run and not args.mkpayload.is_file():
        print(f"ERROR: mkpayload.py not found: {args.mkpayload}", file=sys.stderr)
        return 2

    selected = list(PROFILE_SPECS.keys()) if args.profile == "all" else [args.profile]
    commands = {}
    for profile in selected:
        cmd = build_cmdline(
            profile,
            bt_addr=args.bt_addr,
            ifpc=args.ifpc,
            wifi_idle_poll_ms=args.wifi_idle_poll_ms,
            perf=args.perf,
            extra_args=args.extra_arg,
        )
        validate_cmdline(profile, cmd)
        commands[profile] = cmd

    if any(profile != "verify" for profile in selected):
        from waffle_root import inspect_root
        inspect_root(args.root, apfs_tools=args.apfs_tools)
    check_resident_fit(args.kernel, args.root)
    ksha = sha256_file(args.kernel)
    rsha = sha256_file(args.root)
    fsha = sha256_file(args.flashboot)
    print(f"sha256: kernel={ksha[:16]} root={rsha[:16]} flashboot={fsha[:16]}")
    if not args.dry_run:
        args.outdir.mkdir(parents=True, exist_ok=True)

    for profile, cmd in commands.items():
        out_path = args.outdir / f"{args.prefix}_{profile}.bin"
        invoke = [
            sys.executable,
            "-I",
            str(args.mkpayload),
            "-o",
            str(out_path),
            "--usb",
            "--identity",
            "v57",
            "--memsize",
            "340000000",
            "--cmdline",
            cmd,
            "--exact-cmd",
            cmd,
            "--require",
            f"kernel={ksha}",
            "--require",
            f"ramdisk={rsha}",
            "--require",
            f"rdimage={fsha}",
            "--forbid-entry",
            "rdfile",
            "--forbid-entry",
            "rdres",
            f"kernel={args.kernel}",
            f"ramdisk={args.root}",
            f"rdimage={args.flashboot}",
        ]
        if args.dry_run:
            print(f"  -> [DRY-RUN] would pack {out_path} via {args.mkpayload.name}")
            continue

        subprocess.run(invoke, check=True)
        blob = out_path.read_bytes()
        if cmd.encode("ascii") not in blob:
            raise AssertionError(f"cmdline not found verbatim in {out_path}")
        out_sha = hashlib.sha256(blob).hexdigest()
        print(f"  -> OK {out_path} ({len(blob)} bytes, sha256={out_sha[:16]})")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
