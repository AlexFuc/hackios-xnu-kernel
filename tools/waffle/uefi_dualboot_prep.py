#!/usr/bin/env python3
"""L5 OnePlus 12 (waffle / SM8650) independent UEFI / dual-boot (boot_b) preparation kit.

Safety-first, dry-run-by-default CLI that:
  1. Generates/verifies a read-only pre-flash backup plan & SHA-256 manifest for
     boot_a/b, init_boot_a/b, vendor_boot_a/b, dtbo_a/b, and abl_a/b.
  2. Validates a candidate standalone UEFI/loader Android boot image (ANDROID!
     magic, header version, partition size limit, SHA-256).
  3. Enforces active-slot guards (strictly refuses targeting boot_a when
     current-slot=a or boot_b when current-slot=b) and never touches EFS/modemst.
  4. Keeps --dry-run ON by default; requires --i-understand-flash-risk to emit
     flash commands and never flashes automatically without explicit confirmation.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import struct
import sys
from datetime import datetime, timezone

WORKSPACE_ROOT = pathlib.Path(__file__).resolve().parents[4]
DEFAULT_BACKUP_DIR = WORKSPACE_ROOT / "backups" / "uefi-precheck"

ANDROID_BOOT_MAGIC = b"ANDROID!"
BOOT_PARTITION_MAX_BYTES = 192 * 1024 * 1024  # 192 MiB OnePlus 12 boot_a/b limit

BACKUP_PARTITIONS: tuple[str, ...] = (
    "boot_a",
    "boot_b",
    "init_boot_a",
    "init_boot_b",
    "vendor_boot_a",
    "vendor_boot_b",
    "dtbo_a",
    "dtbo_b",
    "abl_a",
    "abl_b",
)

FORBIDDEN_PARTITIONS: frozenset[str] = frozenset(
    {
        "modemst1",
        "modemst2",
        "fsg",
        "fsc",
        "persist",
        "xbl_a",
        "xbl_b",
        "xbl_config_a",
        "xbl_config_b",
        "userdata",
    }
)


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def validate_boot_image(img_path: pathlib.Path) -> dict[str, object]:
    """Validate an Android boot image header (v0..v4) and size bounds."""
    if not img_path.is_file():
        raise FileNotFoundError(f"Boot image not found: {img_path}")
    size = img_path.stat().st_size
    if size < 4096:
        raise ValueError(f"Boot image too small ({size} bytes): {img_path}")
    if size > BOOT_PARTITION_MAX_BYTES:
        raise ValueError(
            f"Boot image exceeds partition limit ({size} > {BOOT_PARTITION_MAX_BYTES} bytes)"
        )

    with img_path.open("rb") as f:
        hdr = f.read(1584)
    if len(hdr) < 64 or hdr[:8] != ANDROID_BOOT_MAGIC:
        raise ValueError(
            f"Invalid Android boot image magic in {img_path}: expected {ANDROID_BOOT_MAGIC!r}, got {hdr[:8]!r}"
        )

    kernel_size = struct.unpack_from("<I", hdr, 8)[0]
    header_version = struct.unpack_from("<I", hdr, 40)[0]
    if header_version > 4:
        raise ValueError(f"Unsupported Android boot header version {header_version} in {img_path}")
    if header_version >= 3:
        page_size = 4096
        ramdisk_size, _, header_size = struct.unpack_from("<III", hdr, 12)
        expected_header = 1580 if header_version == 3 else 1584
        if header_size != expected_header:
            raise ValueError(f"Invalid v{header_version} header size {header_size} in {img_path}")
    else:
        page_size = struct.unpack_from("<I", hdr, 36)[0]
        ramdisk_size = struct.unpack_from("<I", hdr, 16)[0]
        if page_size < 2048 or page_size > 65536 or page_size & (page_size - 1):
            raise ValueError(f"Invalid boot page size {page_size} in {img_path}")
    ramdisk_start = page_size + ((kernel_size + page_size - 1) // page_size) * page_size
    if kernel_size == 0 or page_size + kernel_size > size or (
        ramdisk_size != 0 and ramdisk_start + ramdisk_size > size
    ):
        raise ValueError(f"Missing or truncated boot image payload in {img_path}")
    if header_version == 4:
        signature_size = struct.unpack_from("<I", hdr, 1580)[0]
        signature_start = ramdisk_start + ((ramdisk_size + page_size - 1) // page_size) * page_size
        if signature_size != 0 and signature_start + signature_size > size:
            raise ValueError(f"Truncated boot image signature in {img_path}")

    digest = sha256_file(img_path)
    return {
        "path": str(img_path.resolve()),
        "size_bytes": size,
        "header_version": header_version,
        "kernel_size": kernel_size,
        "sha256": digest,
    }


def check_target_slot_guard(active_slot: str, target_slot: str) -> str:
    """Strictly refuse targeting the active ColorOS slot or any forbidden partition."""
    active = active_slot.strip().lower()
    target = target_slot.strip().lower()
    if active not in ("a", "b"):
        raise ValueError(f"Invalid active slot {active_slot!r}; expected 'a' or 'b'")
    if target not in ("a", "b"):
        raise ValueError(f"Invalid target slot {target_slot!r}; expected 'a' or 'b'")
    if target == active:
        raise PermissionError(
            f"SAFETY REFUSAL: target slot '{target}' equals active ColorOS slot '{active}' "
            f"(boot_{target} is protected)"
        )
    target_part = f"boot_{target}"
    if target_part in FORBIDDEN_PARTITIONS:
        raise PermissionError(f"SAFETY REFUSAL: partition {target_part!r} is forbidden")
    return target_part


def build_backup_manifest(backup_dir: pathlib.Path, active_slot: str) -> dict[str, object]:
    """Scan existing read-only backups and build an auditable SHA-256 manifest + plan."""
    entries: list[dict[str, object]] = []
    for part in BACKUP_PARTITIONS:
        img_file = backup_dir / f"{part}.orig.img"
        exists = img_file.is_file() and img_file.stat().st_size > 0
        entries.append(
            {
                "partition": part,
                "backup_file": str(img_file),
                "present": exists,
                "size_bytes": img_file.stat().st_size if exists else 0,
                "sha256": sha256_file(img_file) if exists else None,
                "pull_cmd": f"adb shell su -c 'dd if=/dev/block/by-name/{part} bs=4M' > {img_file}",
            }
        )
    return {
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "device": "OnePlus 12 (waffle / SM8650)",
        "active_slot": active_slot,
        "backup_dir": str(backup_dir),
        "forbidden_partitions": sorted(FORBIDDEN_PARTITIONS),
        "partitions": entries,
    }


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="L5 OnePlus 12 (waffle) independent UEFI / dual-boot (boot_b) preparation & pre-flash verifier."
    )
    parser.add_argument(
        "--backup-dir",
        type=pathlib.Path,
        default=DEFAULT_BACKUP_DIR,
        help=f"Directory for read-only pre-flash partition backups & SHA-256 manifest (default: {DEFAULT_BACKUP_DIR})",
    )
    parser.add_argument(
        "--verify-image",
        type=pathlib.Path,
        default=None,
        help="Path to candidate standalone UEFI/loader boot image (e.g. waffle-p1c.img or Mu-waffle-0.img)",
    )
    parser.add_argument(
        "--active-slot",
        choices=["a", "b"],
        help="Current ColorOS slot reported by `fastboot getvar current-slot` (dry-run preview defaults to a)",
    )
    parser.add_argument(
        "--target-slot",
        choices=["a", "b"],
        default="b",
        help="Inactive target slot for dual-boot installation (default: b; must != --active-slot)",
    )
    parser.add_argument(
        "--write-manifest",
        action="store_true",
        help="Write backup_manifest.json into --backup-dir (host-side only; zero device writes)",
    )
    parser.add_argument(
        "--dry-run",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="Dry-run mode (default: True). Never flashes the device.",
    )
    parser.add_argument(
        "--i-understand-flash-risk",
        action="store_true",
        help="Explicit acknowledgement required to emit the guarded fastboot flash command sequence.",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    emit_plan = not args.dry_run and args.i_understand_flash_risk
    if emit_plan and args.active_slot is None:
        print("ERROR: pass the current ColorOS slot explicitly with --active-slot.", file=sys.stderr)
        return 2
    if args.active_slot is None:
        args.active_slot = "a"


    target_part = check_target_slot_guard(args.active_slot, args.target_slot)
    manifest = build_backup_manifest(args.backup_dir, args.active_slot)
    present_count = sum(1 for p in manifest["partitions"] if p["present"])
    print(
        f"[L5 prep] device=waffle active_slot={args.active_slot} target={target_part} "
        f"backups={present_count}/{len(BACKUP_PARTITIONS)} dry_run={args.dry_run}"
    )

    if args.write_manifest:
        args.backup_dir.mkdir(parents=True, exist_ok=True)
        out = args.backup_dir / "backup_manifest.json"
        out.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        print(f"[L5 prep] wrote host manifest: {out}")

    img_info = None
    if args.verify_image is not None:
        img_info = validate_boot_image(args.verify_image)
        print(
            f"[L5 prep] image OK: {img_info['path']} "
            f"(size={img_info['size_bytes']} B, hdr_v={img_info['header_version']}, "
            f"kernel={img_info['kernel_size']} B, sha256={str(img_info['sha256'])[:16]})"
        )

    if not emit_plan:
        print("[L5 prep] DRY-RUN / SAFE MODE: zero flash commands emitted or executed.")
        print(
            f"[L5 prep] Rollback would restore the active slot {args.active_slot} and use "
            f"the original {target_part} backup in {args.backup_dir}."
        )
        return 0

    if img_info is None:
        print("ERROR: --verify-image is required when emitting guarded flash commands.", file=sys.stderr)
        return 2
    present = {entry["partition"] for entry in manifest["partitions"] if entry["present"]}
    if not {"boot_a", "boot_b"} <= present:
        print(
            "ERROR: Refusing to emit flash commands until boot_a.orig.img and boot_b.orig.img "
            f"backups are present in {args.backup_dir}.",
            file=sys.stderr,
        )
        return 2
    for slot in ("a", "b"):
        try:
            validate_boot_image(args.backup_dir / f"boot_{slot}.orig.img")
        except (OSError, ValueError) as error:
            print(f"ERROR: Invalid boot_{slot} backup: {error}", file=sys.stderr)
            return 2

    print("[L5 prep] GUARDED FLASH COMMANDS (manual execution only after final on-device sign-off):")
    print(f"  fastboot getvar current-slot   # MUST return '{args.active_slot}'")
    print(f"  fastboot flash {target_part} \"{img_info['path']}\"")
    print(f"  # Rollback: fastboot --set-active={args.active_slot} && fastboot reboot")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
