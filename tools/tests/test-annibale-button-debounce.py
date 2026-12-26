"""Pure ordinary button debounce and known-rest observation semantics.

Only the project-owned button state/normal observation helpers are run against
fake decoded states/read errors. No device/interrupt setup, pin thresholds,
power/boot action, security-sensitive gesture or real button event is performed.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

SRC=Path(__file__).resolve().parents[2]/"xnu/files/bsd/dev/annibale/annibale_buttons.c"
STUBS=r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#define ANNIBALE_BUTTON_LOCK 1
#define ANNIBALE_BUTTON_VOLUME_UP 2
#define ANNIBALE_BUTTON_VOLUME_DOWN 3
#define ANNIBALE_BUTTON_DOWN 100
#define ANNIBALE_BUTTON_UP 101
#define NSEC_PER_MSEC 1000000ull
#define PON_KPDPWR 1
#define PON_RESIN 2
#define GPIO_LEVEL 4
#define REG_RT_STATUS 0
struct peripheral { const char *name; };
static struct peripheral pon={"synthetic-pon"},pin={"synthetic-pin"};
static unsigned pon_bits,pin_bits;
static bool fail_pon,fail_pin;
static uint64_t now;
static uint32_t events,last_type,last_record;
static uint64_t mach_absolute_time(void){return ++now * NSEC_PER_MSEC;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *v){*v=t;}
static void now_text(char *text,size_t cap,uint64_t v){snprintf(text,cap,"%lu",(unsigned long)v);}
static const char *spmi_read(const struct peripheral *p,uint8_t reg,uint8_t *v,uint32_t n){
    assert(reg==REG_RT_STATUS && n==1);
    if ((p==&pon&&fail_pon)||(p==&pin&&fail_pin))return "synthetic failure";
    *v=(uint8_t)(p==&pon?pon_bits:pin_bits);return NULL;
}
static void annibale_touch_post(uint32_t type,uint32_t record,uint32_t a,uint32_t b){
    assert(a==0 && b==0);events++;last_type=type;last_record=record;
}
"""
CASES=r"""
static void reset(void){
    power=(struct button){.name="synthetic-1",.record=ANNIBALE_BUTTON_LOCK,.usable=true,.live=true};
    volume_up=(struct button){.name="synthetic-2",.record=ANNIBALE_BUTTON_VOLUME_UP,.usable=true,.live=true};
    volume_down=(struct button){.name="synthetic-3",.record=ANNIBALE_BUTTON_VOLUME_DOWN,.usable=true,.live=true};
    pon_bits=0;pin_bits=GPIO_LEVEL;fail_pon=fail_pin=false;events=0;
    buttons_poll();
}
int main(int argc,char **argv){
    assert(argc==2);
    reset();
    if(strcmp(argv[1],"normal")==0){
        pon_bits=PON_KPDPWR;buttons_poll();assert(events==0);
        buttons_poll();assert(events==1&&last_type==ANNIBALE_BUTTON_DOWN&&power.down);
        buttons_poll();assert(events==1);
        pon_bits=0;buttons_poll();assert(events==1);
        buttons_poll();assert(events==2&&last_type==ANNIBALE_BUTTON_UP&&!power.down);
    } else if(strcmp(argv[1],"failed-down")==0){
        pon_bits=PON_KPDPWR;buttons_poll();assert(events==0);
        fail_pon=true;buttons_poll();assert(events==0);
        fail_pon=false;buttons_poll();assert(events==0&&!power.down);
        buttons_poll();assert(events==1&&last_record==ANNIBALE_BUTTON_LOCK&&power.down);
    } else if(strcmp(argv[1],"failed-up")==0){
        pin_bits=0;buttons_poll();buttons_poll();assert(events==1&&volume_up.down);
        pin_bits=GPIO_LEVEL;buttons_poll();assert(events==1);
        fail_pin=true;buttons_poll();assert(events==1);
        fail_pin=false;buttons_poll();assert(events==1&&volume_up.down);
        buttons_poll();assert(events==2&&last_record==ANNIBALE_BUTTON_VOLUME_UP&&!volume_up.down);
    } else if(strcmp(argv[1],"initial-held")==0){
        power.last=true;power.live=false;power.down=false;
        buttons_poll();assert(!power.live);
        fail_pon=true;buttons_poll();assert(!power.live);
        fail_pon=false;buttons_poll();assert(!power.live&&events==0);
        buttons_poll();assert(power.live&&events==0);
        pon_bits=PON_KPDPWR;buttons_poll();buttons_poll();assert(events==1&&power.down);
    } else if(strcmp(argv[1],"after-log-cap")==0){
        fail_pon=true;for(unsigned i=0;i<12;i++)buttons_poll();
        fail_pon=false;buttons_poll();buttons_poll();
        pon_bits=PON_KPDPWR;buttons_poll();assert(events==0);
        fail_pon=true;buttons_poll();
        fail_pon=false;buttons_poll();assert(events==0);
        buttons_poll();assert(events==1&&power.down);
    } else {
        assert(button_rests(&power)&&button_rests(&volume_up)&&button_rests(&volume_down));
        fail_pon=true;buttons_poll();assert(events==0);
        assert(!button_rests(&power)&&!button_rests(&volume_down)&&button_rests(&volume_up));
        fail_pon=false;buttons_poll();assert(!button_rests(&power));
        buttons_poll();assert(button_rests(&power)&&button_rests(&volume_down));
    }
    return 0;
}
"""
def find_function(s, marker):
    start=s.index(marker)
    return s[start:s.index("\n}\n",start)+3]
class ButtonDebounce(unittest.TestCase):
    def test_failed_observation_interrupts_confirmation(self):
        s=SRC.read_text(encoding="utf-8")
        struct=s[s.index("static struct button {"):s.index("/* \"12.345")]
        source=STUBS+struct+"".join(find_function(s,m) for m in (
            "static void\nbutton_look(","static void\nbuttons_poll(","static bool\nbutton_rests("))+CASES
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/"buttons-fixture"
            subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror",
                            "-fsanitize=address,undefined","-fno-pie","-no-pie",
                            "-x","c","-","-o",str(exe)],
                           input=source,text=True,check=True)
            for mode in ("normal","failed-down","failed-up","initial-held","rest","after-log-cap"):
                with self.subTest(mode=mode):
                    r=subprocess.run([str(exe),mode],capture_output=True,text=True)
                    self.assertEqual(r.returncode,0,r.stderr)
if __name__=="__main__":
    unittest.main(verbosity=2)
