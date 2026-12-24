#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <sys/types.h>
#include <math.h>
enum {AF_WATCH, AF_STEADY, AF_SEARCH, AF_SETTLE};
#define AF_POSITIONS 24
#define AF_NEAR 16
#define AF_FAR 880
#define AF_LONG_MOVE 100
#define ANNIBALE_CAMERA_FOCUS 4
struct af_search {bool peak_prediction;};
struct pdaf_cal {unsigned unused;};
struct annibale_camera_command {uint32_t command,a,b,c;};
/* STRUCTS */
static bool fail_write;
static uint32_t last_target;
static unsigned writes, aborts;
static ssize_t tested_write(int fd,const void *buf,size_t n)
{
    (void)fd;
    const struct annibale_camera_command *c=buf;
    assert(n==sizeof(*c)&&c->command==ANNIBALE_CAMERA_FOCUS);
    ++writes;last_target=c->a;
    return fail_write?-1:(ssize_t)n;
}
static void say(const char *s,...){(void)s;++aborts;}
#define write(fd,buf,n) tested_write(fd,buf,n)
/* FUNCTIONS */
#undef write

int main(void)
{
    struct af af={0};
    struct annibale_camera_frame f={.focus=0,.exposure_lines=100,.line_ns=5000,.gain=4096,.gain_unity=256};
    /* DAC zero from the driver is legitimate. An explicit move still uses the
     * calibrated bounds; large steps retain the original extra settle frame. */
    assert(af_accept_frame(&af,&f)&&af.have_position&&af.at==0);
    af.state=AF_SEARCH;
    af_go(1,&af,500);assert(writes==1&&last_target==500&&!af.position_matched&&af.skip==1);
    af.measured=1;af.sum_sharpness=10;
    for(unsigned i=0;i<4;i++){
        assert(!af_accept_frame(&af,&f));assert(af.at==500&&af.lag==i+1&&af.measured==0);
    }
    /* The fifth mismatched frame must never be scored at 500. Recover into
     * the reported location, do not claim focus, and keep a settle frame. */
    assert(!af_accept_frame(&af,&f));assert(aborts==1&&af.at==0&&af.state==AF_WATCH&&!af.position_matched);
    assert(af.skip==1&&!af_accept_frame(&af,&f));assert(af_accept_frame(&af,&f));
    af.state=AF_SEARCH;af_go(1,&af,60);assert(af.skip==0&&!af.position_matched);
    f.focus=60;assert(af_accept_frame(&af,&f)&&af.position_matched);
    af.measured=1;af.sum_sharpness=2;af.sum_level=3;
    assert(af_accept_frame(&af,&f)&&af.measured==1&&af.sum_sharpness==2);
    f.exposure_lines=90;assert(af_accept_frame(&af,&f)&&af.measured==0&&af.sum_sharpness==0);
    af.measured=1;af.sum_level=2;f.gain=8192;
    assert(af_accept_frame(&af,&f)&&af.measured==0&&af.sum_level==0);
    af.measured=1;f.line_ns=0;assert(!af_accept_frame(&af,&f)&&!af.position_matched&&!af.measured);
    f.line_ns=5000;f.focus=UINT32_MAX;assert(!af_accept_frame(&af,&f));
    f.focus=60;fail_write=true;af_go(1,&af,700);assert(af.move_failed);
    assert(!af_accept_frame(&af,&f));assert(aborts==2&&af.at==60&&!af.move_failed&&!af.position_matched);
    assert(!af_accept_frame(&af,&f));assert(af_accept_frame(&af,&f));
    /* No divide-by-zero/NaN target when the requested positions collapse
     * after clamping or the parabolic peak cannot be determined. */
    af.search.peak_prediction=true;af.best=1;af.next=2;
    af.pos[0]=100;af.pos[1]=200;af.pos[2]=300;af.sharp[0]=1;af.sharp[1]=2;af.sharp[2]=1;
    assert(af_peak(&af)==200);
    af.pos[0]=200;assert(af_peak(&af)==200);
    af.pos[0]=100;af.sharp[0]=NAN;assert(af_peak(&af)==200);
    puts("AF frames: reported DAC matching, failed writes, retained settling, exposure consistency and finite peak passed.");
    return 0;
}
