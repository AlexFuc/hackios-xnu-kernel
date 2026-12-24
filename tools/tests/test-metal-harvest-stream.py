#!/usr/bin/env python3
"""Bounded harvest stream regression (actual reader, synthetic file, measured heap/I/O)."""
import tempfile, subprocess
from pathlib import Path
root=Path(__file__).resolve().parents[2]
driver=root/"tools/userland-driver"
text=(driver/"annibalemetal_prewarm.inc").read_text()
for fn,nxt in (("rw_prewarm_render(","rw_prewarm_compute("),("rw_prewarm_compute(","rw_prewarm_thread(")):
    body=text[text.index(fn):text.index(nxt)]
    assert "rw_harvest_stream_next(&stream" in body
    assert "rw_harvest_stream_clear(&stream)" in body
    assert "malloc((size_t)size)" not in body
    assert body.index("rw_harvest_stream_clear(&stream)")<body.rindex("close(fd)")
render=text[text.index("rw_prewarm_render("):text.index("rw_prewarm_compute(")]
assert render.index("rw_pipe_keep(")<render.index("rw_pipe_inflight_leave(")<render.index("rw_pipe_release(")
source=r'''
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
static size_t current,peak,bytesRead,reads,max_piece;
static bool inject_eintr,alloc_fail;
static void *owned;
static void *checked_malloc(size_t n) {
    assert(!owned);
    if(alloc_fail)return NULL;
    owned=malloc(n); assert(owned); current=n;if(n>peak)peak=n;return owned;
}
static void checked_free(void *p) {
    if(!p)return;
    assert(p==owned);owned=NULL;current=0;free(p);
}
static ssize_t checked_pread(int fd,void *p,size_t n,off_t off){
    reads++;
    if(inject_eintr){inject_eintr=false;errno=EINTR;return -1;}
    if(max_piece&&n>max_piece)n=max_piece;
    ssize_t r=pread(fd,p,n,off);if(r>0)bytesRead+=(size_t)r;return r;
}
#define malloc checked_malloc
#define free checked_free
#define pread checked_pread
#include "annibalemetal_harvest_stream.h"
#undef malloc
#undef free
#undef pread
enum { MAGIC=0x48455243, OTHER=0x43485243, N=64, LEN=128*1024, MAX=32*1024*1024 };
static uint8_t synth[LEN];
static void record(int fd,off_t at,uint32_t mag,uint32_t len,unsigned seed){
    memset(synth,(uint8_t)seed,sizeof(synth));
    memcpy(synth,&mag,4);memcpy(synth+4,&len,4);
    assert(pwrite(fd,synth,LEN,at)==LEN);
}
int main(void){
    FILE *f=tmpfile();assert(f);int fd=fileno(f);
    off_t size=(off_t)N*LEN;
    for(unsigned i=0;i<N;++i)record(fd,i*LEN,MAGIC,LEN,i);
    struct rw_harvest_stream s={.fd=fd,.at=0,.end=size};
    inject_eintr=true;max_piece=23; /* interrupted and short successful reads */
    for(unsigned i=0;i<N;++i){
        assert(rw_harvest_stream_next(&s,MAGIC,64,MAX)==LEN);
        assert(s.record[8]==i&&s.record[LEN-1]==i&&current==LEN&&s.at==(off_t)(i+1)*LEN);
        if(i==0) {
            assert(bytesRead==LEN);
            printf("first record input: %zu bytes instead of %lld bytes entire file; %.1fx less\n",bytesRead,(long long)size,(double)size/bytesRead);
        }
    }
    assert(!rw_harvest_stream_next(&s,MAGIC,64,MAX)&&!current);
    printf("synthetic peak input heap %zu bytes (whole-file path %lld bytes), 64 records exact, %.1fx less\n",peak,(long long)size,(double)size/peak);
    max_piece=0;
    // Snapshot ignores newly appended data; later truncate stops without leaking.
    record(fd,size,MAGIC,LEN,88);assert(!rw_harvest_stream_next(&s,MAGIC,64,MAX));
    s.at=0;assert(rw_harvest_stream_next(&s,MAGIC,64,MAX)==LEN);
    assert(ftruncate(fd,LEN+32)==0);assert(!rw_harvest_stream_next(&s,MAGIC,64,MAX)&&s.at==LEN&&!current);
    // Wrong magic, too-short and oversized lengths, invalid offset, allocation-failure.
    s.at=0;s.end=LEN;
    record(fd,0,OTHER,LEN,0);
    assert(!rw_harvest_stream_next(&s,MAGIC,64,MAX)&&s.at==0&&!current);
    record(fd,0,MAGIC,63,0);assert(!rw_harvest_stream_next(&s,MAGIC,64,MAX)&&!current);
    record(fd,0,MAGIC,MAX+1,0);assert(!rw_harvest_stream_next(&s,MAGIC,64,MAX)&&!current);
    record(fd,0,MAGIC,LEN,0);s.end=LEN-1;assert(!rw_harvest_stream_next(&s,MAGIC,64,MAX)&&!current);
    s.end=LEN;s.at=-1;assert(!rw_harvest_stream_next(&s,MAGIC,64,MAX)&&!current);
    s.at=0;alloc_fail=true;assert(!rw_harvest_stream_next(&s,MAGIC,64,MAX)&&!current);
    alloc_fail=false;record(fd,0,OTHER,LEN,12);
    assert(rw_harvest_stream_next(&s,OTHER,52,MAX)==LEN&&s.record[8]==12);
    rw_harvest_stream_clear(&s);assert(!current);fclose(f);
    puts("PASS: exact-read EINTR/short-read, render+compute magic, size snapshot, corruption/truncation/allocation bounds");
}
'''
with tempfile.TemporaryDirectory(prefix="wave32-harvest-stream-") as td:
    p=Path(td)/"test.c";exe=Path(td)/"test";p.write_text(source)
    subprocess.run(["clang","-std=c11","-Wall","-Wextra","-Werror","-fsanitize=address,undefined",
                    "-I",str(driver),str(p),"-o",str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
