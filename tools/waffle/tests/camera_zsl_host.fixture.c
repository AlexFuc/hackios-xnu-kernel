#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
enum {ZSL_RING_SLOTS=4, STILL_OUTPUT_INDEX=1, CAM_STREAM_ACTIVE=2};
/* STRUCTS */
struct output {bool enabled; void *handler;};
struct stream {pthread_mutex_t lock;int state;bool video_recording;uint64_t capture_epoch;
    struct output out[2];struct zsl_frame zsl_ring[4];uint32_t zsl_head;};
struct still_job {struct stream *s;int zsl_count;int zsl_slots[4];};

static bool fail_alloc;
static unsigned grow_count, free_count;
static void *counted_realloc(void *p,size_t bytes)
{
    if(fail_alloc)return NULL;
    ++grow_count;return realloc(p,bytes);
}
static void counted_free(void *p) { if(p){++free_count;free(p);} }
#define realloc(p,n) counted_realloc(p,n)
#define free(p) counted_free(p)
/* FUNCTIONS */
#undef realloc
#undef free

#define RASTER_BYTES (64u*64u*5u/4u)
#define MAIN_BYTES (sizeof(struct annibale_camera_frame)+RASTER_BYTES)
#define CAPACITY (MAIN_BYTES+1024u)
static uint8_t *fresh(void){uint8_t *p=malloc(CAPACITY);assert(p);return p;}
static struct annibale_camera_frame *fill(uint8_t *buf,uint64_t seq)
{
    memset(buf,(uint8_t)seq,CAPACITY);
    struct annibale_camera_frame *f=(void*)buf;
    *f=(struct annibale_camera_frame){.header_bytes=sizeof(*f),.width=64,.height=64,.stride=80,
        .format=1,.black=64,.sequence=seq,.time=seq*100000u,.gain=256,.gain_unity=256,.exposure_lines=200};
    return f;
}
static void release_worker(struct stream *s,int slot)
{
    pthread_mutex_lock(&s->lock);zsl_release_locked(s,slot);pthread_mutex_unlock(&s->lock);
}
static int publish(struct stream *s,uint8_t **worker,uint64_t seq)
{
    uint8_t *current=*worker,*next=NULL;
    struct annibale_camera_frame *f=fill(current,seq);
    int index=zsl_record_frame(s,current,CAPACITY,MAIN_BYTES,f,s->capture_epoch,2.0f,&next);
    if(index<0){assert(next==current);return index;}
    assert(next&&next!=current);
    assert(s->zsl_ring[index].buf==current && s->zsl_ring[index].readers==1);
    assert(s->zsl_ring[index].epoch==s->capture_epoch);
    assert(!memcmp(s->zsl_ring[index].buf,current,CAPACITY));
    *worker=next;return index;
}

static void clear_stream(struct stream *s)
{
    pthread_mutex_lock(&s->lock);
    s->state=0;++s->capture_epoch;
    for(unsigned k=0;k<ZSL_RING_SLOTS;k++){
        struct zsl_frame *z=&s->zsl_ring[k];
        z->valid=false;
        if(!z->readers){free(z->buf);*z=(struct zsl_frame){0};}
    }
    pthread_mutex_unlock(&s->lock);
}
struct threaded_case {
    struct stream *s;int slot;uint8_t *snapshot;uint64_t sequence;
    pthread_mutex_t m;pthread_cond_t cond;int stage;
};
static void *consume_still(void *arg)
{
    struct threaded_case *c=arg;struct stream *s=c->s;
    pthread_mutex_lock(&s->lock);assert(s->zsl_ring[c->slot].readers>0);
    ++s->zsl_ring[c->slot].readers;
    uint8_t *held=s->zsl_ring[c->slot].buf;
    pthread_mutex_unlock(&s->lock);
    pthread_mutex_lock(&c->m);c->stage=1;pthread_cond_signal(&c->cond);
    while(c->stage!=2)pthread_cond_wait(&c->cond,&c->m);
    pthread_mutex_unlock(&c->m);
    /* A worker has rotated many other frames, invalidated the old epoch, and
     * stopped the stream. Storage this still owns must remain byte-identical. */
    assert(!memcmp(held,c->snapshot,CAPACITY));
    assert(((struct annibale_camera_frame*)held)->sequence==c->sequence);
    struct still_job job={.s=s,.zsl_count=1,.zsl_slots={c->slot}};
    still_release_zsl(&job);assert(job.zsl_count==0&&job.zsl_slots[0]==-1);
    /* Idempotent repeat can't release another job's pin. */
    still_release_zsl(&job);
    return NULL;
}
int main(void)
{
    struct stream s={.lock=PTHREAD_MUTEX_INITIALIZER,.state=CAM_STREAM_ACTIVE,.capture_epoch=1};
    s.out[STILL_OUTPUT_INDEX]=(struct output){.enabled=true,.handler=&s};
    uint8_t *worker=fresh();
    fail_alloc=true;
    assert(publish(&s,&worker,1)==-1);assert(grow_count==0);
    fail_alloc=false;
    for(unsigned i=0;i<4;i++) {int k=publish(&s,&worker,2+i);assert(k==(int)i);release_worker(&s,k);}
    assert(grow_count==4);
    for(unsigned i=0;i<8;i++){int k=publish(&s,&worker,6+i);assert(k>=0);release_worker(&s,k);}
    assert(grow_count==4); /* warmed ring swaps storage without any allocations */
    /* A grow failure may still borrow a different full-size spare. */
    unsigned small=s.zsl_head;
    s.zsl_ring[small].cap=MAIN_BYTES;
    fail_alloc=true;
    int spare=publish(&s,&worker,19);assert(spare>=0&&(unsigned)spare!=small);
    release_worker(&s,spare);fail_alloc=false;s.zsl_ring[small].cap=CAPACITY;
    assert(grow_count==4);

    /* Multiple independent stills may pin the same frame while the worker
     * is still rendering it. Releasing one is not ownership of the others. */
    int k=publish(&s,&worker,20);uint8_t *held=s.zsl_ring[k].buf;
    assert(zsl_matches(&s.zsl_ring[k],(struct annibale_camera_frame*)held,MAIN_BYTES));
    struct still_job a={.s=&s,.zsl_count=1,.zsl_slots={k}},b=a;
    pthread_mutex_lock(&s.lock);s.zsl_ring[k].readers+=2;pthread_mutex_unlock(&s.lock);
    release_worker(&s,k);still_release_zsl(&a);
    assert(s.zsl_ring[k].readers==1&&s.zsl_ring[k].buf==held);
    still_release_zsl(&b);assert(s.zsl_ring[k].readers==0);
    /* Saturation and stale-epoch request: worker buffer survives unmodified
     * and the ordinary still path may copy it. */
    pthread_mutex_lock(&s.lock);for(unsigned i=0;i<4;i++)s.zsl_ring[i].readers=1;pthread_mutex_unlock(&s.lock);
    assert(publish(&s,&worker,21)<0);
    for(unsigned i=0;i<4;i++)release_worker(&s,(int)i);
    uint8_t *next=NULL;
    assert(zsl_record_frame(&s,worker,CAPACITY,MAIN_BYTES,fill(worker,30),s.capture_epoch-1,1,&next)<0);
    assert(next==worker);
    s.video_recording=true;assert(publish(&s,&worker,31)<0);s.video_recording=false;
    k=publish(&s,&worker,32);
    struct threaded_case t={.s=&s,.slot=k,.snapshot=fresh(),.sequence=32,.m=PTHREAD_MUTEX_INITIALIZER,.cond=PTHREAD_COND_INITIALIZER};
    memcpy(t.snapshot,s.zsl_ring[k].buf,CAPACITY);
    pthread_t thread;assert(!pthread_create(&thread,NULL,consume_still,&t));
    pthread_mutex_lock(&t.m);while(t.stage!=1)pthread_cond_wait(&t.cond,&t.m);pthread_mutex_unlock(&t.m);
    release_worker(&s,k); /* still is now sole reader of this slot */
    for(unsigned i=0;i<16;i++){int n=publish(&s,&worker,33+i);assert(n>=0&&n!=k);release_worker(&s,n);}
    zsl_invalidate_all(&s);assert(!s.zsl_ring[k].valid&&s.zsl_ring[k].readers==1);
    ++s.capture_epoch;
    int n=publish(&s,&worker,55);assert(n>=0&&n!=k);release_worker(&s,n);
    clear_stream(&s);
    assert(s.zsl_ring[k].buf&&s.zsl_ring[k].readers==1);
    assert(publish(&s,&worker,56)<0);
    unsigned frees_before=free_count;
    pthread_mutex_lock(&t.m);t.stage=2;pthread_cond_signal(&t.cond);pthread_mutex_unlock(&t.m);
    assert(!pthread_join(thread,NULL));
    assert(free_count==frees_before+1);
    assert(s.zsl_ring[k].buf==NULL&&s.zsl_ring[k].readers==0);
    pthread_cond_destroy(&t.cond);pthread_mutex_destroy(&t.m);
    free(t.snapshot);
    s.state=CAM_STREAM_ACTIVE;++s.capture_epoch;
    n=publish(&s,&worker,57);assert(n>=0);
    assert(s.zsl_ring[n].epoch==s.capture_epoch);
    release_worker(&s,n);clear_stream(&s);
    free(worker);
    pthread_mutex_destroy(&s.lock);
    puts("ZSL native ownership: warm rotations, saturation, OOM, two still readers, real concurrent mode/stop and restart passed.");
    return 0;
}
