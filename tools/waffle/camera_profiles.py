#!/usr/bin/env python3
"""Generate Waffle-only media descriptors and the LYT808 register table locally.

The shipped CMCapture bridge reads fixed-length RWCTAB03 records. It consumes
geometry and timing, not sensor writes. The zero-reserved tail contains NO
register program. Only WCAMTAB1 is used for hardware by the Waffle kernel.
Never use the generated descriptors on the original K90 driver.
"""
import argparse
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from imx615_tab import HEADER, REGISTER, POWER, V502, words, require

ABI = struct.Struct("<8s22I32s")
FRONT = "camera-ov20b-front-mode4.tab"
BACK = "camera-ovx8000-wide-mode24.tab"


LYT808_MODES = {
    # mode_idx: (st0_geom, ll, fl, pclk, lanes, settle, cphy, fps, width, height, allow_pd)
    7: ((43, 32, 24, 1984, 1488, 10, 1), 14976, 2380, 205710000, 3, 63, 1, 24, 1984, 1488, False),
    21: ((43, 0, 0, 4096, 3072, 10, 1), 9696, 7528, 1373620000, 3, 45, 1, 30, 4096, 3072, True),
}


def rear_table(raw, mode_idx=21):
    require(mode_idx in LYT808_MODES, f"unsupported LYT808 mode {mode_idx}")
    st0_geom, ll, fl, pclk, lanes, settle, cphy, fps, width, height, allow_pd = LYT808_MODES[mode_idx]
    module = V502(raw)
    require(module.name() == "lyt808", "expected LYT808 module")
    require(words(module.driver, 44, 6) == (0x34, 2, 2, 0x16, 0x9186, 0xffff), "LYT808 identity")
    info = module.array(module.driver, 304, 16)
    require(len(info) == 1, "unexpected mode bank count")
    mode = module.array(info[0], 8, 392)[mode_idx]
    st = module.array(mode, 32, 76)
    if allow_pd:
        require(1 <= len(st) <= 2 and module.array(st[0], 0, 4) == [bytes(4)], "expected VC0 primary stream")
        if len(st) == 2:
            require(module.array(st[1], 0, 4) == [bytes(4)] and words(st[1], 0, 9)[2] == 0x30,
                    "expected VC0 DT=0x30 PD secondary stream")
    else:
        require(len(st) == 1 and module.array(st[0], 0, 4) == [bytes(4)], "expected VC0 only")
    require(words(st[0], 0, 9)[2:] == st0_geom, f"mode {mode_idx} VC geometry")
    w = words(mode, 0, 32)
    require((w[12], w[13], w[16], w[25], w[28], w[29]) == (ll, fl, pclk, lanes, settle, cphy),
            f"mode {mode_idx} timing or C-PHY")
    require(struct.unpack_from("<d", mode, 76)[0] == fps, "LYT808 frame rate")
    power = module.power(104)
    regs = (module.init(), module.settings(mode, 128),
            module.settings(module.driver, 456), module.settings(module.driver, 464))
    dimensions = {r: value for r, value, _, _ in regs[1]}
    require(tuple(dimensions[x] * 256 + dimensions[x+1] for x in (0x034c, 0x034e)) == (width, height),
            "sensor output must match DMA geometry")
    require(regs[2:] == ([(256, 1, 1, 0)], [(256, 0, 1, 0)]), "stream control")
    require(len(power) <= 16 and 0 < len(regs[0]) <= 1024 and 0 < len(regs[1]) <= 512, "program size")
    body = b"".join(POWER.pack(*row) for row in power)
    body += b"".join(REGISTER.pack(*row) for table in regs for row in table)
    return HEADER.pack(b"WCAMTAB1", HEADER.size + len(body), 0x1a, 0x16, 0x9186, mode_idx, width, height,
                       lanes, 43, fps * 1000, ll, fl, pclk, len(power), *map(len, regs),
                       hashlib.sha256(raw).digest()) + body


def descriptor(tab, sensor):
    magic, size, slave, reg, chip, mode, width, height, lanes, dt, fps, line, frame, pixel, *rest = HEADER.unpack_from(tab)
    require(sensor in (1, 2) and size == len(tab) and magic == b"WCAMTAB1" and dt == 43, "WCAMTAB1 header")
    require(HEADER.size + sum(rest[:-1]) * 12 == size and rest[-1] != bytes(32), "program length or origin")
    actual = (slave, reg, chip, mode, width, height, lanes, fps, line, frame, pixel)
    if sensor == 2:
        expected = (16, 22, 0x615, 1, 3280, 2464, 4, 30000, 3768, 2512, 286520000)
        n, abi_mode, bayer, settle = 6440, 4, 0, 28  # ColorOS: RGGB with no odd-pixel mode crop
        require(actual == expected, "unverified sensor mode")
    else:
        rear_modes = {
            (26, 22, 0x9186, 7, 1984, 1488, 3, 24000, 14976, 2380, 205710000): (16136, 24, 0, 63),
            (26, 22, 0x9186, 21, 4096, 3072, 3, 30000, 9696, 7528, 1373620000): (16136, 24, 0, 45),
        }
        require(actual in rear_modes, "unverified sensor mode")
        n, abi_mode, bayer, settle = rear_modes[actual]
    stride = (width * 5 // 4 + 15) & ~15
    require(stride * height <= 16 * 1024 * 1024, "DMA exceeds slot")
    return ABI.pack(b"RWCTAB03", n, sensor, abi_mode, width, height, stride, bayer,
                    0x3210, lanes, settle, 0, dt, pixel, line, frame, fps, *([0] * 6), rest[-1]).ljust(n, b"\0")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--imx615", type=Path, required=True, help="existing IMX615 WCAMTAB1 table")
    p.add_argument("--lyt808", type=Path, required=True, help="Sunny LYT808 original module")
    p.add_argument("--lyt808-mode", type=int, choices=(7, 21), default=21, help="LYT808 sensor mode (7 or 21)")
    p.add_argument("--out", type=Path, required=True, help="local staging fw directory")
    a = p.parse_args()
    front = a.imx615.read_bytes()
    rear = rear_table(a.lyt808.read_bytes(), mode_idx=a.lyt808_mode)
    files = {"imx615.tab": front, "lyt808.tab": rear, FRONT: descriptor(front, 2), BACK: descriptor(rear, 1)}
    a.out.mkdir(parents=True, exist_ok=True)
    for name, data in files.items():
        dst = a.out / name
        if dst.exists() and dst.read_bytes() != data:
            p.error(f"refusing to replace different file {dst}")
    for name, data in files.items():
        (a.out / name).write_bytes(data)
        print(name, len(data), hashlib.sha256(data).hexdigest())


if __name__ == "__main__":
    main()
