"""Exercise the compiled ISP exposure calculation at the driver's hardware limits."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def check_exposure(source):
    text = source.read_text(encoding="utf-8")
    start = text.index("bool\nisp_ae(")
    function = text[start:text.index("\n}", start) + 2]
    program = '''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define WHITE 1023
#define ANNIBALE_CAMERA_EXPOSURE 3
#define ISP_AE_READBACK_FRAMES 4
struct isp {
    float digital, bias, drc;
    uint32_t max_frame_lines, ae_wait, asked_lines, asked_gain, asked_frame_lines;
};
struct annibale_camera_frame {
    uint32_t exposure_lines, line_ns, gain, gain_unity, gain_max;
    uint32_t frame_lines_min, frame_lines_max, margin, black;
};
struct isp_stats { double key, bright; };
struct annibale_camera_command { uint32_t command, a, b, c; };
static void tone(struct isp *isp, float drc) { isp->drc = drc; }
static bool isp_ae_pending(const struct isp *isp, const struct annibale_camera_frame *f) {
    (void)isp;
    (void)f;
    return false;
}
''' + function + '''
int main(void) {
    struct annibale_camera_frame f = {
        .exposure_lines = 2362, .line_ns = 17507, .gain = 256, .gain_unity = 256,
        .gain_max = 256, .frame_lines_min = 2380, .frame_lines_max = 2380, .margin = 18, .black = 64
    };
    struct isp isp = { .digital = 1, .bias = 1, .drc = 1, .max_frame_lines = 9999 };
    struct isp_stats s = { .key = 15, .bright = 70 };
    struct annibale_camera_command c;
    assert(isp_ae(&isp, &f, &s, &c));
    assert(c.a == 2362 && c.b == 256 && c.c == 2380);
    assert(isp.digital > 1 && isp.digital <= 4);

    /* An application can lower the frame limit, but cannot raise the hardware limit. */
    f.gain_max = 4 * 256;
    f.gain = 4 * 256;
    f.frame_lines_max = 3000;
    isp.digital = 1;
    assert(isp_ae(&isp, &f, &s, &c));
    assert(c.a == 2982 && c.b == 4 * 256 && c.c == 3000);
    isp.max_frame_lines = 2500;
    isp.digital = 1;
    assert(isp_ae(&isp, &f, &s, &c));
    assert(c.a == 2482 && c.b == 4 * 256 && c.c == 2500);

    /* Sensors that support the regular gain curve keep the short-frame fast path. */
    f.gain_max = 64 * 256;
    f.gain = 256;
    isp.digital = 1;
    assert(isp_ae(&isp, &f, &s, &c));
    assert(c.a == 2362 && c.b > 256 && c.b < 16 * 256 && c.c == 0 && isp.digital == 1);
    return 0;
}
'''
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        test = folder / "test.c"
        binary = folder / ("test.exe" if os.name == "nt" else "test")
        test.write_text(program, encoding="utf-8")
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                        str(test), "-lm", "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    check_exposure(Path(sys.argv[1]))
    print("Camera AE respected the hardware gain and frame limits")
