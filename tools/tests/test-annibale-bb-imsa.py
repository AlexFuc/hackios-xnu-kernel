#!/usr/bin/env python3
"""Offline parser test for real, read-only IMS Application Service observations."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/annibale"

SOURCE = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "annibale_bb_imsa_observe.h"

static uint32_t sdu(uint8_t *out, unsigned type, unsigned msg, const uint8_t *tlv, uint32_t len) {
    out[0]=type;bbq_wr16(out+1,1);bbq_wr16(out+3,msg);bbq_wr16(out+5,len);
    if(len)memcpy(out+7,tlv,len);
    return len+7;
}
static enum bb_imsa_outcome check(unsigned type,unsigned msg,const uint8_t *tlv,uint32_t len,struct bb_imsa_observation *o) {
    uint8_t frame[256],before[256];uint32_t n=sdu(frame,type,msg,tlv,len);
    memcpy(before,frame,n);
    enum bb_imsa_outcome got=bb_imsa_observe(frame,n,o);
    assert(!memcmp(before,frame,n));
    return got;
}
int main(void) {
    struct bb_imsa_observation o;
    static const uint8_t registration[]={2,4,0,0,0,0,0,0x12,4,0,2,0,0,0};
    static const uint8_t partial[]={0x11,4,0,3,0,0,0};
    static const uint8_t denied[]={0x11,4,0,0,0,0,0,0x10,2,0,0x93,1};
    static const uint8_t services[]={2,4,0,0,0,0,0,0x10,4,0,0,0,0,0,0x11,4,0,1,0,0,0};
    static const uint8_t avail[]={0x10,4,0,2,0,0,0,0x11,4,0,0,0,0,0};
    static const uint8_t only_success[]={2,4,0,0,0,0,0};
    static const uint8_t failed[]={2,4,0,1,0,74,0,0x12,4,0,2,0,0,0};
    static const uint8_t contradiction[]={2,4,0,0,0,74,0,0x12,4,0,2,0,0,0};
    static const uint8_t duplicate[]={2,4,0,0,0,0,0,0x12,4,0,2,0,0,0,0x12,4,0,0,0,0,0};
    static const uint8_t bad_width[]={2,4,0,0,0,0,0,0x12,1,0,2};
    static const uint8_t unknown[]={2,4,0,0,0,0,0,0x12,4,0,255,0,0,0};
    static const uint8_t missing_result[]={0x12,4,0,2,0,0,0};
    assert(check(BBQ_RESPONSE,0x20,registration,sizeof(registration),&o)==BB_IMSA_OBSERVED);
    assert(o.kind==BB_IMSA_REGISTRATION&&o.registration==2&&o.sms==-1&&o.voice==-1);
    assert(check(BBQ_INDICATION,0x23,partial,sizeof(partial),&o)==BB_IMSA_OBSERVED&&o.registration==3&&o.registration_error==-1);
    assert(check(BBQ_INDICATION,0x23,denied,sizeof(denied),&o)==BB_IMSA_OBSERVED&&o.registration==0&&o.registration_error==403);
    assert(check(BBQ_RESPONSE,0x21,services,sizeof(services),&o)==BB_IMSA_OBSERVED);
    assert(o.kind==BB_IMSA_SERVICES&&o.registration==-1&&o.sms==0&&o.voice==1);
    assert(check(BBQ_INDICATION,0x24,avail,sizeof(avail),&o)==BB_IMSA_OBSERVED&&o.sms==2&&o.voice==0);
    assert(check(BBQ_RESPONSE,0x20,only_success,sizeof(only_success),&o)==BB_IMSA_OBSERVED&&o.registration==-1);
    assert(check(BBQ_RESPONSE,0x20,unknown,sizeof(unknown),&o)==BB_IMSA_OBSERVED&&o.registration==-1);
    assert(check(BBQ_RESPONSE,0x20,failed,sizeof(failed),&o)==BB_IMSA_ERROR&&o.qmi_error==74&&o.registration==-1&&o.registration_error==-1);
    struct bb_imsa_observation saved=o;
    assert(check(BBQ_RESPONSE,0x20,contradiction,sizeof(contradiction),&o)==BB_IMSA_INVALID);
    assert(check(BBQ_RESPONSE,0x20,duplicate,sizeof(duplicate),&o)==BB_IMSA_INVALID);
    assert(check(BBQ_RESPONSE,0x20,bad_width,sizeof(bad_width),&o)==BB_IMSA_INVALID);
    assert(check(BBQ_RESPONSE,0x20,missing_result,sizeof(missing_result),&o)==BB_IMSA_INVALID);
    assert(o.kind==saved.kind&&o.registration==saved.registration&&o.qmi_error==saved.qmi_error);
    assert(check(BBQ_REQUEST,0x20,registration,sizeof(registration),&o)==BB_IMSA_IGNORED);
    assert(check(BBQ_RESPONSE,0x22,only_success,sizeof(only_success),&o)==BB_IMSA_IGNORED);
    uint8_t frame[128];unsigned n=sdu(frame,BBQ_RESPONSE,0x20,registration,sizeof(registration));
    for(unsigned i=0;i<n;i++)assert(bb_imsa_observe(frame,i,&o)==BB_IMSA_INVALID);
    /* Entire envelope valid, extra unknown TLV ignored and never copied.
       This checks a synthetic arbitrary field, not any real subscriber data. */
    static const uint8_t extra[]={2,4,0,0,0,0,0,0x13,4,0,1,2,3,4};
    assert(check(BBQ_RESPONSE,0x20,extra,sizeof(extra),&o)==BB_IMSA_OBSERVED&&o.registration==-1);
    puts("PASS: genuine IMSA response/indication status, absent/unknown/error, malformed/duplicate, read-only bytes");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as d:
    path=Path(d)
    src=path/"test.c"
    src.write_text(SOURCE)
    for cc,language,std in (("clang","c","c11"),("clang++","c++","c++17")):
        binary=path/"test"
        subprocess.run([cc,"-x",language,"-std="+std,"-O1","-g","-Wall","-Wextra","-Werror",
                        "-fsanitize=address,undefined","-fno-sanitize-recover=all","-I",str(DEV),str(src),"-o",str(binary)],check=True)
        subprocess.run([str(binary)],check=True)
