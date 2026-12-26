"""Host regression for camera-wave55-pool-diag.patch (real patched source fragments).

Verifies:
1. All tools/waffle/userland/*.patch apply cleanly in lexical order on the userland base.
2. Periodic pool-diag cadence (calls 1..4 and every 64th call) survives tight 50 Hz retry loops.
3. Safe FourCC formatting handles printable, zero, and non-printable bytes without UB.
4. Thread-safe stream diagnostic snapshot records sensor, format_index, color_space,
   and per-output FourCC/dims/enabled/has_pool without mutating capture state.
"""
from pathlib import Path
import glob, os, re, shutil, subprocess, sys, tempfile


def extract_fn(source: str, sig_pat: str) -> str:
    m = re.search(sig_pat, source)
    assert m, f"missing function matching {sig_pat}"
    e, d = m.end(), 1
    while d:
        d += (source[e] == "{") - (source[e] == "}")
        e += 1
    return source[m.start():e]


def apply_all_patches(userland_base: Path, patch_dir: Path, dst: Path) -> None:
    shutil.copytree(userland_base / "userland", dst / "userland")
    subprocess.run(["git", "init", "-q"], cwd=dst, check=True)
    subprocess.run(["git", "add", "."], cwd=dst, check=True)
    subprocess.run(
        ["git", "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "base"],
        cwd=dst, check=True,
    )
    for p in sorted(glob.glob(str(patch_dir / "*.patch"))):
        r = subprocess.run(["git", "apply", p], cwd=dst, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"git apply failed for {os.path.basename(p)}: {r.stderr}")


def main(userland_base_arg: str, patch_dir_arg: str | None = None) -> None:
    repo = Path(__file__).resolve().parents[3]
    patch_dir = Path(patch_dir_arg) if patch_dir_arg else (repo / "tools" / "waffle" / "userland")
    userland_base = Path(userland_base_arg)

    with tempfile.TemporaryDirectory(prefix="waffle-pool-diag-") as tmp:
        dst = Path(tmp) / "ul"
        apply_all_patches(userland_base, patch_dir, dst)

        im = (dst / "userland" / "src" / "inject" / "inject_media.c").read_text("utf8")
        cd = (dst / "userland" / "src" / "services" / "camera_device.c").read_text("utf8")

        fn_cadence = extract_fn(im, r"static bool\s+should_log_pool_diag\([^;]*?\)\s*\{")
        fn_fourcc = extract_fn(im, r"static void\s+format_fourcc_safe\([^;]*?\)\s*\{")

        m_struct = re.search(r"struct annibale_camera_diag_state\s*\{.*?\n\};", cd, re.S)
        assert m_struct, "missing struct annibale_camera_diag_state"
        fn_record = extract_fn(cd, r"static void\s+camera_diag_record_locked\([^;]*?\)\s*\{")
        fn_snap = extract_fn(cd, r"void\s+annibale_camera_diag_snapshot\([^;]*?\)\s*\{")

        # Verify all 4 call sites in camera_device.c invoke camera_diag_record_locked(s)
        calls = cd.count("camera_diag_record_locked(s);")
        assert calls >= 4, f"expected >=4 camera_diag_record_locked(s) calls, got {calls}"

        # Verify inject_media.c uses should_log_pool_diag and log_node_outputs_diag
        assert "should_log_pool_diag(cnt)" in im, "missing should_log_pool_diag(cnt)"
        assert "log_node_outputs_diag(self, cnt)" in im, "missing log_node_outputs_diag(self, cnt)"

        code = FIXTURE.replace("DIAG_STRUCT\n", m_struct.group() + "\n")
        code = code.replace("DIAG_RECORD\n", fn_record + "\n")
        code = code.replace("DIAG_SNAP\n", fn_snap + "\n")
        code = code.replace("DIAG_CADENCE\n", fn_cadence + "\n")
        code = code.replace("DIAG_FOURCC\n", fn_fourcc + "\n")

        c_path = Path(tmp) / "fixture.c"
        exe_path = Path(tmp) / "fixture.exe"
        c_path.write_text(code, encoding="utf8")
        cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cc"
        subprocess.run(
            [cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2", str(c_path), "-pthread", "-o", str(exe_path)],
            check=True,
        )
        subprocess.run([str(exe_path)], check=True)
        print("PASS: camera-wave55-pool-diag (patch apply + cadence + fourcc + snapshot)")


FIXTURE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#define OUTPUTS 6
#define CFSTR(s) (s)
#define kCVPixelBufferWidthKey "PBW"
#define kCVPixelBufferHeightKey "PBH"

typedef struct mock_dict {
    uint32_t pf;
    uint32_t w, h;
    bool has_pool;
    uint32_t pool_w, pool_h;
} *CFDictionaryRef;

struct output {
    CFDictionaryRef config;
    bool enabled;
};
struct profile { uint32_t sensor; };
struct stream {
    struct profile profile;
    int format_index;
    int color_space;
    struct output out[OUTPUTS];
};

static CFDictionaryRef output_pool_attrs(CFDictionaryRef cfg) {
    return (cfg != NULL && cfg->has_pool) ? cfg : NULL;
}
static uint32_t output_pixel_format(CFDictionaryRef cfg) {
    return cfg != NULL ? cfg->pf : 0u;
}
static uint32_t config_number(CFDictionaryRef cfg, const char *key) {
    if (cfg == NULL) return 0u;
    if (strcmp(key, "PBW") == 0) return cfg->pool_w;
    if (strcmp(key, "PBH") == 0) return cfg->pool_h;
    if (strcmp(key, "Width") == 0) return cfg->w;
    if (strcmp(key, "Height") == 0) return cfg->h;
    return 0u;
}

DIAG_STRUCT
static pthread_mutex_t camera_diag_lock = PTHREAD_MUTEX_INITIALIZER;
static struct annibale_camera_diag_state camera_diag_state = { 0u, -1, 0, {0}, {0}, {0}, {0}, {0} };
DIAG_RECORD
DIAG_SNAP
DIAG_CADENCE
DIAG_FOURCC

int main(void) {
    /* 1. Cadence: 1..4 logged, 5..63 skipped, 64/128/192 logged */
    for (unsigned i = 1; i <= 200; i++) {
        bool want = (i <= 4u) || ((i % 64u) == 0u);
        assert(should_log_pool_diag(i) == want);
    }

    /* 2. FourCC formatting */
    char buf[5];
    format_fourcc_safe(0u, buf);
    assert(strcmp(buf, "none") == 0);
    format_fourcc_safe(0x34323066u, buf); /* '420f' */
    assert(strcmp(buf, "420f") == 0);
    format_fourcc_safe(0x26786632u, buf); /* '&xf2' */
    assert(strcmp(buf, "&xf2") == 0);
    format_fourcc_safe(0x017f4142u, buf); /* non-printable + 'AB' */
    assert(strcmp(buf, "??AB") == 0);

    /* 3. Snapshot record & read */
    struct mock_dict d0 = { 0x78343230u, 1920, 1080, true, 3840, 2160 };
    struct mock_dict d1 = { 0x34323076u, 1280, 720, false, 0, 0 };
    struct stream st;
    memset(&st, 0, sizeof(st));
    st.profile.sensor = 1;
    st.format_index = 10;
    st.color_space = 2;
    st.out[0].config = &d0;
    st.out[0].enabled = true;
    st.out[1].config = &d1;
    st.out[1].enabled = false;
    camera_diag_record_locked(&st);

    uint32_t sensor = 0, pf[5] = {0}, w[5] = {0}, h[5] = {0};
    uint8_t en[5] = {0}, pool[5] = {0};
    int fmt = -1, cs = -1;
    annibale_camera_diag_snapshot(&sensor, &fmt, &cs, pf, w, h, en, pool);
    assert(sensor == 1u);
    assert(fmt == 10);
    assert(cs == 2);
    assert(pf[0] == 0x78343230u && w[0] == 3840u && h[0] == 2160u && en[0] == 1u && pool[0] == 1u);
    assert(pf[1] == 0x34323076u && w[1] == 1280u && h[1] == 720u && en[1] == 0u && pool[1] == 0u);
    assert(pf[2] == 0u && w[2] == 0u && h[2] == 0u && en[2] == 0u && pool[2] == 0u);

    /* NULL stream must not crash or clobber */
    camera_diag_record_locked(NULL);
    annibale_camera_diag_snapshot(&sensor, &fmt, &cs, NULL, NULL, NULL, NULL, NULL);
    assert(sensor == 1u && fmt == 10 && cs == 2);
    return 0;
}
'''


if __name__ == "__main__":
    base = sys.argv[1] if len(sys.argv) > 1 else r"D:\IOS-OnePlus12\ref\hackios-xnu-userland-air"
    pdir = sys.argv[2] if len(sys.argv) > 2 else None
    main(base, pdir)
