"""Ordinary confirmed-slider state from consecutive successful observations.

The source slice consumes synthetic, already-decoded positions. Sensor access,
hardware thresholds, fault recovery and haptic output are never exercised.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

SRC=Path(__file__).resolve().parents[2]/"xnu/files/bsd/dev/annibale/annibale_waffle_trikey.c"
MODEL=r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define ADDR_UP 1
#define ADDR_DOWN 2
#define ANNIBALE_BUTTON_DOWN 100
#define ANNIBALE_BUTTON_ALERT_SLIDER 9
static unsigned trikey_reads,trikey_failed,trikey_changes,records,clicks;
static int trikey_state,trikey_candidate,trikey_seen;
static int position_in,last_position;
static unsigned fail_channel;
static const char *trikey_names[]={"unknown","a","b","c"};
static bool m1120_field(unsigned sensor,int32_t *out){
    if (sensor==fail_channel) return false;
    *out=sensor==ADDR_UP?position_in:0;return true;
}
static int trikey_position(int32_t decoded){ return decoded; }
static int i2c_bus_recover_and_check(void){ assert(0 && "hardware recovery excluded");return 0; }
static void annibale_haptic_click(unsigned n){ (void)n;clicks++; }
static void annibale_touch_post(uint32_t type,uint32_t button,uint32_t pos,uint32_t unused){
    assert(type==ANNIBALE_BUTTON_DOWN && button==ANNIBALE_BUTTON_ALERT_SLIDER && unused==0);
    records++;last_position=(int)pos;
}
static bool observe_once(void) {
    int32_t up,down;
    bool active=false;
"""
CASES=r"""
static bool step(int pos,unsigned fail){
    position_in=pos;fail_channel=fail;return observe_once();
}
static void reset(int confirmed){
    trikey_reads=trikey_failed=trikey_changes=records=clicks=0;
    trikey_state=confirmed;trikey_candidate=trikey_seen=last_position=0;
}
int main(int argc,char **argv) {
    assert(argc==2);
    if (strcmp(argv[1],"normal")==0) {
        reset(0);
        assert(step(1,0) && records==0);
        assert(step(1,0) && records==1 && trikey_state==1 && clicks==0 && last_position==1);
        assert(!step(1,0) && records==1);
        assert(step(3,0) && records==1);
        assert(step(3,0) && records==2 && trikey_state==3 && clicks==1 && last_position==3);
    } else {
        reset(2);
        assert(step(1,0) && records==0);
        assert(!step(1,strcmp(argv[1],"first-field")==0?ADDR_UP:ADDR_DOWN));
        assert(trikey_state==2 && records==0 && clicks==0);
        assert(step(1,0) && records==0 && trikey_state==2);
        assert(step(1,0) && records==1 && trikey_state==1 && clicks==1);
        assert(!step(1,0) && records==1 && clicks==1);
    }
    return 0;
}
"""
class SliderDebounce(unittest.TestCase):
    def test_only_consecutive_valid_observations(self):
        s=SRC.read_text(encoding="utf-8")
        p=s.index("trikey_poll_tick(")
        start=s.index("\ttrikey_reads++;",p)
        end=s.index("\n\tif (active) {",start)
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/"slider-fixture"
            subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror",
                            "-fsanitize=address,undefined","-fno-pie","-no-pie",
                            "-x","c","-","-o",str(exe)],
                           input=MODEL+s[start:end]+"\nreturn active;\n}\n"+CASES,text=True,check=True)
            for name in ("normal","first-field","second-field"):
                with self.subTest(name=name):
                    p=subprocess.run([str(exe),name],capture_output=True,text=True)
                    self.assertEqual(p.returncode,0,p.stderr)
if __name__=="__main__":
    unittest.main(verbosity=2)
