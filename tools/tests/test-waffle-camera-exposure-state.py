"""OnePlus camera exposure state propagation: local host stubs only.

Compiles the actual software-state sections. Sensor writes, stop, frame wait,
and mode application are inert synthetic outcomes. No hardware is touched.
"""
from pathlib import Path
import os,re,shutil,subprocess,sys,tempfile
ROOT=Path(__file__).resolve().parents[2]
SOURCE=Path(sys.argv[1]) if len(sys.argv)==2 else ROOT/'xnu/files/bsd/dev/annibale/annibale_camera_waffle.inc'
text=SOURCE.read_text(encoding="utf-8")
def function(name,optional=False):
    m=re.search(r'(?:static )?(?:void|bool|int)\s+'+name+r'\([^;]*?\)\s*\{',text)
    if optional and m is None:return ""
    assert m,name
    end,depth=m.end(),1
    while depth:
        depth+=(text[end]=='{')-(text[end]=='}')
        end+=1
    return text[m.start():end]

capture=function("wcam_dev_capture_locked")
stream=capture[:capture.index("\t\tstruct wcam_wait_result res;")]+\
'''
        (void)off;
        (void)has_pd;
        ++reached;
    }
}
'''
restart=capture[capture.index("\tuint64_t seq = wcam_dev_cap.sequence;"):capture.index("\tint err = 0;")]
initial=capture[capture.rindex("	if (!wcam_dev_expose(t)) {"):]
initial=initial[:initial.index("	wcam_sensor_streaming = true;")]
switch=function("wcam_rear_switch_mode_locked")
label=switch[switch.index("switch_fail:"):]
queued=switch[switch.index("\tif (wcam_dev_cap.state != ANNIBALE_CAM_CAPTURE_STREAMING) {"):switch.index("\tconst struct wcam_rear_sensor *s =")]

same=switch[switch.index("\tconst struct wcam_rear_sensor *s ="):switch.index("\t/* Height-changing switch")]
# If the prior copy defines the off register pointer after this branch, the
# isolated fixture can supply a harmless local placeholder. No reg I/O.
if "const struct wcam_reg *off =" not in same:
    same="const struct wcam_reg *off = wcam_dev_regs; (void)off;\n"+same
early=switch[switch.index("\tif (wcam_dev_expose(base)) {"):] if "\tif (wcam_dev_expose(base)) {" in switch else switch[switch.index("\tif (!wcam_dev_expose(base)) {"):]
height=early[:early.index("\twcam_sensor_streaming = true;")]
helpers=function("wcam_dev_invalidate_exposure",True)+ "\n"+function("wcam_dev_exposure_failed_locked",True)
fixture=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#undef bzero
#define bzero(p,n) memset((p),0,(n))
#define ANNIBALE_CAM_CAPTURE_RUNNING 1
#define ANNIBALE_CAM_CAPTURE_HELD 2
#define ANNIBALE_CAM_CAPTURE_NO_PROFILE 3
#define ANNIBALE_CAM_CAPTURE_STREAMING 4
#define ANNIBALE_CAM_CAPTURE_FAILED 5
#define ANNIBALE_CAM_CAPTURE_STOPPED 6
#define ANNIBALE_CAMERA_NO_FOCUS 0xffffffffu
struct wcam_tab {uint32_t init_count,mode_count,on_count,slave;};
struct wcam_reg {uint32_t dummy;};
struct wcam_rear_sensor {uint32_t dummy;};
struct wcam_lyt808_mode_spec {uint32_t width,height,mode,fps_milli;};
static struct wcam_tab back={1,1,1,7},front={1,1,1,7},*wcam_dev_tab=&back,*wcam_back_tab=&back;
static bool wcam_rear_is_tab(const struct wcam_tab *t){return t==wcam_back_tab;}
static struct wcam_reg regs[4],*wcam_dev_regs=regs;
#define WCAM_REAR_SLOT_MAIN_LYT808 0
static struct wcam_rear_sensor wcam_rear_sensors[1];
static bool wcam_dev_abort,wcam_dev_open_flag=true,wcam_dev_prof_active=true,wcam_dev_dma_verified=true;
static bool wcam_rear_vcm_active=true, expose_ok=true, stop_ok=true;
static uint32_t wcam_rear_vcm_pos=9,wcam_pd_ready_flags=7,wcam_pd_frame_flags=7;
static uint32_t wcam_dev_fll=100,wcam_dev_exp_lines=40,wcam_dev_gain=12;
static uint32_t wcam_dev_applied_fll=80,wcam_dev_applied_exp=30,wcam_dev_applied_gain=8,wcam_dev_shown[3][4];
static uint32_t wcam_dev_rear_hw_mode;
static uint32_t wcam_stride,wcam_dma_bytes,wcam_dev_prof_width=640,wcam_dev_prof_height=480,wcam_dev_prof_stride=800;
static struct {uint32_t state,error,flags,width,height,stride,bytes;uint64_t sequence;} wcam_dev_cap={ANNIBALE_CAM_CAPTURE_STREAMING,0,3,1,1,1,1,17};
static unsigned stop_calls,expose_calls,reached,started;
static bool __attribute__((unused)) wcam_dev_stop(const struct wcam_tab *t,const struct wcam_reg *off,bool fifo) {
    assert(t==wcam_dev_tab && off && fifo);stop_calls++;return stop_ok;
}
static bool wcam_dev_expose(const struct wcam_tab *t) {assert(t==wcam_dev_tab);expose_calls++;return expose_ok;}
static bool wcam_dev_held(void) {return wcam_dev_cap.state==ANNIBALE_CAM_CAPTURE_RUNNING || wcam_dev_cap.state==ANNIBALE_CAM_CAPTURE_HELD;}
static uint32_t wcam_dev_out_width(void){return wcam_dev_prof_width;}
static uint32_t wcam_dev_out_height(void){return wcam_dev_prof_height;}
static uint32_t wcam_dev_out_stride(void){return wcam_dev_prof_stride;}
static bool wcam_rear_lyt808_write_delta(const struct wcam_rear_sensor *s,uint8_t sl,
   const struct wcam_lyt808_mode_spec *from,const struct wcam_lyt808_mode_spec *to,bool live,uint32_t exp){
    (void)s;(void)sl;(void)from;(void)to;(void)live;(void)exp;
    expose_calls++;return expose_ok;
}
static void say(const char *fmt,...) {(void)fmt;}
HELPERS
STREAM
static void restart_prefix(void) {
RESTART
}
static void initial_exposure(void) {
    const struct wcam_tab *t=wcam_dev_tab;
    const struct wcam_reg *off=wcam_dev_regs;
    bool rear=t==wcam_back_tab;
INITIAL
    ++started;
}
static int queue_mode(void) {
    const struct wcam_lyt808_mode_spec b={640,360,2,30000}, *to=&b;
    uint32_t new_fll=120,new_exp=50,new_stride=800,new_dma=288000;
QUEUED
    assert(0);return EIO;
}
static int same_geometry(void) {
    const struct wcam_tab *base=wcam_dev_tab;
    const struct wcam_lyt808_mode_spec a={640,480,1,30000},b={640,480,2,60000};
    const struct wcam_lyt808_mode_spec *from=&a,*to=&b;
    uint32_t new_fll=120,new_exp=50;
SAME
    assert(0);return EIO;
SAME_LABEL
}
static int height_exposure(void) {
    const struct wcam_tab *base=wcam_dev_tab;
    const struct wcam_reg *off=wcam_dev_regs;
    const struct wcam_lyt808_mode_spec a={640,480,1,30000},b={640,360,2,30000};
    const struct wcam_lyt808_mode_spec *from=&a,*to=&b;
    (void)off;(void)from;(void)to;
HEIGHT
    ++started;return 0;
HEIGHT_LABEL
}
static void init_shown(void){
    for(unsigned i=0;i<3;i++){
        wcam_dev_shown[i][0]=wcam_dev_applied_fll;
        wcam_dev_shown[i][1]=wcam_dev_applied_exp;
        wcam_dev_shown[i][2]=wcam_dev_applied_gain;
        wcam_dev_shown[i][3]=wcam_rear_vcm_pos;
    }
}
static void assert_invalid(void) {
    assert(!wcam_dev_dma_verified && wcam_dev_cap.error==EIO && wcam_dev_cap.flags==0);
    assert(wcam_pd_ready_flags==0 && wcam_pd_frame_flags==0);
    assert(wcam_dev_cap.state==(stop_ok?ANNIBALE_CAM_CAPTURE_FAILED:ANNIBALE_CAM_CAPTURE_HELD));
    assert(stop_calls==1 && wcam_dev_cap.sequence==17 && !reached && !started);
    assert(!wcam_dev_applied_fll && !wcam_dev_applied_exp && !wcam_dev_applied_gain);
    for(unsigned i=0;i<3;i++)for(unsigned j=0;j<4;j++)assert(wcam_dev_shown[i][j]==0);
}
int main(int argc,char **argv) {
    assert(argc==2);
    init_shown();
    if(!strcmp(argv[1],"stream-failure") || !strcmp(argv[1],"stream-held") || !strcmp(argv[1],"stream-front-failure")) {
        if(!strcmp(argv[1],"stream-front-failure")) wcam_dev_tab=&front;
        expose_ok=false;stop_ok=strcmp(argv[1],"stream-held")!=0;
        wcam_dev_capture_locked();assert_invalid();assert(expose_calls==1);
    } else if(!strcmp(argv[1],"stream-success")) {
        wcam_dev_capture_locked();assert(reached==1 && expose_calls==1 && !stop_calls);
        assert(wcam_dev_applied_fll==100 && wcam_dev_applied_exp==40 && wcam_dev_applied_gain==12);
        assert(wcam_dev_shown[0][1]==40 && wcam_dev_shown[1][1]==30 && wcam_dev_shown[2][1]==30);
        wcam_dev_capture_locked();assert(reached==2 && expose_calls==1 && wcam_dev_shown[2][1]==30);
        wcam_dev_capture_locked();assert(reached==3 && expose_calls==1 && wcam_dev_shown[2][1]==40);
    } else if(!strcmp(argv[1],"restart")) {
        restart_prefix();assert(wcam_dev_cap.state==ANNIBALE_CAM_CAPTURE_RUNNING && !wcam_dev_dma_verified);
        assert(!wcam_dev_applied_fll && !wcam_dev_applied_exp && !wcam_dev_applied_gain);
        assert(wcam_dev_fll==100 && wcam_dev_exp_lines==40 && wcam_dev_gain==12);
        assert(wcam_dev_cap.sequence==17 && wcam_dev_cap.width==640 && wcam_dev_cap.height==480);
    } else if(!strcmp(argv[1],"restart-recover")) {
        expose_ok=false;wcam_dev_capture_locked();assert_invalid();
        expose_ok=true;restart_prefix();initial_exposure();
        assert(started==1 && expose_calls==2 && stop_calls==1 && !wcam_dev_dma_verified);
        assert(wcam_dev_cap.state==ANNIBALE_CAM_CAPTURE_RUNNING && wcam_dev_cap.error==0);
        for(unsigned i=0;i<3;i++){
            assert(wcam_dev_shown[i][0]==100 && wcam_dev_shown[i][1]==40 && wcam_dev_shown[i][2]==12);
        }
    } else if(!strcmp(argv[1],"initial-failure")) {
        restart_prefix();expose_ok=false;initial_exposure();assert_invalid();
    } else if(!strcmp(argv[1],"same-held")) {
        expose_ok=false;stop_ok=false;assert(same_geometry()==EIO);assert_invalid();
    } else if(!strcmp(argv[1],"height-held")) {
        expose_ok=false;stop_ok=false;assert(height_exposure()==EIO);assert_invalid();
    } else if(!strcmp(argv[1],"same-failure")) {
        expose_ok=false;assert(same_geometry()==EIO);assert_invalid();
    } else if(!strcmp(argv[1],"queued-stopped")) {
        wcam_dev_cap.state=ANNIBALE_CAM_CAPTURE_STOPPED;
        assert(queue_mode()==0 && !stop_calls && !expose_calls);
        assert(!wcam_dev_dma_verified && !wcam_dev_cap.flags && !wcam_pd_ready_flags && !wcam_pd_frame_flags);
        assert(wcam_dev_cap.state==ANNIBALE_CAM_CAPTURE_STOPPED && wcam_dev_cap.sequence==17);
        assert(wcam_dev_cap.width==640 && wcam_dev_cap.height==360 && wcam_dev_cap.bytes==288000);
        assert(wcam_stride==800 && wcam_dma_bytes==288000 && !wcam_dev_applied_exp);
        restart_prefix();initial_exposure();
        assert(started==1 && expose_calls==1 && !stop_calls && !wcam_dev_dma_verified);
        assert(wcam_dev_cap.height==360 && wcam_dev_shown[2][1]==50);
    } else if(!strcmp(argv[1],"same-success")) {
        assert(same_geometry()==0 && !stop_calls);
        assert(wcam_dev_applied_fll==120 && wcam_dev_applied_exp==50 && wcam_dev_rear_hw_mode==2);
        assert(!wcam_dev_dma_verified && !wcam_dev_cap.flags && !wcam_pd_ready_flags);
    } else if(!strcmp(argv[1],"height-failure")) {
        expose_ok=false;assert(height_exposure()==EIO);assert_invalid();
    } else if(!strcmp(argv[1],"height-success")) {
        assert(height_exposure()==0 && started==1 && !stop_calls);
        assert(wcam_dev_applied_fll==100 && wcam_dev_applied_exp==40 && wcam_dev_applied_gain==12);
        for(unsigned i=0;i<3;i++)assert(wcam_dev_shown[i][1]==40);
    } else return 2;
    puts("camera local exposure state contract");
    return 0;
}
'''
# The failure label includes the closing brace of the production function.
def label_for(body):
    if "goto switch_fail;" not in body:return ""
    return label[:label.rfind("}")]
# Use non-overlapping sentinel names to avoid substitution collisions.
fixture=fixture.replace("HELPERS",helpers).replace("STREAM\n",stream+"\n").replace("RESTART\n",restart+"\n")
fixture=fixture.replace("INITIAL\n",initial+"\n")
fixture=fixture.replace("QUEUED\n",queued+"\n")
fixture=fixture.replace("SAME_LABEL",label_for(same)).replace("SAME\n",same+"\n")
fixture=fixture.replace("HEIGHT_LABEL",label_for(height)).replace("HEIGHT\n",height+"\n")
cc=os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cc"
cases=("stream-success","stream-failure","stream-front-failure","stream-held","restart","restart-recover","initial-failure","same-held","height-held","queued-stopped","same-success","same-failure","height-success","height-failure")
fails=[]
with tempfile.TemporaryDirectory(prefix="camera-exposure-host-") as tmp:
    path=Path(tmp);src=path/"fixture.c";exe=path/"fixture.exe"
    src.write_text(fixture,encoding="utf-8")
    subprocess.run([cc,"-std=gnu11","-Wall","-Wextra","-Werror","-O2",str(src),"-o",str(exe)],check=True)
    for case in cases:
        p=subprocess.run([str(exe),case],capture_output=True,text=True,timeout=10)
        print(("PASS " if p.returncode==0 else "FAIL ")+case)
        if p.returncode:fails.append(case)
assert not fails,fails
print("PASS: camera local exposure outcome, metadata and recovery contracts")
