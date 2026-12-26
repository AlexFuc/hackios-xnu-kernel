"""Offline ordinary not-ready block-buffer completion metadata.

The fixture includes only the production immediate-completion preamble.
No backing block device, mounting, partition operation or user file is used.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

SRC=Path(__file__).resolve().parents[2]/"xnu/files/bsd/dev/annibale/annibale_ufs_rw.inc"
MODEL=r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
struct fixture_buf { uint32_t count,resid,done; int error; };
typedef struct fixture_buf *buf_t;
static bool ufs_ready=false;
static uint32_t ufs_parts=1;
static unsigned buf_device(buf_t b) { (void)b; return 0; }
static unsigned minor(unsigned dev) { return dev; }
static uint32_t buf_count(buf_t b) { return b->count; }
static void buf_seterror(buf_t b,int e) { b->error=e; }
#define buf_setresid(b,n) ((b)->resid=(n))
static void buf_biodone(buf_t b) {
    assert(!b->done && b->error==ENXIO);
    assert(b->resid==b->count);
    b->done++;
}
"""
CASES=r"""
int main(void) {
    struct fixture_buf a={.count=4096,.resid=0};
    struct fixture_buf b={.count=16384,.resid=1};
    struct fixture_buf c={.count=0,.resid=0};
    ufs_strategy(&a); assert(a.done==1);
    ufs_strategy(&b); assert(b.done==1);
    ufs_strategy(&c); assert(c.done==1);
    return 0;
}
"""

class NotReadyCompletion(unittest.TestCase):
    def test_actual_ordinary_not_ready_preamble(self):
        s=SRC.read_text(encoding="utf-8")
        start=s.index("static void\nufs_strategy(")
        guard=s.index("if (!ufs_ready || part >= ufs_parts)",start)
        end=s.index("\n\t}",guard)+len("\n\t}")
        body=s[start:end]+"\n}\n"
        with tempfile.TemporaryDirectory() as tmp:
            out=Path(tmp)/"block-not-ready"
            subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror",
                            "-Wno-unused-variable","-Wno-unused-function",
                            "-fsanitize=address,undefined","-fno-pie","-no-pie",
                            "-x","c","-","-o",str(out)],
                           input=MODEL+body+CASES,text=True,check=True)
            p=subprocess.run([str(out)],capture_output=True,text=True)
            self.assertEqual(p.returncode,0,p.stderr)

if __name__ == "__main__":
    unittest.main(verbosity=2)
