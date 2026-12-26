"""Host-only bookkeeping tests for the ordinary read-only virtual block strategy.
No device, filesystem bytes, DMA, actual I/O or startup code is used.
"""
from pathlib import Path
import subprocess
import tempfile

p = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale/annibale_virtio_blk.c"
text = p.read_text()
a = text.index("static void\nblk_dev_strategy(")
b = text.index("static int\nblk_dev_ioctl(", a)
strategy = text[a:b]
code = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <assert.h>
#include <errno.h>
#define B_READ 1
#define VIRTIO_BLK_SECTOR 512u
#define BLK_MAX_XFER 1024u
struct blk_device { uint64_t capacity; };
static struct blk_device blk_dev={4};
static bool blk_ready;
struct buf { int flags; uint64_t blkno; uint32_t count,resid; int error,completions; uint8_t scratch[2048]; };
typedef struct buf *buf_t;
static unsigned reads;
static int transport_error;
static void buf_seterror(buf_t bp,int e){bp->error=e;}
static void buf_setresid(buf_t bp,uint32_t r){bp->resid=r;}
static void buf_biodone(buf_t bp){++bp->completions;}
static int buf_flags(buf_t bp){return bp->flags;}
static uint64_t buf_blkno(buf_t bp){return bp->blkno;}
static uint32_t buf_count(buf_t bp){return bp->count;}
static void *buf_dataptr(buf_t bp){return bp->scratch;}
static int blk_read(struct blk_device*d,uint64_t off,void*dst,size_t len){
    (void)d;(void)off;(void)dst;(void)len;++reads;return transport_error;
}
""" + strategy + r"""
static int failed;
static void test(const char *label,bool ready,int flags,uint64_t block,uint32_t count,int xerr,int err,uint32_t resid,unsigned want_reads){
    struct buf b={.flags=flags,.blkno=block,.count=count,.resid=0};
    blk_ready=ready; reads=0; transport_error=xerr;
    blk_dev_strategy(&b);
    bool ok=b.error==err && b.resid==resid && b.completions==1 && reads==want_reads;
    printf("%s: %s error=%d resid=%u completed=%d mocked reads=%u\n",label,ok?"PASS":"FAIL",b.error,b.resid,b.completions,reads);
    failed+=!ok;
}
int main(void){
    test("not ready",false,B_READ,0,512,0,ENXIO,512,0);
    test("read-only rejection",true,0,0,512,0,EROFS,512,0);
    test("normal read",true,B_READ,0,512,0,0,0,1);
    test("normal EOF",true,B_READ,4,512,0,0,512,0);
    test("trim at EOF",true,B_READ,3,1024,0,0,512,1);
    test("normal chunked read",true,B_READ,0,2048,0,0,0,2);
    test("read completion EIO",true,B_READ,0,512,EIO,EIO,512,1);
    return failed?1:0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe=Path(tmp)/"virtio-blk"
    subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror","-fsanitize=address,undefined",
                    "-fno-pie","-no-pie","-x","c","-","-o",str(exe)],
                    input=code,text=True,check=True)
    subprocess.run([str(exe)],check=True)
