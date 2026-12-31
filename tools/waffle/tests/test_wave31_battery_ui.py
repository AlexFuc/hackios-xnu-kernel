"""Exercise the Settings battery fallback with offline CoreFoundation/IOKit fixtures."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

SRC = Path(__file__).resolve().parents[1] / "userland" / "src" / "waffle_store26.m"


def section(text, start, stop):
    a = text.index(start)
    return text[a:text.index(stop, a)]


MOCK_IOKIT = r'''
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stddef.h>
#include <pthread.h>
#include <time.h>
typedef struct value Value;
typedef struct { const char *key; const Value *value; } Entry;
struct value { int kind; int64_t n; const Entry *entries; };
typedef const Value *CFTypeRef, *CFMutableDictionaryRef, *CFDictionaryRef, *CFNumberRef, *CFBooleanRef, *CFArrayRef;
typedef const char *CFStringRef;
typedef void *CFAllocatorRef;
typedef int kern_return_t, mach_port_t, dispatch_once_t;
#define CFSTR(x) (x)
enum { kCFNumberSInt64Type, kCFNumberIntType, KERN_SUCCESS=0, RTLD_LOCAL=0, RTLD_LAZY=0 };
#define kCFAllocatorDefault NULL
enum { Num=1, Bool, Dict, List };
#define CFNumberGetTypeID() Num
#define CFBooleanGetTypeID() Bool
#define CFDictionaryGetTypeID() Dict
static int CFGetTypeID(CFTypeRef x){return x->kind;}
static int CFBooleanGetValue(CFBooleanRef x){return x->n != 0;}
static int CFNumberGetValue(CFNumberRef v, int t, void *out){
    if (!v || v->kind!=Num) return 0;
    if (t==kCFNumberSInt64Type) *(int64_t *)out=v->n;
    else if (v->n>=INT_MIN && v->n<=INT_MAX) *(int *)out=(int)v->n;
    else return 0;
    return 1;
}
static CFTypeRef CFDictionaryGetValue(CFDictionaryRef d, const char *key){
    if (!d || d->kind!=Dict || !d->entries) return NULL;
    for(const Entry *e=d->entries;e->key;++e) if(!strcmp(e->key,key)) return e->value;
    return NULL;
}
static const Value svc_smart={Num,1,NULL}, svc_generic={Num,2,NULL}, list={List,0,NULL};
static const Value *smart,*generic,*iops;
static unsigned seen, releases, iops_reads, prop_reads;
static int64_t mock_ms = 1000, prop_delay;
static int64_t ws_monotonic_ms(void) { return mock_ms; }
static CFMutableDictionaryRef match(const char *name){
    assert(!strcmp(name,"AppleSmartBattery") || !strcmp(name,"IOPMPowerSource"));
    return !strcmp(name,"AppleSmartBattery") ? &svc_smart : &svc_generic;
}
static uint32_t get(mach_port_t port,CFDictionaryRef selector){
    assert(port==0); ++seen;
    return selector==&svc_smart ? (smart ? 1:0) : (generic ? 2:0);
}
static kern_return_t props(uint32_t h,CFMutableDictionaryRef *out,CFAllocatorRef a,uint32_t f){
    assert((h==1||h==2) && !a && !f); ++prop_reads; mock_ms+=prop_delay; *out=h==1 ? smart:generic; return 0;
}
static kern_return_t release_svc(uint32_t h){assert(h==1||h==2);++releases;return 0;}
static void CFRelease(CFTypeRef v){assert(v);}
static CFTypeRef info(void){++iops_reads; return iops;}
static CFArrayRef sources(CFTypeRef v){assert(v==iops);return &list;}
static int CFArrayGetCount(CFArrayRef x){assert(x==&list);return 1;}
static CFTypeRef CFArrayGetValueAtIndex(CFArrayRef x,int i){assert(x==&list&&!i);return iops;}
static CFDictionaryRef desc(CFTypeRef x,CFTypeRef y){assert(x==iops&&y==iops);return iops;}
static void *dlopen(const char *p,int flags){(void)flags;return (void *)p;}
static void *dlsym(void *h,const char *s){
    assert(h);
    if (!strcmp(s,"IOServiceMatching")) return (void *)match;
    if (!strcmp(s,"IOServiceGetMatchingService")) return (void *)get;
    if (!strcmp(s,"IORegistryEntryCreateCFProperties")) return (void *)props;
    if (!strcmp(s,"IOObjectRelease")) return (void *)release_svc;
    if (!strcmp(s,"IOPSCopyPowerSourcesInfo")) return (void *)info;
    if (!strcmp(s,"IOPSCopyPowerSourcesList")) return (void *)sources;
    if (!strcmp(s,"IOPSGetPowerSourceDescription")) return (void *)desc;
    assert(0); return NULL;
}
'''
CASES = r'''
#define N(x) (&(Value){Num,x,NULL})
#define B(x) (&(Value){Bool,x,NULL})
int main(void) {
    ws_battery_health_t b;
    assert(!ws_bh_cycle_scalar_supported("cycleCount", 'Q'));
    assert(!ws_bh_cycle_scalar_supported("getChargeCycles", 'I'));
    assert(ws_bh_cycle_scalar_supported("batteryCycleCount", 'q'));
    assert(ws_bh_cycle_scalar_supported("maximumCapacityPercent", 'Q'));
    ws_read_live_battery_health(&b);
    assert(seen==2 && !releases && b.cycle_count==-1 && !b.max_capacity_percent);
    assert(b.current_capacity==-1 && b.is_charging==-1 && !b.design_capacity);
    Value life={Dict,0,(Entry[]){{"CycleCount",N(75)},{"MaximumCapacityPercent",N(92)},{NULL,NULL}}};
    Value top={Dict,0,(Entry[]){{"CycleCount",N(0)},{"BatteryData",&life},{"CurrentCapacity",N(0)},
                               {"IsCharging",B(0)},{"DesignCapacity",N(5400)},{NULL,NULL}}};
    smart=&top; generic=&life; seen=releases=prop_reads=iops_reads=0; mock_ms+=250;
    ws_read_live_battery_health(&b);
    assert(seen==1 && releases==1 && prop_reads==1 && iops_reads==0 && b.cycle_count==0 && b.max_capacity_percent==92);
    assert(b.current_capacity==0 && b.is_charging==0 && b.design_capacity==5400);
    int64_t captured=b.sample_wall_sec;
    for(int getter=1;getter<16;++getter) {
        ++mock_ms;
        ws_read_live_battery_health(&b);
        assert(b.sample_wall_sec==captured && b.cycle_count==0);
    }
    assert(seen==1 && prop_reads==1 && iops_reads==0); /* 16 getters, one snapshot */
    Value nested={Dict,0,(Entry[]){{"DesignCapacity",N(5400)},{"NominalChargeCapacity",N(1000)},
                                  {"MaxCapacity",N(90)},{"CycleCount",N(1)},{NULL,NULL}}};
    Value fallback={Dict,0,(Entry[]){{"CycleCount",B(1)},{"BatteryData",&nested},
                                    {"MaximumCapacityPercent",N(350)},{"DesignCapacity",N(INT64_MAX)},{NULL,NULL}}};
    iops=&(Value){Dict,0,(Entry[]){{"Current Capacity",N(62)},{"Is Charging",B(1)},{NULL,NULL}}};
    smart=NULL; generic=&fallback; seen=releases=0; mock_ms+=235;
    ws_read_live_battery_health(&b);
    assert(seen==2 && releases==1 && b.cycle_count==1 && b.max_capacity_percent==19);
    assert(b.raw_max_capacity==0 && b.current_capacity==62 && b.is_charging==1);
    generic=NULL; mock_ms+=250; ws_read_live_battery_health(&b);
    assert(b.current_capacity==62 && !b.max_capacity_percent && b.cycle_count==-1);
    /* Partial I/O snapshot preserves a real zero against another source. */
    Value partial={Dict,0,(Entry[]){{"CurrentCapacity",N(0)}, {NULL,NULL}}};
    smart=&partial; mock_ms+=250; iops_reads=0;
    ws_read_live_battery_health(&b);
    assert(iops_reads==1 && b.current_capacity==0 && b.is_charging==1);
    /* Clock rollback: re-read rather than returning expired data. */
    mock_ms=1; smart=&top; iops_reads=0;
    ws_read_live_battery_health(&b);
    assert(b.cycle_count==0 && iops_reads==0);
    /* Slow reads are not cached. */
    mock_ms+=250; prop_delay=300; prop_reads=0;
    ws_read_live_battery_health(&b); ws_read_live_battery_health(&b);
    assert(prop_reads==2); prop_delay=0;
    assert(ws_compute_battery_health_pct(44,0,0,0)==44);
    assert(ws_compute_battery_health_pct(0,0,5000,0)==0);
    assert(ws_compute_battery_health_pct(0,0,INT_MAX,INT_MAX)==100);
    assert(ws_compute_battery_health_pct(0,0,5292,5400)==98);
    return 0;
}
'''


class TestBatterySnapshot(unittest.TestCase):
    def test_preferences_iokit_reader(self):
        cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            self.skipTest("no host C compiler")
        s = SRC.read_text(encoding="utf-8")
        gate = section(s, "static bool\nws_bh_cycle_scalar_supported", "static void\nws_log_bh_fallback_once")
        pct = section(s, "static int\nws_compute_battery_health_pct(", "\n/*")
        reader = section(s, "typedef struct {\n\tint current_capacity;", "static bool\nws_mach_service_available")
        # Only the platform's dispatch_once/Blocks runtime is substituted: run the
        # real symbol resolver against our local dlsym instead on each invocation.
        self.assertEqual(reader.count("dispatch_once(&onceToken, ^{"), 2)
        reader = reader.replace("dispatch_once(&onceToken, ^{", "(void)onceToken;\n\t{").replace("\n\t});", "\n\t}")
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / ("battery.exe" if os.name == "nt" else "battery")
            subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", str(exe)],
                           input=MOCK_IOKIT + pct + gate + reader + CASES, text=True, check=True)
            subprocess.run([str(exe)], check=True)

    def test_safe_carrier_display(self):
        cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            self.skipTest("no host C compiler")
        code = SRC.with_name("waffle_probe.m").read_text(encoding="utf-8")
        classify = section(code, "static const char *\nprobe_known_carrier_name", "static int\ncmd_carriers(")
        sanitize = section(code, "static bool\nprobe_is_hex_char", "static void\nprobe_dump_tree(")
        harness = "#include <assert.h>\n#include <stdbool.h>\n#include <stddef.h>\n#include <string.h>\n#include <strings.h>\n" + classify + "\n" + sanitize + r"""
int main(void) {
    assert(!strcmp(probe_known_carrier_name(NULL), "not reported"));
    assert(!strcmp(probe_known_carrier_name(""), "not reported"));
    assert(!strcmp(probe_known_carrier_name("cmcc"), "China Mobile"));
    assert(!strcmp(probe_known_carrier_name("CHN-CT"), "China Telecom"));
    assert(!strcmp(probe_known_carrier_name("中国联通"), "China Unicom"));
    assert(!strcmp(probe_known_carrier_name("untrusted service text"), "other"));
    char out[256];
    probe_sanitize_path("/System/Library/Carrier Bundles/iPhone/46000", out, sizeof(out));
    assert(!strcmp(out, "/System/Library/Carrier Bundles/iPhone/46000"));
    probe_sanitize_path("device+carrier+iPhone18,3+ChinaTelecom_USIM_cn+70.0.plist", out, sizeof(out));
    assert(!strcmp(out, "device+carrier+iPhone18,3+ChinaTelecom_USIM_cn+70.0.plist"));
    probe_sanitize_path("/tmp/8986001234567890f123_460001234567890.plist", out, sizeof(out));
    assert(!strcmp(out, "/tmp/[ID]_[ID].plist"));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / ("carrier.exe" if os.name == "nt" else "carrier")
            subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", str(exe)],
                           input=harness.encode("utf-8"), check=True)
            subprocess.run([str(exe)], check=True)

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple's Foundation runtime")
    def test_foundation_reply_with_and_without_telemetry(self):
        s = SRC.read_text(encoding="utf-8")
        typ = section(s, "typedef struct {\n\tint current_capacity;", "static bool\nws_cfdict_read_int")
        builder = section(s, "static NSDictionary *\nws_health_fields", "static NSDictionary *\nws_make_battery_fallback_response")
        harness = "#import <Foundation/Foundation.h>\n#include <assert.h>\n#include <time.h>\n" + typ + builder + r"""
int main(void) { @autoreleasepool {
    ws_battery_health_t b = {.current_capacity=-1, .is_charging=-1, .cycle_count=-1};
    NSDictionary *response = ws_battery_response_for_sample(&b);
    assert([response[@"PLBatteryUIBatteryHealthKey"] count] == 0);
    NSDictionary *hour = response[@"PLBatteryUIGraph24hrs"][@"PLBatteryUIGraphKey"];
    assert([hour[@"PLBatteryUIBatteryLevelsKey"] count] == 0);
    assert(response[@"PLBatteryUILastChargeKey"] == nil);
    b.current_capacity=0; b.cycle_count=0; b.max_capacity_percent=67; b.sample_wall_sec=100;
    response = ws_battery_response_for_sample(&b);
    NSDictionary *health = response[@"PLBatteryUIBatteryHealthKey"];
    assert([health[@"CycleCount"] isEqual:@0] && [health[@"MaximumCapacityPercent"] isEqual:@67]);
    hour = response[@"PLBatteryUIGraph24hrs"][@"PLBatteryUIGraphKey"];
    NSArray *levels = hour[@"PLBatteryUIBatteryLevelsKey"];
    assert(levels.count == 1 && [levels[0][@"PLBatteryUIBatteryLevelsKey"] isEqual:@0]);
    assert(levels[0][@"PLBatteryUIChargingStateKey"] == nil && health[@"DesignCapacity"] == nil);
    assert([levels[0][@"PLBatteryUITimestampKey"] isEqual:@100]);
    NSDictionary *day = response[@"PLBatteryUIGraphDays"][@"PLBatteryUIGraphKey"];
    assert([day[@"PLBatteryUIBatteryLevelsKey"] count] == 0);
    return 0;
}}
"""
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / "battery-reply"
            subprocess.run(["xcrun", "clang", "-fobjc-arc", "-Wall", "-Wextra", "-Werror", "-framework",
                            "Foundation", "-x", "objective-c", "-", "-o", str(exe)],
                           input=harness, text=True, check=True)
            subprocess.run([str(exe)], check=True)

    @unittest.skipUnless(sys.platform == "darwin", "requires Apple's Foundation runtime")
    def test_backend_samples_off_ui_queue_and_preserves_completions(self):
        s = SRC.read_text(encoding="utf-8")
        queue_and_hook = section(s, "static dispatch_queue_t\nws_battery_query_queue", "/* ---- Battery Health UI")
        fixture = r"""
#import <Foundation/Foundation.h>
#include <assert.h>
#include <dispatch/dispatch.h>
#include <stdlib.h>
#include <stdbool.h>
#define WS_LOAD_ORIG(p) (p)
static bool g_is_preferences=true;
static volatile int g_bui_fallback_logged=0;
static bool ws_powerlog_helper_available(void){return false;}
static void ws_log(const char *s){(void)s;}
static const char ui_key=0;
static int serial;
static NSDictionary *ws_make_battery_fallback_response(void) {
    assert(dispatch_get_specific(&ui_key)==NULL);
    return @{@"seq": @(++serial)};
}
"""
        calls = r"""
static int native_calls;
static int completions;
static void native(id self, SEL cmd, id query, void (^cb)(id)){
    (void)self; (void)cmd; (void)query;
    assert(cb==nil);
    ++native_calls;
}
int main(void){ @autoreleasepool {
    dispatch_queue_set_specific(dispatch_get_main_queue(), &ui_key, (void *)&ui_key, NULL);
    orig_bui_query_backend = native;
    SEL cmd=@selector(description);
    hook_bui_query_backend(nil, cmd, nil, nil);
    assert(native_calls==1);
    for(int expected=1;expected<=2;++expected) {
        hook_bui_query_backend(nil, cmd, nil, ^(id response){
            assert(dispatch_get_specific(&ui_key)==&ui_key);
            assert([response[@"seq"] intValue]==expected);
            assert(++completions==expected);
            if (completions==2) exit(0);
        });
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3*NSEC_PER_SEC),
                   dispatch_get_main_queue(), ^{abort();});
    dispatch_main();
}}
"""
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / "battery-async"
            subprocess.run(["xcrun", "clang", "-fobjc-arc", "-fblocks", "-Wall", "-Wextra", "-Werror", "-framework",
                            "Foundation", "-x", "objective-c", "-", "-o", str(exe)],
                           input=fixture + queue_and_hook + calls, text=True, check=True)
            subprocess.run([str(exe)], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
