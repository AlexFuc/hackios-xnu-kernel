#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <assert.h>
#include <time.h>

struct isp { float drc, digital; };
/* FRAME */
/* HELPERS */
/* REFERENCE */

static unsigned alloc_attempts, fail_at;
static void *tested_malloc(size_t bytes)
{
    return ++alloc_attempts == fail_at ? NULL : malloc(bytes);
}
#define malloc(n) tested_malloc(n)
/* PRODUCTION */
#undef malloc

static uint32_t random_state = 0x48fe3890u;
static uint32_t next_u32(void)
{
    uint32_t x = random_state;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return random_state = x;
}
static uint8_t *alloc(size_t bytes)
{
    uint8_t *p = malloc(bytes);
    assert(p != NULL);
    return p;
}
static void require_equal(const uint8_t *a, const uint8_t *b, size_t bytes)
{
    if (memcmp(a, b, bytes) != 0) {
        for (size_t i = 0; i < bytes; ++i)
            if (a[i] != b[i]) {
                fprintf(stderr, "first unequal byte at %zu (%u vs %u)\n",
                        i, a[i], b[i]);
                exit(1);
            }
    }
}
struct timings { double old[6], now[6]; };
static double elapsed_ms(clock_t start) { return (clock() - start) * 1000.0 / CLOCKS_PER_SEC; }
static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
static void time_report(const char *name, unsigned w, unsigned h, struct timings *t)
{
    qsort(t->old, 6, sizeof(double), cmp_double);
    qsort(t->now, 6, sizeof(double), cmp_double);
    printf("%s %ux%u median: %.2f -> %.2f ms\n", name, w, h,
        0.5 * (t->old[2] + t->old[3]), 0.5 * (t->now[2] + t->now[3]));
}

static void hdr_case(unsigned w, unsigned h, unsigned padding, unsigned bayer,
                     unsigned black, unsigned gain, unsigned count, bool alias, bool bench)
{
    struct annibale_camera_frame f = {.width=w, .height=h, .stride=w/4*5+padding,
        .format=1, .bayer=bayer, .gain_unity=256, .gain=gain, .black=black};
    size_t bytes=(size_t)f.stride*h;
    uint8_t *raw=alloc(bytes), *a[3], *out=alloc(bytes), *out2=alloc(bytes);
    memset(raw, 0x9e, bytes);
    for (int i=0;i<3;i++){a[i]=alloc(bytes); memset(a[i],0xbf,bytes);}
    for (unsigned y=0;y<h;y++) for (unsigned x=0;x+3<w;x+=4) {
        size_t off=(size_t)y*f.stride+(x/4)*5u;
        uint16_t b[4], t[4];
        for(int j=0;j<4;j++) b[j]=(uint16_t)(next_u32()&1023u);
        raw10_pack4(raw+off,b[0],b[1],b[2],b[3]);
        for (int i=0;i<3;i++) {
            for (int j=0;j<4;j++) {
                int v=(int)b[j]+(int)(next_u32()%25u)-12;
                t[j]=(uint16_t)(v<0?0:v>1023?1023:v);
            }
            if (i==2 && (x/32u)%3u==1u) memset(a[i]+off,0xff,5);
            else raw10_pack4(a[i]+off,t[0],t[1],t[2],t[3]);
        }
    }
    const uint8_t *alts[4]={a[0], count==4 ? NULL : a[1], a[2], a[0]};
    unsigned repeats=bench?7:1;
    struct timings t={0};
    for(unsigned j=0;j<repeats;j++){
        if(alias){memcpy(out,raw,bytes);memcpy(out2,raw,bytes);}
        else {memset(out,0xA5,bytes);memset(out2,0xA5,bytes);}
        bool ok[2] = {false, false};
        for(unsigned k=0;k<2;k++){
            unsigned variant=k^(j&1u);clock_t start=clock();
            if(variant) ok[1]=isp_hdr_merge_raw10(&f,alias?out2:raw,alts,count,out2);
            else ok[0]=isp_hdr_merge_raw10_reference(&f,alias?out:raw,alts,count,out);
            if(j){(variant?t.now:t.old)[j-1]=elapsed_ms(start);}
        }
        assert(ok[0]==ok[1]); require_equal(out,out2,bytes);
        for(unsigned y=0;y<h;y++)for(unsigned x=w/4*5u;x<f.stride;x++)
            assert(out2[(size_t)y*f.stride+x]==(alias?0x9e:0xA5));
    }
    if(bench)time_report("RAW10 merge",w,h,&t);
    free(raw);free(out);free(out2);for(int i=0;i<3;i++)free(a[i]);
}
static void y_case(unsigned w,unsigned h,unsigned padding,float drc,unsigned gain,float digital,
                   bool video,bool hdr,bool bench)
{
    size_t pitch=w+padding,bytes=pitch*h;
    struct annibale_camera_frame f={.gain=gain,.gain_unity=256};
    struct isp isp={.drc=drc,.digital=digital};
    uint8_t *src=alloc(bytes), *a=alloc(bytes), *b=alloc(bytes);
    for(size_t i=0;i<bytes;i++) src[i]=(uint8_t)next_u32();
    unsigned repeats=bench?7:1;
    for(unsigned usm=0;usm<2;usm++) {
        struct timings t={0};
        for(unsigned j=0;j<repeats;j++){
            memcpy(a,src,bytes);memcpy(b,src,bytes);
            for(unsigned k=0;k<2;k++){
                unsigned variant=k^(j&1u);clock_t start=clock();
                if(usm){
                    if(variant)isp_still_usm_y(&isp,&f,b,pitch,w,h,video);
                    else isp_still_usm_y_reference(&isp,&f,a,pitch,w,h,video);
                }else{
                    if(variant)isp_still_ltm_y(&isp,&f,b,pitch,w,h,video,hdr);
                    else isp_still_ltm_y_reference(&isp,&f,a,pitch,w,h,video,hdr);
                }
                if(j)(variant?t.now:t.old)[j-1]=elapsed_ms(start);
            }
            require_equal(a,b,bytes);
            for(unsigned y=0;y<h;y++)
                require_equal(b+(size_t)y*pitch+w,src+(size_t)y*pitch+w,padding);
        }
        if(bench)time_report(usm?"USM":"LTM",w,h,&t);
        /* Supplemental LTM X-table allocation failure must preserve the
         * exact original calculation instead of dropping tone mapping. */
        if(!usm && w>=16 && w<=8192 && h>=16 && (hdr||drc>1.08f)){
            alloc_attempts=0;fail_at=2;
            memcpy(b,src,bytes);isp_still_ltm_y(&isp,&f,b,pitch,w,h,video,hdr);
            require_equal(a,b,bytes);fail_at=0;
        }
    }
    free(src);free(a);free(b);
}
int main(int argc,char **argv)
{
    if(argc>1 && !strcmp(argv[1],"--bench")){
        for(int i=0;i<2;i++) {
            unsigned w=i?3280:4096,h=i?2464:3072;
            hdr_case(w,h,i?12:0,(unsigned)i,64,256u*(i?8:1),3,false,true);
            y_case(w,h,64,1.5f,256u*(i?8:1),1.0f,i!=0,true,true);
        }
        return 0;
    }
    for(unsigned i=0;i<4;i++){
        hdr_case(64,64,7,i,64,256u*(i+1),3,false,false);
        hdr_case(68,65,16,i,0,256u*(i?64:1),i+1,false,false);
        hdr_case(128,96,0,i,1023,1,1,true,false);
    }
    hdr_case(60,64,4,0,64,256,0,false,false);
    hdr_case(64,63,0,2,64,0,1,false,false);
    hdr_case(8192,64,17,3,255,16384,3,false,false);
    for(unsigned i=0;i<12;i++){
        static const float drc[]={1.0f,1.08f,1.09f,1.35f,1.36f,2.0f};
        static const unsigned gain[]={0,256,512,513,1536,1537,3072,3073,16384};
        y_case(129+i,97+i,i,drc[i%6],gain[i%9],i%2?1.5f:1.0f,i&1u,i&2u,false);
    }
    y_case(2,2,1,2.0f,256,1.0f,false,true,false);
    y_case(3,3,1,2.0f,256,1.0f,true,true,false);
    y_case(15,127,8,2.0f,256,1.0f,true,true,false);
    y_case(16,16,8,2.0f,256,1.0f,false,true,false);
    y_case(8192,16,9,1.4f,2048,2.0f,true,true,false);
    y_case(8193,17,3,1.4f,8192,1.5f,false,true,false);
    puts("Camera postprocess: Wave31 byte-exact (RAW10, LTM, USM, padding and allocation fallback).");
    return 0;
}
