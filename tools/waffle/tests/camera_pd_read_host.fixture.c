#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>
#ifndef _WIN32
#include <sys/uio.h>
#else
struct iovec { void *iov_base; size_t iov_len; };
#endif
#define ANNIBALE_CAMERA_MAGIC "RWFRAME1"
#define ANNIBALE_CAM_PD_VALID (1u<<0)
#define CAMIOC_CAPTURE 0x1234ul
/* STRUCTS */
/* STATES */
static struct annibale_camera_profile mode;
static unsigned ioctls,reads,vreads,serial;
static uint32_t pd_bytes,pd_width,pd_height,pd_stride;
static bool pd_flag, fail_capture, fail_read, bad_magic, bad_sequence, lose_dma_ready, missing_pd_slot;
static size_t short_limit;
static void *expect_main,*expect_pd;
static size_t expect_capacity,expect_pd_capacity;
static uint8_t raw_marker,pd_marker;

/* The driver supplies one uio. Like both wcam_dev_read and cam_native_read,
 * fill its successive iov segments using the header, then RAW and PD,
 * stopping each uiomove at the current uio residual. */
struct uio {const struct iovec *iov;int count,index;size_t off,resid,budget,wrote;};
static void uiomove_sim(struct uio *u,const void *src,size_t bytes)
{
    size_t n=bytes<u->resid?bytes:u->resid;
    if(n>u->budget)n=u->budget;
    const uint8_t *p=src;
    while(n){
        assert(u->index<u->count);
        const struct iovec *seg=&u->iov[u->index];
        size_t room=seg->iov_len-u->off;
        size_t part=n<room?n:room;
        memcpy((uint8_t *)seg->iov_base+u->off,p,part);
        p+=part;u->off+=part;u->resid-=part;u->budget-=part;u->wrote+=part;n-=part;
        if(u->off==seg->iov_len){++u->index;u->off=0;}
    }
}

/* Actual waffle driver entry below, built against the same mock uio and local
 * device state. No real MMIO, DMA, or handset access. */
#define dev_t unsigned
#define caddr_t char *
#ifndef __unused
#define __unused __attribute__((unused))
#endif
/* Darwin's public headers can already declare kernel-facing scalar types.
 * Isolate the extracted driver's aliases from host typedefs: 64-bit XNU
 * uses int64_t for user_ssize_t even where libc ssize_t is long, and a
 * pointer-sized unsigned vm_offset_t for the kernel buffer address. */
#define vm_offset_t uintptr_t
#define user_ssize_t int64_t
#ifndef MIN
#define MIN(a,b) ((a)<(b)?(a):(b))
#endif
#ifndef bzero
#define bzero(p,n) memset(p,0,n)
#endif
#define WCAM_IMX615_BLACK_10BIT 64u
#define WCAM_IMX615_LINE_NS 1234u
#define WCAM_IMX615_GAIN_UNITY 256u
#define WCAM_IMX615_GAIN_MAX 4096u
#define WCAM_IMX615_FLL_MIN 2380u
#define WCAM_IMX615_FLL_MAX 2380u
#define WCAM_IMX615_MARGIN 18u
#define WCAM_LYT808_FLL_FACTOR 2u
#define WCAM_REAR_SLOT_MAIN_LYT808 0u
#define WCAM_REAR_SLOT_UW_IMX581   1u
#define WCAM_REAR_SLOT_TELE_OV64B40 2u
#define ANNIBALE_CAMERA_NO_FOCUS 0xffffffffu
#define WCAM_SLOT_SIZE 8192u
#define WCAM_PD_SLOT_SIZE 4096u
static uint8_t dma_raw[2][WCAM_SLOT_SIZE],dma_pd[2][WCAM_PD_SLOT_SIZE];
static vm_offset_t wcam_buf_vbase,wcam_pd_vbase;
static bool wcam_dev_open_flag=true,wcam_dev_dma_verified,wcam_rear_vcm_active=true;
static uint32_t wcam_dev_ready,wcam_pd_slots,wcam_pd_ready_flags,wcam_pd_bytes,wcam_pd_width,wcam_pd_height,wcam_pd_stride;
static uint32_t wcam_dev_shown[3][4],wcam_dev_applied_exp=100,wcam_dev_applied_gain=256,wcam_dev_applied_fll=2380;
static struct annibale_camera_capture wcam_dev_cap;
struct wcam_tab {uint32_t frame_length;};
static struct wcam_tab tab={.frame_length=2380};static struct wcam_tab *wcam_dev_tab=&tab;
static int mock_lock,uiomoves,raw_moves,pd_moves;
static int *wcam_dev_lock=&mock_lock;
static void lck_mtx_lock(int *m){assert(*m==0);*m=1;}
static void lck_mtx_unlock(int *m){assert(*m==1);*m=0;}
static uint32_t wcam_dev_out_bayer(void){return mode.bayer;}
static uint32_t wcam_dev_out_sensor(void){return mode.sensor;}
static void wcam_dev_effective_tab(struct wcam_tab *t,struct wcam_tab *out){*out=*t;}
static uint32_t wcam_rear_line_ns(const struct wcam_tab *t){(void)t;return 4428;}
static uint32_t wcam_rear_margin(uint8_t s){return s==WCAM_REAR_SLOT_MAIN_LYT808?24u:(s==WCAM_REAR_SLOT_UW_IMX581?48u:34u);}
static uint32_t wcam_rear_gain_max(uint8_t s){return s==WCAM_REAR_SLOT_MAIN_LYT808?16384u:(s==WCAM_REAR_SLOT_UW_IMX581?4096u:4095u);}
static user_ssize_t uio_resid(const struct uio *u){return (user_ssize_t)u->resid;}
static int uiomove(char *src,int bytes,struct uio *u)
{
    assert(mock_lock==1&&bytes>=0);
    if((uint8_t *)src==dma_raw[wcam_dev_ready])++raw_moves;
    else if((uint8_t *)src==dma_pd[wcam_dev_ready])++pd_moves;
    ++uiomoves;
    size_t before=u->wrote;
    uiomove_sim(u,src,(size_t)bytes);
    return u->wrote-before==(size_t)bytes?0:EFAULT;
}
/* KERNEL */
#undef dev_t
#undef caddr_t
#undef vm_offset_t
#undef user_ssize_t
static int capture_mock(int device,unsigned long command,struct annibale_camera_capture *cap)
{
    assert(device==1&&command==CAMIOC_CAPTURE);
    ++ioctls;
    if(fail_capture){cap->state=ANNIBALE_CAM_CAPTURE_FAILED;cap->error=EAGAIN;errno=EAGAIN;return -1;}
    ++serial;raw_marker=(uint8_t)(serial+10);pd_marker=(uint8_t)(serial+120);
    *cap=(struct annibale_camera_capture){.state=ANNIBALE_CAM_CAPTURE_STREAMING,
        .flags=ANNIBALE_CAM_CAPTURE_BUF_DONE|ANNIBALE_CAM_CAPTURE_ADDR_MATCH,
        .width=mode.width,.height=mode.height,.stride=mode.stride,.bytes=mode.height*mode.stride,
        .sequence=serial,.time=1000u*serial};
    wcam_dev_cap=*cap;
    wcam_dev_dma_verified=!lose_dma_ready;
    wcam_dev_ready=serial&1u; /* checked ready slot; next writer is deliberately different */
    wcam_buf_vbase=(uintptr_t)dma_raw;wcam_pd_vbase=(uintptr_t)dma_pd;
    wcam_pd_ready_flags=pd_flag?ANNIBALE_CAM_PD_VALID:0;
    wcam_pd_bytes=pd_bytes;wcam_pd_width=pd_width;wcam_pd_height=pd_height;wcam_pd_stride=pd_stride;
    wcam_pd_slots=missing_pd_slot?0:2;
    memset(dma_raw[wcam_dev_ready],raw_marker,WCAM_SLOT_SIZE);
    memset(dma_raw[wcam_dev_ready^1u],0x55,WCAM_SLOT_SIZE);
    memset(dma_pd[wcam_dev_ready],pd_marker,WCAM_PD_SLOT_SIZE);
    memset(dma_pd[wcam_dev_ready^1u],0x66,WCAM_PD_SLOT_SIZE);
    return 0;
}
static ssize_t transfer(const struct iovec *iov,int count)
{
    size_t main_bytes=sizeof(struct annibale_camera_frame)+(size_t)mode.height*mode.stride;
    assert(iov[0].iov_base==expect_main&&iov[0].iov_len==main_bytes&&iov[0].iov_len<=expect_capacity);
    struct uio u={.iov=iov,.count=count,.budget=short_limit,.resid=main_bytes};
    if(count==2){assert(iov[1].iov_base==expect_pd&&iov[1].iov_len==expect_pd_capacity);u.resid+=iov[1].iov_len;}
    if(fail_read){errno=EINTR;return -1;}
    int error=wcam_dev_read(1,&u,0);
    assert(mock_lock==0);
    if(error){errno=error;return u.wrote?(ssize_t)u.wrote:-1;}
    struct annibale_camera_frame *frame=iov[0].iov_base;
    if(bad_magic)frame->magic[0]='!';
    if(bad_sequence)++frame->sequence;
    return (ssize_t)u.wrote;
}
static ssize_t read_mock(int device,void *buf,size_t bytes)
{
    assert(device==1);++reads;struct iovec iov={buf,bytes};
    return transfer(&iov,1);
}
static ssize_t readv_mock(int device,const struct iovec *iov,int count)
{
    assert(device==1&&count==2);++vreads;return transfer(iov,count);
}
#define ioctl(a,b,c) capture_mock(a,b,c)
#define read(a,b,c) read_mock(a,b,c)
#define readv(a,b,c) readv_mock(a,b,c)
/* FUNCTIONS */
#undef ioctl
#undef read
#undef readv

enum {MAIN_CAP=7000,PD_CAP=1024};
static _Alignas(struct annibale_camera_frame) unsigned char mainbuf[MAIN_CAP+16];
static unsigned char pdbuf[PD_CAP+16];
static void reset(void)
{
    ioctls=reads=vreads=0;uiomoves=raw_moves=pd_moves=0;pd_flag=true;
    fail_capture=fail_read=bad_magic=bad_sequence=lose_dma_ready=missing_pd_slot=false;
    pd_width=64;pd_height=8;pd_stride=80;pd_bytes=640;short_limit=SIZE_MAX;
    mode=(struct annibale_camera_profile){.sensor=1,.width=64,.height=64,.stride=80,.bayer=0};
    expect_main=mainbuf;expect_pd=pdbuf;expect_capacity=MAIN_CAP;expect_pd_capacity=PD_CAP;
    memset(mainbuf,0xde,sizeof(mainbuf));memset(pdbuf,0xdf,sizeof(pdbuf));
}
static size_t mainbytes(void){return sizeof(struct annibale_camera_frame)+(size_t)mode.height*mode.stride;}
static ssize_t read_capture(size_t cap,size_t pd_cap,void *pd)
{
    struct annibale_camera_capture cap_out;
    ssize_t n=camera_native_frame(1,&mode,mainbuf,cap,pd,pd_cap,&cap_out);
    if(n>=0)assert(cap_out.sequence==((struct annibale_camera_frame *)(void*)mainbuf)->sequence);
    return n;
}
static const uint8_t *pd_for(ssize_t n,size_t cap)
{return camera_native_pd_payload((const void*)mainbuf,pdbuf,cap,mainbytes(),n);}
static void guards(void)
{
    for(size_t x=mainbytes();x<sizeof(mainbuf);x++)assert(mainbuf[x]==0xde);
    for(size_t x=PD_CAP;x<sizeof(pdbuf);x++)assert(pdbuf[x]==0xdf);
}
int main(void)
{
    reset();ssize_t n=read_capture(MAIN_CAP,PD_CAP,pdbuf);
    assert(n==(ssize_t)(mainbytes()+pd_bytes)&&ioctls==1&&vreads==1&&!reads);
    assert(pd_for(n,PD_CAP)==pdbuf&&uiomoves==3&&raw_moves==1&&pd_moves==1);
    for(size_t x=sizeof(struct annibale_camera_frame);x<mainbytes();x++)assert(mainbuf[x]==raw_marker);
    for(size_t x=0;x<pd_bytes;x++)assert(pdbuf[x]==pd_marker);
    for(size_t x=pd_bytes;x<sizeof(pdbuf);x++)assert(pdbuf[x]==0xdf);
    guards();

    /* Same allocated maximum but smaller native mode: second iov starts
     * precisely after current RAW, not the maximum size. */
    reset();mode.height=48;n=read_capture(MAIN_CAP,PD_CAP,pdbuf);
    assert(n==(ssize_t)(mainbytes()+pd_bytes)&&vreads==1&&pd_for(n,PD_CAP)==pdbuf);guards();

    /* No scratch chosen BEFORE capture (e.g. front or OOM): one ordinary
     * read of the main plane, never falsely use a stale PD buffer. */
    reset();n=read_capture(MAIN_CAP,0,NULL);
    assert(n==(ssize_t)mainbytes()&&reads==1&&!vreads&&!pd_for(n,0)&&uiomoves==2&&raw_moves==1&&!pd_moves);guards();
    reset();mode.sensor=2;pd_flag=false;pd_bytes=0;n=read_capture(MAIN_CAP,0,NULL);
    assert(n==(ssize_t)mainbytes()&&reads==1&&!vreads&&!pd_for(n,0));guards();

    /* PD not present in this captured frame, even with allocated scratch. */
    reset();pd_flag=false;n=read_capture(MAIN_CAP,PD_CAP,pdbuf);
    assert(n==(ssize_t)mainbytes()&&vreads==1&&!pd_for(n,PD_CAP));
    for(size_t x=0;x<sizeof(pdbuf);x++)assert(pdbuf[x]==0xdf);
    guards();

    /* PD advertised larger than scratch: preserve a valid RAW frame and
     * reject the incomplete PD payload (the prior consumer did too). */
    reset();pd_height=16;pd_bytes=1280;n=read_capture(MAIN_CAP,PD_CAP,pdbuf);
    assert(n==(ssize_t)(mainbytes()+PD_CAP)&&vreads==1&&!pd_for(n,PD_CAP));guards();

    /* Header claims inconsistent phase geometry: fail PD independently. */
    reset();pd_stride=1;n=read_capture(MAIN_CAP,PD_CAP,pdbuf);
    assert(n>0&&!pd_for(n,PD_CAP));
    reset();pd_height=UINT32_MAX;n=read_capture(MAIN_CAP,PD_CAP,pdbuf);
    assert(n>0&&!pd_for(n,PD_CAP));

    /* A short frame or negative readv must never issue another read or
     * capture; not even EINTR (cannot prove anything about consumption). */
    for(int k=0;k<4;k++){
        reset();
        if(k==0)short_limit=sizeof(struct annibale_camera_frame)-1;
        if(k==1)short_limit=mainbytes()-1;
        if(k==2)short_limit=mainbytes()+pd_bytes-1;
        if(k==3)fail_read=true;
        assert(read_capture(MAIN_CAP,PD_CAP,pdbuf)<0);
        assert(ioctls==1&&vreads==1&&!reads);
    }
    reset();lose_dma_ready=true;assert(read_capture(MAIN_CAP,PD_CAP,pdbuf)<0);
    assert(ioctls==1&&vreads==1&&!reads&&!uiomoves);
    reset();missing_pd_slot=true;assert(read_capture(MAIN_CAP,PD_CAP,pdbuf)<0);
    assert(ioctls==1&&vreads==1&&!reads&&uiomoves==2&&raw_moves==1&&!pd_moves);
    reset();bad_magic=true;assert(read_capture(MAIN_CAP,PD_CAP,pdbuf)<0);assert(ioctls==1&&vreads==1&&!reads);
    reset();bad_sequence=true;assert(read_capture(MAIN_CAP,PD_CAP,pdbuf)<0);assert(ioctls==1&&vreads==1&&!reads);
    reset();assert(read_capture(mainbytes()-1,PD_CAP,pdbuf)<0);assert(ioctls==1&&!vreads&&!reads);
    reset();assert(read_capture(MAIN_CAP,PD_CAP,NULL)<0);assert(!ioctls&&!reads&&!vreads);
    reset();fail_capture=true;assert(read_capture(MAIN_CAP,PD_CAP,pdbuf)<0);assert(ioctls==1&&!vreads&&!reads);

    puts("Native PD split: single uio scatter, guards, mode resize, PD overflow/absence and no repeat on short/error passed.");
    return 0;
}
