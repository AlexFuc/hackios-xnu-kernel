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


def rear_table(raw):
    module = V502(raw)
    require(module.name() == "lyt808", "expected LYT808 module")
    require(words(module.driver, 44, 6) == (0x34, 2, 2, 0x16, 0x9186, 0xffff), "LYT808 identity")
    info = module.array(module.driver, 304, 16)
    require(len(info) == 1, "unexpected mode bank count")
    mode = module.array(info[0], 8, 392)[7]
    st = module.array(mode, 32, 76)
    require(len(st) == 1 and module.array(st[0], 0, 4) == [bytes(4)], "expected VC0 only")
    require(words(st[0], 0, 9)[2:] == (43, 32, 24, 1984, 1488, 10, 1), "mode 7 VC geometry")
    w = words(mode, 0, 32)
    require((w[12], w[13], w[16], w[25], w[28], w[29]) == (14976, 2380, 205710000, 3, 63, 1),
            "mode 7 timing or C-PHY")
    require(struct.unpack_from("<d", mode, 76)[0] == 24, "LYT808 frame rate")
    power = module.power(104)
    regs = (module.init(), module.settings(mode, 128),
            module.settings(module.driver, 456), module.settings(module.driver, 464))
    dimensions = {r: value for r, value, _, _ in regs[1]}
    require(tuple(dimensions[x] * 256 + dimensions[x+1] for x in (0x034c, 0x034e)) == (1984, 1488),
            "sensor output must match DMA geometry")
    require(regs[2:] == ([(256, 1, 1, 0)], [(256, 0, 1, 0)]), "stream control")
    require(len(power) <= 16 and 0 < len(regs[0]) <= 1024 and 0 < len(regs[1]) <= 512, "program size")
    body = b"".join(POWER.pack(*row) for row in power)
    body += b"".join(REGISTER.pack(*row) for table in regs for row in table)
    return HEADER.pack(b"WCAMTAB1", HEADER.size + len(body), 0x1a, 0x16, 0x9186, 7, 1984, 1488,
                       3, 43, 24000, 14976, 2380, 205710000, len(power), *map(len, regs),
                       hashlib.sha256(raw).digest()) + body


def descriptor(tab, sensor):
    magic, size, slave, reg, chip, mode, width, height, lanes, dt, fps, line, frame, pixel, *rest = HEADER.unpack_from(tab)
    require(sensor in (1, 2) and size == len(tab) and magic == b"WCAMTAB1" and dt == 43, "WCAMTAB1 header")
    require(HEADER.size + sum(rest[:-1]) * 12 == size and rest[-1] != bytes(32), "program length or origin")
    if sensor == 2:
        expected = (16, 22, 0x615, 1, 3280, 2464, 4, 30000, 3768, 2512, 286520000)
        n, abi_mode, bayer, settle = 6440, 4, 0, 28  # ColorOS: RGGB with no odd-pixel mode crop
    else:
        expected = (26, 22, 0x9186, 7, 1984, 1488, 3, 24000, 14976, 2380, 205710000)
        n, abi_mode, bayer, settle = 16136, 24, 0, 63
    require((slave, reg, chip, mode, width, height, lanes, fps, line, frame, pixel) == expected, "unverified sensor mode")
    stride = (width * 5 // 4 + 15) & ~15
    require(stride * height <= 12 * 1024 * 1024, "DMA exceeds slot")
    return ABI.pack(b"RWCTAB03", n, sensor, abi_mode, width, height, stride, bayer,
                    0x3210, lanes, settle, 0, dt, pixel, line, frame, fps, *([0] * 6), rest[-1]).ljust(n, b"\0")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--imx615", type=Path, required=True, help="existing IMX615 WCAMTAB1 table")
    p.add_argument("--lyt808", type=Path, required=True, help="Sunny LYT808 original module")
    p.add_argument("--out", type=Path, required=True, help="local staging fw directory")
    a = p.parse_args()
    front = a.imx615.read_bytes()
    rear = rear_table(a.lyt808.read_bytes())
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
