#!/usr/bin/env python3
"""Make fw/imx615.tab, the OnePlus 12 front camera's register table, out of the phone's own sensor module.

usage: imx615_tab.py MODULE.bin OUT.tab [--mode N]     (imx615_tab.py MODULE.bin - lists the modes only)

MODULE.bin is /odm/lib64/camera/com.qti.sensormodule.qtech_imx615.bin (or its _Fab2 twin) from the
phone: the vendor's, so it and what this makes of it stay out of the repository. The kernel reads the
table from the helper RAM disk's fw/ (annibale_image_file) at boot-arg waffle_cam=4 and up
(bsd/dev/annibale/annibale_waffle_camera.c).

The module is a "Parameter Parser V5.0.2" file (the container camsensor_v5.Module reads). Its
SensorDriverData (680 bytes) differs from V5.2.1's; the offsets below were read off this phone's
IMX615 module, an array being (count, symbol) and an optional (present, symbol):
  name @12; identity @44 (slave 8-bit, addr type, data type, id register, id, mask, i2c mode);
  power up @104 and down @112 (12 bytes: type, value, delay ms); resolution info @304 (16 bytes:
  optional version, modes @8, a mode 392 bytes); stream on @456, off @464, group hold on @472, off @480;
  initialisation @520 (12 bytes: sensor version, settings @4).
  A mode: streams @32 (76 bytes: virtual channels @0, then data type, x, y, width, height, bits, type
  as words 2..8), line length (pixel clocks) word 12, frame length (lines) word 13, output pixel
  clock word 16, frame rate a double @76, lanes word 25, settings @128.
  A register setting (40 bytes): optional slave @0, address @8, data @12, address bytes @20,
  data bytes @24, operation @28 (0 write), optional delay @32.

OUT.tab, little-endian: "WCAMTAB1", 18 words { bytes, slave (7-bit), id register, id, mode, width,
height, lanes, data type, frames a second x 1000, line length, frame length, output pixel clock,
power-up count, init count, mode count, stream-on count, stream-off count }, the module's SHA-256,
then the power-up entries { type, value, delay ms } and the registers (init, mode, stream on, stream
off), each { address u16, data u16, data bytes u8, 3 zero bytes, delay u32 }.
"""

import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
from camsensor_v5 import Module, require  # noqa: E402

DRIVER_BYTES = 680
MODE_BYTES = 392
HEADER = struct.Struct('<8s18I32s')
POWER = struct.Struct('<3I')
REGISTER = struct.Struct('<HHB3xI')
DEFAULT_MODE = 1        # 3280x2464 at 30 frames a second, 2x2 binned


def words(raw, offset, count):
    return Module.words(raw, offset, count)


class V502:
    def __init__(self, data):
        self.m = Module(data)
        require(self.m.parser.startswith('Parameter Parser V5.0.2'), 'not a V5.0.2 module')
        require('sensorDriverData' in self.m.named, 'missing sensorDriverData')
        ref, size = self.m.named['sensorDriverData']
        require(size == DRIVER_BYTES, 'unexpected V5.0.2 SensorDriverData size')
        self.driver = data[self.m.pool + ref:self.m.pool + ref + size]

    def array(self, raw, offset, stride):
        count, sid = words(raw, offset, 2)
        values = self.m.value(sid, count * stride)
        return [values[i * stride:(i + 1) * stride] for i in range(count)]

    def optional(self, raw, offset):
        present, sid = words(raw, offset, 2)
        require(present in (0, 1), 'optional presence flag')
        payload = self.m.value(sid)
        return payload if present else None

    def settings(self, raw, offset):
        result = []
        for s in self.array(raw, offset, 40):
            w = words(s, 0, 10)
            require(self.optional(s, 0) is None, 'register setting names its own slave')
            count, sid = w[3], w[4]
            require(count == 1, 'register setting with more than one value')
            value = words(self.m.value(sid, 4), 0, 1)[0]
            require(w[5] == 2 and w[6] in (1, 2) and w[7] == 0, 'register setting other than a 16-bit-address write')
            require(w[2] < 0x10000 and value < (1 << (8 * w[6])), 'register address or value too wide')
            delay = self.optional(s, 32)
            delay = 0 if delay is None else words(delay, 0, 1)[0]
            result.append((w[2], value, w[6], delay))
        return result

    def name(self):
        length, sid = words(self.driver, 12, 2)
        raw = self.m.value(sid, length)
        require(raw.endswith(b'\0'), 'sensor name')
        return raw[:-1].decode('ascii')

    def identity(self):
        slave, atype, dtype, idreg, ident, mask, _ = words(self.driver, 44, 7)
        require(atype == 2 and dtype == 2 and mask == 0xffffffff, 'identity read other than 16-bit')
        return slave >> 1, idreg, ident

    def power(self, offset):
        return [words(p, 0, 3) for p in self.array(self.driver, offset, 12)]

    def modes(self):
        info = self.array(self.driver, 304, 16)
        require(len(info) == 1, 'more than one resolution info')
        result = []
        for raw in self.array(info[0], 8, MODE_BYTES):
            w = words(raw, 0, MODE_BYTES // 4)
            streams = self.array(raw, 32, 76)
            require(len(streams) == 1, 'mode with more than one stream')
            s = words(streams[0], 0, 19)
            fps = struct.unpack_from('<d', raw, 76)[0]
            require(0 < fps < 1000 and 1 <= w[25] <= 4, 'mode rate or lanes')
            result.append({
                'data_type': s[2], 'x': s[3], 'y': s[4], 'width': s[5], 'height': s[6], 'bits': s[7],
                'line_length': w[12], 'frame_length': w[13], 'output_pixel_clock': w[16],
                'binning': (w[17], w[18]), 'fps': fps, 'lanes': w[25],
                'settings': self.settings(raw, 128),
            })
        return result

    def init(self):
        sets = self.array(self.driver, 520, 12)
        chosen = [s for s in sets if words(s, 0, 1)[0] == 0]
        require(len(chosen) == 1, 'no single initialisation for sensor version 0')
        return self.settings(chosen[0], 4)


def main():
    args = sys.argv[1:]
    mode = DEFAULT_MODE
    if '--mode' in args:
        at = args.index('--mode')
        mode = int(args[at + 1])
        del args[at:at + 2]
    if len(args) != 2:
        sys.exit(__doc__.split('\n\n')[1])
    data = open(args[0], 'rb').read()
    module = V502(data)
    modes = module.modes()
    slave, idreg, ident = module.identity()
    print(f'{module.name()}: slave {slave:#04x}, id {ident:#06x} at {idreg:#06x}, {len(module.init())} init registers')
    for i, m in enumerate(modes):
        print(f"  mode {i}: {m['width']}x{m['height']} at {m['fps']:.2f}, {m['lanes']} lanes, data type "
              f"{m['data_type']:#x}, bin {m['binning'][0]}x{m['binning'][1]}, {len(m['settings'])} registers")
    if args[1] == '-':
        return
    require(0 <= mode < len(modes), 'no such mode')
    m = modes[mode]
    pwrup = module.power(104)
    init = module.init()
    on = module.settings(module.driver, 456)
    off = module.settings(module.driver, 464)
    body = b''.join(POWER.pack(*p) for p in pwrup)
    for table in (init, m['settings'], on, off):
        body += b''.join(REGISTER.pack(a, v, n, d) for a, v, n, d in table)
    header = HEADER.pack(b'WCAMTAB1', HEADER.size + len(body), slave, idreg, ident, mode, m['width'],
                         m['height'], m['lanes'], m['data_type'], round(m['fps'] * 1000), m['line_length'],
                         m['frame_length'], m['output_pixel_clock'], len(pwrup), len(init),
                         len(m['settings']), len(on), len(off), hashlib.sha256(data).digest())
    with open(args[1], 'wb') as out:
        out.write(header + body)
    print(f'{args[1]}: mode {mode}, {HEADER.size + len(body)} bytes')


if __name__ == '__main__':
    try:
        main()
    except ValueError as error:
        sys.exit(f'imx615_tab.py: {error}')
