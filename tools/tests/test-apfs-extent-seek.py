#!/usr/bin/env python3
"""Exercise actual ordinary/fext lookup and read planning against synthetic APFS nodes.

No mount, disk image or device is opened. Only block retrieval and object-map/
hashed-node verification are stubbed; ordinary tree child OIDs resolve to block
addresses through a synthetic object map. Record decoding, B-tree descent,
cursor walking, extent selection, byte reads and run planning are
the implementation from apfs_lib.c.
"""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
APFS = ROOT / "xnu/files/bsd/miscfs/apfs"
SRC = (APFS / "apfs_lib.c").read_text(encoding="utf8")


def body(signature):
    start = SRC.index(signature)
    return SRC[start:SRC.index("\n}\n", start) + 3] + "\n"


def struct(name):
    start = SRC.index("struct " + name + " {")
    return SRC[start:SRC.index("\n};", start) + 3] + "\n"


PREFIX = r"""
#include "apfs_lib.h"
#include <assert.h>
#include <inttypes.h>
#include <pthread.h>

#define BS 4096u
#define FANOUT 48u
#define DATA_BASE 1000000ULL
#define OID_BASE 0x100000000ULL
#define NFRAG 400000u

struct entry {
    uint64_t id, off, len, phys;
    uint8_t type;
    uint16_t bad_key_len, bad_val_len;
};
struct child {
    struct entry first;
    uint64_t addr;
};
struct fixture {
    uint8_t *blocks, *checked;
    size_t capacity, used;
    uint64_t probes, omap_calls;
    bool fext;
    uint8_t data[BS];
    struct apfs_nx nx;
    struct apfs_vol vol;
};
static uint8_t pattern(uint64_t addr, size_t i) {
    return (uint8_t)(addr * 11u + i * 17u);
}
static int nx_block(struct apfs_nx *nx, uint64_t addr, const uint8_t **out, bool verify) {
    struct fixture *f = nx->dev.ctx;
    ++f->probes;
    if (!addr || addr >= nx->block_count) return EIO;
    if (addr >= DATA_BASE && !verify) {
        for (size_t i=0; i<BS; ++i) f->data[i] = pattern(addr, i);
        *out=f->data;
        return 0;
    }
    if (addr > f->used) return EIO;
    *out = f->blocks + addr * BS;
    if (verify && !f->checked[addr]) {
        if (!apfs_checksum_ok(*out, BS)) return EIO;
        f->checked[addr]=1;
    }
    return 0;
}
/* Ordinary child OIDs are intentionally not block addresses. The synthetic
 * map checks the selected checkpoint; actual hash verification is not emulated. */
static int node_hash_check(struct apfs_nx *nx, uint64_t addr, const uint8_t *b,
                           const uint8_t *hash, size_t n) {
    (void)nx; (void)addr; (void)b; (void)hash; (void)n;
    return EIO;
}
static int omap_find(struct apfs_omap *omap, uint64_t oid, apfs_xid_t xid, uint64_t *addr) {
    struct fixture *f=omap->tree.nx->dev.ctx;
    ++f->omap_calls;
    if (xid!=2 || oid<=OID_BASE || oid-OID_BASE>f->used) return EIO;
    *addr=oid-OID_BASE;
    return 0;
}
static void set16(uint8_t *p,uint16_t v){memcpy(p,&v,sizeof(v));}
static void set32(uint8_t *p,uint32_t v){memcpy(p,&v,sizeof(v));}
static void set64(uint8_t *p,uint64_t v){memcpy(p,&v,sizeof(v));}
static void stamp(uint8_t *b){set64(b,apfs_fletcher64(b+8,BS-8));}

static void setup(struct fixture *f,size_t n){
    size_t cap=4*n/FANOUT+64;
    assert(cap < DATA_BASE);
    if(f->capacity<cap) {
        free(f->blocks);free(f->checked);
        f->blocks=calloc(cap,BS);f->checked=calloc(cap,1);
        assert(f->blocks&&f->checked);
        f->capacity=cap;
    } else {
        memset(f->checked,0,f->capacity);
    }
    f->used=0; f->probes=0; f->omap_calls=0;
    memset(&f->nx,0,sizeof(f->nx));memset(&f->vol,0,sizeof(f->vol));
    f->nx.block_size=BS;f->nx.block_count=DATA_BASE+NFRAG*4;
    f->nx.dev.ctx=f;f->nx.xid=1;f->nx.view_xid=2;f->nx.omap.tree.nx=&f->nx;
    f->vol.nx=&f->nx;
    f->vol.tree.nx=&f->nx;f->vol.fext.nx=&f->nx;
}
static uint64_t emit(struct fixture *f,const struct entry *leaves,const struct child *kids,
                     unsigned n,unsigned level,bool root) {
    uint64_t addr=++f->used;
    assert(addr<f->capacity && n<=FANOUT);
    uint8_t *b=f->blocks+addr*BS;memset(b,0,BS);
    set32(b+24,root?APFS_OBJECT_TYPE_BTREE:APFS_OBJECT_TYPE_BTREE_NODE);
    set16(b+32,(uint16_t)((!level?APFS_BTNODE_LEAF:0)|(root?APFS_BTNODE_ROOT:0)));
    set16(b+34,(uint16_t)level);set32(b+36,n);set16(b+42,(uint16_t)(n*8u));
    size_t keybase=56+n*8u,keyused=0,valend=BS-(root?sizeof(struct apfs_btree_info):0),valused=0;
    for(unsigned i=0;i<n;++i) {
        const struct entry *e=level?&kids[i].first:&leaves[i];
        uint8_t *toc=b+56+i*8u;
        uint16_t kl=f->fext || e->type==APFS_TYPE_FILE_EXTENT?16:e->type==APFS_TYPE_DIR_REC?12:8;
        uint16_t vl=level?8:(f->fext?16:24);
        if (!level && e->bad_key_len) kl=e->bad_key_len;
        if (!level && e->bad_val_len) vl=e->bad_val_len;
        assert(kl>=8 && kl<=16 && vl>=8 && vl<=24 && keybase+keyused+kl+valused+vl<=valend);
        valused+=vl;
        set16(toc,(uint16_t)keyused);set16(toc+2,kl);set16(toc+4,(uint16_t)valused);set16(toc+6,vl);
        uint8_t *key=b+keybase+keyused;
        set64(key,f->fext?e->id:e->id|((uint64_t)e->type<<APFS_OBJ_TYPE_SHIFT));
        if (kl==16) set64(key+8,e->off);
        else if (kl==12) set32(key+8,(uint32_t)e->off);
        keyused+=kl;
        uint8_t *v=b+valend-valused;
        if (level) set64(v,kids[i].addr+(f->fext?0:OID_BASE));
        else {set64(v,e->len);if(vl>=16)set64(v+8,e->phys);}
    }
    stamp(b);return addr;
}
static void build(struct fixture *f,const struct entry *e,size_t n,bool fext) {
    setup(f,n);f->fext=fext;f->vol.has_fext=fext;
    size_t count=(n+FANOUT-1)/FANOUT;if(!count)count=1;
    struct child *level=calloc(count,sizeof(*level));
    assert(level);
    for(size_t i=0;i<count;++i) {
        size_t at=i*FANOUT, k=n-at<FANOUT?n-at:FANOUT;
        if(k)level[i].first=e[at];
        level[i].addr=emit(f,e+at,NULL,(unsigned)k,0,count==1);
    }
    for(unsigned depth=1;count>1;++depth) {
        size_t total=(count+FANOUT-1)/FANOUT;
        struct child *next=calloc(total,sizeof(*next));assert(next);
        for(size_t i=0;i<total;++i) {
            size_t at=i*FANOUT,k=count-at<FANOUT?count-at:FANOUT;
            next[i].first=level[at].first;
            next[i].addr=emit(f,NULL,level+at,(unsigned)k,depth,total==1);
        }
        free(level);level=next;count=total;
    }
    struct apfs_btree *t=fext?&f->vol.fext:&f->vol.tree;
    t->root=level[0].addr;t->root_oid=t->root;
    if(!fext)t->omap=&f->nx.omap;
    free(level);
}
static struct entry ex(uint64_t id,uint64_t off,uint64_t len,uint64_t phys){
    return (struct entry){.id=id,.off=off,.len=len,.phys=phys,.type=APFS_TYPE_FILE_EXTENT};
}
static struct entry meta(uint64_t id,uint8_t type) {
    return (struct entry){.id=id,.type=type,.len=BS};
}
static void cleanup(struct fixture *f){free(f->blocks);free(f->checked);}
"""

# These are the actual format parsing and read operations, not a rewrite.
parser = "\n".join(
    body(sig) for sig in [
        "static inline uint16_t\nle16(",
        "static inline uint32_t\nle32(",
        "static inline uint64_t\nle64(",
        "uint64_t\napfs_fletcher64(",
        "bool\napfs_checksum_ok(",
        "static uint32_t\nobj_type(",
        "static inline uint64_t\njkey_id(",
        "static inline uint8_t\njkey_type(",
    ]
)
nodes = struct("node") + "\n".join(
    body(sig) for sig in [
        "static int\nnode_parse(",
        "static int\nnode_entry(",
        "static int\nnode_child(",
        # Define the existing address resolver first, as the functions below need it.
        "static int\ntree_node_addr(struct apfs_btree *tree, uint64_t oid, uint64_t *addr)\n{",
        "static int\nnode_at_h(",
        "static int\nnode_at(",
        "static int\nnode_child_addr(",
    ]
)
seeks = struct("seek_target") + "\n".join(
    body(sig) for sig in [
        "static int\nseek_cmp(",
        "static int\nseek_to(",
        "int\napfs_seek(",
        "int\napfs_cursor_next(",
    ]
)
extents = struct("ext_iter") + "\n".join(
    body(sig) for sig in [
        "static int\nfext_seek(",
        "static int\next_begin(",
        "static int\next_next(",
        "int\napfs_extent_at(",
        "int\napfs_read_stream(",
    ]
) + struct("apfs_run") + "\n#define APFS_MAX_RUNS 8\n" + body("static int\nstream_plan(")

# Keep a reference using the exact pre-Wave32 extent-start semantics; the
# parser, forward cursor, offset comparison within each record and planner are
# still the same implementation.
linear = r"""
static int ext_begin_linear(struct apfs_vol *vol,uint64_t id,uint64_t off,struct ext_iter *it) {
    it->id = id;
    it->fext = vol->has_fext;
    if (it->fext) return fext_seek(&vol->fext,id,off,&it->cur);
    return apfs_seek(&vol->tree,id,APFS_TYPE_FILE_EXTENT,&it->cur);
}
"""
for name, sig in [
    ("apfs_extent_at", "int\napfs_extent_at("),
    ("apfs_read_stream", "int\napfs_read_stream("),
    ("stream_plan", "static int\nstream_plan("),
]:
    linear += body(sig).replace(name + "(", name + "_linear(").replace("ext_begin(", "ext_begin_linear(")

CASES = r"""
static void compare(struct fixture *f,uint64_t id,uint64_t off) {
    struct apfs_extent a={0}, b={0};
    int old=apfs_extent_at_linear(&f->vol,id,off,&a);
    int new=apfs_extent_at(&f->vol,id,off,&b);
    assert(old==new);
    if(!old) assert(a.logical==b.logical && a.length==b.length && a.phys==b.phys);
}
static void compare_stream(struct fixture *f,uint64_t id,uint64_t size,uint64_t off,size_t len) {
    uint8_t *a=malloc(len),*b=malloc(len);
    assert(a&&b);memset(a,0x99,len);memset(b,0x99,len);
    size_t na,nb;
    int old=apfs_read_stream_linear(&f->vol,id,size,off,a,len,&na);
    int new=apfs_read_stream(&f->vol,id,size,off,b,len,&nb);
    assert(old==new&&na==nb);
    if(!old) assert(!memcmp(a,b,len));
    free(a);free(b);
}
static void compare_plan(struct fixture *f,uint64_t id,uint64_t off,uint64_t len,unsigned max) {
    struct apfs_run a[APFS_MAX_RUNS]={{0}},b[APFS_MAX_RUNS]={{0}};
    uint32_t na,nb;uint64_t ca,cb;
    int old=stream_plan_linear(&f->vol,id,off,len,a,max,&na,&ca);
    int new=stream_plan(&f->vol,id,off,len,b,max,&nb,&cb);
    assert(old==new&&na==nb&&ca==cb);
    for(unsigned i=0;i<na;++i)
        assert(a[i].at==b[i].at&&a[i].addr==b[i].addr&&a[i].len==b[i].len&&a[i].skew==b[i].skew);
}
static void sparse_and_fext(struct fixture *f,bool sealed) {
    enum{N=240};
    struct entry e[N+4];size_t n=0;
    e[n++]=ex(50,0,BS,DATA_BASE+1);
    if(!sealed)e[n++]=meta(100,APFS_TYPE_INODE);
    uint64_t off=2*BS;
    for(unsigned i=0;i<N;++i){
        uint64_t len=(1+i%3)*BS;
        e[n++]=ex(100,off,len,i%7?DATA_BASE+100+i*4:0);
        off+=len+(i%5==0?2*BS:0);
    }
    if(!sealed)e[n++]=meta(100,APFS_TYPE_FILE_EXTENT+1);
    e[n++]=ex(200,0,BS,DATA_BASE+2);
    build(f,e,n,sealed);
    for(size_t i=0;i<n;++i) if(e[i].id==100&&e[i].type==APFS_TYPE_FILE_EXTENT){
        compare(f,100,e[i].off-1);
        compare(f,100,e[i].off);
        compare(f,100,e[i].off+1);
        compare(f,100,e[i].off+e[i].len-1);
        compare(f,100,e[i].off+e[i].len);
        compare_stream(f,100,off,e[i].off-1,3*BS+31);
        compare_plan(f,100,e[i].off-1,12*BS,1);
        compare_plan(f,100,e[i].off,20*BS,8);
    }
    compare(f,100,0);compare(f,100,1);compare(f,100,off+BS);compare(f,99,off);compare(f,201,7);
    compare_stream(f,100,off,0,3*BS);
    compare_stream(f,100,off,off-1,BS);
    compare_stream(f,100,off,off+1,BS);
    /* The explicitly sparse first extent and the gap before it are zeros. */
    uint8_t data[3*BS];size_t got=0;
    assert(!apfs_read_stream(&f->vol,100,off,0,data,sizeof(data),&got)&&got==sizeof(data));
    for(size_t i=0;i<sizeof(data);++i)assert(data[i]==0);
    /* The next physically allocated range yields the expected bytes. */
    size_t rec=sealed?2:3;
    assert(e[rec].phys!=0);
    assert(!apfs_read_stream(&f->vol,100,off,e[rec].off+11,data,37,&got)&&got==37);
    for(size_t i=0;i<37;++i)assert(data[i]==pattern(e[rec].phys,i+11));
    if(!sealed)assert(f->omap_calls>0);else assert(f->omap_calls==0);
    printf("%s: leaf edges, holes, missing stream, EOF and planner match\n",sealed?"fext":"ordinary");
}

static void compare_large(struct fixture *f) {
    struct entry *e=calloc(NFRAG,sizeof(*e));assert(e);
    for(unsigned i=0;i<NFRAG;++i)e[i]=ex(100,(uint64_t)i*BS,BS,i%17?DATA_BASE+2*i:0);
    build(f,e,NFRAG,false);
    /* Do not time loading the checksum state for the first time. The fixture
       models a warm, in-memory tree; block probes are not flash reads. */
    uint64_t last=(NFRAG-1ULL)*BS+3;
    compare(f,100,last);
    for(unsigned i=0;i<16;++i)compare(f,100,((uint64_t)i*(NFRAG-1)/15)*BS);
    compare_plan(f,100,last-12*BS,12*BS+1,3);
    compare_stream(f,100,NFRAG*(uint64_t)BS,last-2*BS,3*BS);
    struct apfs_extent result;
    f->probes=0;
    uint64_t before=apfs_ticks();
    for(unsigned i=0;i<3;++i)assert(!apfs_extent_at_linear(&f->vol,100,last,&result));
    uint64_t old_ns=apfs_ticks()-before,old_count=f->probes/3;
    f->probes=0;before=apfs_ticks();
    for(unsigned i=0;i<5000;++i)assert(!apfs_extent_at(&f->vol,100,last,&result));
    uint64_t new_ns=apfs_ticks()-before,new_count=f->probes/5000;
    assert(old_count>300000&&new_count<32);
    printf("fragmented %u extents last lookup: probes %" PRIu64 " -> %" PRIu64
           "; mean in-memory duration %.2f us -> %.2f us (sanitized host only)\n",
           NFRAG,old_count,new_count,old_ns/3000.0,new_ns/5000000.0);
    free(e);
}
static void non_extent_seeks(struct fixture *f){
    struct entry e[96];struct apfs_cursor cur;struct apfs_rec rec;
    e[0]=meta(100,APFS_TYPE_INODE);
    for(unsigned i=1;i<96;++i)e[i]=(struct entry){.id=100,.type=APFS_TYPE_DIR_REC,.off=i*17,.len=BS};
    build(f,e,96,false);
    assert(!apfs_seek(&f->vol.tree,100,APFS_TYPE_INODE,&cur));
    assert(!apfs_cursor_next(&cur,&rec)&&rec.obj_id==100&&rec.type==APFS_TYPE_INODE);
    struct seek_target t={.obj_id=100,.type=APFS_TYPE_DIR_REC,.with_nlh=true,.nlh=48*17};
    assert(!seek_to(&f->vol.tree,&t,&cur));
    assert(!apfs_cursor_next(&cur,&rec)&&rec.type==APFS_TYPE_DIR_REC&&le32(rec.key+8)==t.nlh);
    t.nlh++;
    assert(!seek_to(&f->vol.tree,&t,&cur));
    assert(!apfs_cursor_next(&cur,&rec)&&le32(rec.key+8)==49*17);
    puts("generic inode and directory hash seek unchanged, including child boundary");
}
static void corruption(struct fixture *f){
    struct entry e[]={ex(100,0,BS,DATA_BASE),ex(100,BS,BS,DATA_BASE+2)};
    build(f,e,2,false);struct apfs_extent out;
    assert(!apfs_extent_at(&f->vol,100,BS+1,&out));
    /* Malformed same-stream predecessor must not become a successful lookup. */
    e[1].bad_key_len=8;build(f,e,2,false);
    assert(apfs_extent_at(&f->vol,100,BS+1,&out)==EIO);
    e[1].bad_key_len=0;e[1].bad_val_len=8;build(f,e,2,false);
    assert(apfs_extent_at(&f->vol,100,BS+1,&out)==EIO);
    uint8_t buf[16];size_t got;
    assert(apfs_read_stream(&f->vol,100,2*BS,BS+1,buf,sizeof(buf),&got)==EIO);
    e[1].bad_val_len=0;build(f,e,2,false);
    uint64_t root=f->vol.tree.root;
    f->blocks[root*BS+20]^=1;f->checked[root]=0;
    assert(apfs_extent_at(&f->vol,100,BS+1,&out)==EIO);
    build(f,e,0,false);compare(f,100,0);compare(f,100,BS);
    puts("truncated keys/values, checksum failure and empty tree rejected safely");
}
struct concurrent {
    struct fixture *f;
    pthread_rwlock_t lock;
    int state;
};
static void make_version(struct concurrent *c,int state){
    /* A clone shares the physical range initially. Later a write allocates a
       different range, truncation removes its extent, and unlink removes the
       stream. Directory metadata may change without changing the stream id. */
    struct entry e[6];unsigned n=0;
    e[n++]=meta(20,(uint8_t)(APFS_TYPE_DIR_REC + (state%2)));
    if(state!=3) {
        e[n++]=ex(100,0,BS,DATA_BASE+10);
        if(state!=2)e[n++]=ex(100,BS,BS,state==0?DATA_BASE+11:DATA_BASE+99);
    }
    e[n++]=ex(200,0,BS,DATA_BASE+10);
    e[n++]=ex(200,BS,BS,DATA_BASE+11);
    build(c->f,e,n,false);
    c->state=state;
}
static void *reader_thread(void *ctx){
    struct concurrent *c=ctx;
    for(unsigned i=0;i<400;++i){
        assert(!pthread_rwlock_rdlock(&c->lock));
        struct apfs_extent e;
        int a=apfs_extent_at(&c->f->vol,100,BS+3,&e);
        if(c->state==2||c->state==3)assert(a==ENOENT);
        else assert(!a&&e.phys==(c->state?DATA_BASE+99:DATA_BASE+11));
        compare(c->f,100,BS+3);
        assert(!apfs_extent_at(&c->f->vol,200,BS+3,&e)&&e.phys==DATA_BASE+11);
        assert(!pthread_rwlock_unlock(&c->lock));
    }
    return NULL;
}
static void mutation(struct fixture *f){
    struct concurrent c={.f=f};assert(!pthread_rwlock_init(&c.lock,NULL));
    make_version(&c,0);pthread_t thread;
    assert(!pthread_create(&thread,NULL,reader_thread,&c));
    for(unsigned i=1;i<=300;++i){
        assert(!pthread_rwlock_wrlock(&c.lock));make_version(&c,i%4);
        compare(f,100,0);compare(f,100,BS);
        assert(!pthread_rwlock_unlock(&c.lock));
    }
    assert(!pthread_join(thread,NULL));assert(!pthread_rwlock_destroy(&c.lock));
    puts("clone ranges, simulated write/truncate/unlink/rename snapshots match across reader/writer lock");
}
int main(void) {
    struct fixture f={0};
    sparse_and_fext(&f,false);sparse_and_fext(&f,true);
    non_extent_seeks(&f);corruption(&f);mutation(&f);compare_large(&f);
    cleanup(&f);
    return 0;
}
"""
# Prefix calls the checksum helper declared in the real header; emit the
# implementations afterwards. No code outside the chosen lexer/parser or
# read paths is linked.
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "extent-seek"
    cc = os.environ.get("CC", "clang")
    subprocess.run([cc, "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-pthread",
                    "-I", str(APFS), "-x", "c", "-", "-o", str(exe)],
                   input=PREFIX+parser+nodes+seeks+extents+linear+CASES, text=True, check=True)
    subprocess.run([str(exe)], check=True)
