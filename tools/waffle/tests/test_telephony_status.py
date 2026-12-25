#!/usr/bin/env python3
"""Offline public CT report contract. No live CoreTelephony, network or device."""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
SRC = ROOT / "tools/waffle/userland/src"
PROBE = SRC / "waffle_probe.m"

HARNESS = r"""
#include <assert.h>
#include <string.h>
#include "waffle_telephony_status.h"

int main(void)
{
    struct waffle_telephony_observation o = {0};
    char line[512];
    assert(waffle_telephony_format(&o,line,sizeof(line)));
    assert(strstr(line,"coretelephony=unavailable rat_map=unsupported"));
    assert(strstr(line,"data_service=unsupported data_rat=unavailable"));
    assert(strstr(line,"ims=unverified voice=unverified sms=unverified"));
    assert(!waffle_telephony_observed(&o));
    assert(!waffle_radio_observe(&o,WAFFLE_RAT_LTE));
    o.coretelephony = true;
    o.radio_map = WAFFLE_CT_NOT_REPORTED;
    o.data_service = WAFFLE_CT_NOT_REPORTED;
    assert(waffle_telephony_format(&o,line,sizeof(line)));
    assert(strstr(line,"rat_map=not_reported rat_entries=0"));
    assert(!waffle_telephony_observed(&o));
    o.radio_map = WAFFLE_CT_REPORTED; /* empty map is observation, not failed SIM */
    assert(waffle_telephony_observed(&o));
    assert(waffle_telephony_format(&o,line,sizeof(line)));
    assert(strstr(line,"rat_map=reported rat_entries=0"));
    assert(waffle_radio_observe(&o,WAFFLE_RAT_LTE));
    assert(waffle_radio_observe(&o,WAFFLE_RAT_NRNSA));
    assert(waffle_radio_observe(&o,WAFFLE_RAT_OTHER));
    assert(waffle_radio_observe(&o,WAFFLE_RAT_NOT_REPORTED));
    assert(waffle_radio_observe(&o,WAFFLE_RAT_INVALID));
    assert(o.entries==5);
    o.data_service=waffle_data_sample_state(WAFFLE_CT_REPORTED,WAFFLE_CT_REPORTED,true);
    o.data_rat=WAFFLE_RAT_NRNSA;
    assert(waffle_telephony_format(&o,line,sizeof(line)));
    assert(!strcmp(line,"waffle_probe: telephony schema=1 observation_only=1 coretelephony=available "
        "rat_map=reported rat_entries=5 rat_not_reported=1 rat_invalid=1 rat_other=1 "
        "rat_2g=0 rat_3g=0 rat_lte=1 rat_nr_nsa=1 rat_nr=0 "
        "data_service=reported data_rat=nr_nsa ims=unverified voice=unverified sms=unverified\n"));
    o.data_service=waffle_data_sample_state(WAFFLE_CT_REPORTED,WAFFLE_CT_REPORTED,false);
    assert(waffle_telephony_format(&o,line,sizeof(line)));
    assert(strstr(line,"data_service=changed_during_sample data_rat=unavailable"));
    assert(!strstr(line,"data_rat=nr_nsa"));
    assert(waffle_data_sample_state(WAFFLE_CT_NOT_REPORTED,WAFFLE_CT_REPORTED,false)==WAFFLE_CT_CHANGED);
    assert(waffle_data_sample_state(WAFFLE_CT_NOT_REPORTED,WAFFLE_CT_NOT_REPORTED,true)==WAFFLE_CT_NOT_REPORTED);
    assert(waffle_data_sample_state(WAFFLE_CT_UNSUPPORTED,WAFFLE_CT_REPORTED,false)==WAFFLE_CT_UNSUPPORTED);
    assert(waffle_data_sample_state(WAFFLE_CT_MALFORMED,WAFFLE_CT_REPORTED,false)==WAFFLE_CT_MALFORMED);
    o.radio_map=WAFFLE_CT_MALFORMED;
    o.data_service=WAFFLE_CT_REPORTED;
    assert(waffle_telephony_format(&o,line,sizeof(line)));
    assert(strstr(line,"data_service=reported data_rat=unavailable"));
    assert(!waffle_radio_observe(&o,WAFFLE_RAT_NR));
    o.radio_map=WAFFLE_CT_REPORTED;
    for(unsigned i=o.entries;i<WAFFLE_TELEPHONY_MAX_SERVICES;i++)
        assert(waffle_radio_observe(&o,WAFFLE_RAT_NR));
    assert(!waffle_radio_observe(&o,WAFFLE_RAT_NR));
    assert(o.entries==WAFFLE_TELEPHONY_MAX_SERVICES);
    assert(!waffle_telephony_format(&o,line,8));
    assert(!waffle_telephony_format(&o,NULL,0));
    unsigned nr=0,nsa=0,lte=0;
    for(size_t i=0;i<sizeof(waffle_ct_symbols)/sizeof(waffle_ct_symbols[0]);i++){
        const struct waffle_rat_symbol *s=&waffle_ct_symbols[i];
        assert(!strncmp(s->symbol,"CTRadioAccessTechnology",strlen("CTRadioAccessTechnology")));
        if(!strcmp(s->symbol,"CTRadioAccessTechnologyNR")){
            assert(s->rat==WAFFLE_RAT_NR);nr++;
        }else if(!strcmp(s->symbol,"CTRadioAccessTechnologyNRNSA")){
            assert(s->rat==WAFFLE_RAT_NRNSA);nsa++;
        }else if(!strcmp(s->symbol,"CTRadioAccessTechnologyLTE")){
            assert(s->rat==WAFFLE_RAT_LTE);lte++;
        }
    }
    assert(nr==1&&nsa==1&&lte==1);
    puts("PASS: fixed-output RAT/data observation, unsupported/empty/malformed, data-change, bounds and no service claims");
    return 0;
}
"""

class TelephonyStatusTests(unittest.TestCase):
    def test_formatter_and_races(self):
        with tempfile.TemporaryDirectory(prefix="waffle-telephony-offline-") as temp:
            p=Path(temp)
            source=p/"fixture.c";binary=p/"fixture"
            source.write_text(HARNESS,encoding="utf-8")
            subprocess.run(["clang","-std=c11","-O1","-g","-Wall","-Wextra","-Werror",
                            "-fsanitize=address,undefined","-fno-omit-frame-pointer",
                            "-I",str(SRC),str(source),"-o",str(binary)],check=True)
            subprocess.run([str(binary)],check=True,
              env={**os.environ,"ASAN_OPTIONS":"halt_on_error=1","UBSAN_OPTIONS":"halt_on_error=1"})

    def test_probe_has_only_public_observation(self):
        text=PROBE.read_text(encoding="utf-8")
        block=text[text.index("static enum waffle_ct_rat\nprobe_telephony_rat"):
                   text.index("static int\ncmd_video(")]
        self.assertEqual(set(re.findall(r'sel_registerName\("([^"]+)"\)',block)),
                         {"dataServiceIdentifier","serviceCurrentRadioAccessTechnology"})
        for forbidden in ("CTCall","callID","carrierName","mobileCountryCode","mobileNetworkCode",
                          "serviceSubscriberCellularProviders","MessageUI","SMS_SEND","VOICE_CMD",
                          "ioctl(",'open("/dev',"sysctlbyname(","NSLog(","printf("):
            self.assertNotIn(forbidden,block)
        self.assertIn("CFEqual((__bridge CFStringRef)value, *slot)", block)
        self.assertIn("waffle_data_sample_state(before, after",block)
        self.assertIn("[first isEqualToString:last]",block)
        self.assertIn("waffle_telephony_format(&o, line, sizeof(line))",block)
        self.assertIn("fputs(line, stdout)",block)
        self.assertIn('strcmp(argv[1], "telephony") == 0) return cmd_telephony()',text)
        self.assertIn('strcmp(argv[1], "carriers") == 0) return cmd_carriers()',text)

if __name__ == "__main__":
    unittest.main(verbosity=2)
