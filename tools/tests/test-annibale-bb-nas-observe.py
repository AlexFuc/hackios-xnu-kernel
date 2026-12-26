#!/usr/bin/env python3
"""Strict passive NAS/WMS observation parser: C11, C++17 and ASan/UBSan."""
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
#include "annibale_bb_nas_observe.h"
#include "annibale_bb_wms_observe.h"
static uint32_t sdu(uint8_t *out, unsigned type, unsigned msg, const uint8_t *tlv, uint32_t len) {
    out[0]=type;bbq_wr16(out+1,1);bbq_wr16(out+3,msg);bbq_wr16(out+5,len);
    if(len)memcpy(out+7,tlv,len);return len+7;
}
static enum bb_nas_obs_result check(unsigned type,unsigned msg,const uint8_t *tlv,uint32_t len,struct bb_nas_observation *o) {
    uint8_t frame[256],before[256];uint32_t n=sdu(frame,type,msg,tlv,len);
    memcpy(before,frame,n);enum bb_nas_obs_result got=bb_nas_observe(frame,n,o);
    assert(!memcmp(before,frame,n));return got;
}
static enum bb_wms_ctl_event ctl(unsigned type,unsigned msg,const uint8_t *tlv,uint32_t len) {
    uint8_t frame[128],before[128];uint32_t n=sdu(frame,type,msg,tlv,len);memcpy(before,frame,n);
    enum bb_wms_ctl_event e=bb_wms_control_observe(frame,n);assert(!memcmp(before,frame,n));return e;
}
int main(void) {
    struct bb_nas_observation o;
    static const uint8_t sig[]={2,4,0,0,0,0,0,0x14,6,0,0,0,0xa6,0xff,0,0,0x17,4,0,0xb7,0xff,0,0};
    static const uint8_t sig_only[]={0x17,4,0,0xc4,0xff,0,0};
    static const uint8_t reserved[]={0x17,4,0,0xff,0x7f,0,0};
    static const uint8_t sig_duplicate[]={0x17,4,0,0xb7,0xff,0,0,0x17,4,0,0xb7,0xff,0,0};
    static const uint8_t success[]={2,4,0,0,0,0,0};
    static const uint8_t failed[]={2,4,0,1,0,74,0,0x17,4,0,0xb7,0xff,0,0};
    static const uint8_t contradiction[]={2,4,0,0,0,74,0};
    static const uint8_t sys[]={2,4,0,0,0,0,0,0x14,3,0,0,0,0,0x4a,3,0,2,2,1,0x18,2,0,0,3,0x4b,3,0,1,2,9,0x21,1,0,0,0x29,1,0,1,0x58,1,0,0};
    static const uint8_t sys_ind[]={0x4c,3,0,2,2,1,0x4d,3,0,1,2,9,0x5a,1,0,1};
    static const uint8_t sys_duplicate[]={0x4c,3,0,2,2,1,0x4c,3,0,2,2,1};
    static const uint8_t pref[]={2,4,0,0,0,0,0,0x10,9,0,0x0c,3,0,0,0,0,0,0,0};
    static const uint8_t pref_ind[]={1,9,0,0,0xfdu,0,0,0,0,0,0,0};
    assert(check(BBQ_RESPONSE,0x4f,sig,sizeof(sig),&o)==BB_NAS_OBS_OK&&o.lte_rsrp==-90&&o.nr_rsrp==-73);
    assert(check(BBQ_INDICATION,0x51,sig_only,sizeof(sig_only),&o)==BB_NAS_OBS_OK&&o.lte_rsrp==BB_NAS_RSRP_UNKNOWN&&o.nr_rsrp==-60);
    assert(check(BBQ_INDICATION,0x51,reserved,sizeof(reserved),&o)==BB_NAS_OBS_OK&&o.nr_rsrp==BB_NAS_RSRP_UNKNOWN);
    assert(check(BBQ_RESPONSE,0x4f,success,sizeof(success),&o)==BB_NAS_OBS_OK&&o.nr_rsrp==BB_NAS_RSRP_UNKNOWN);
    assert(check(BBQ_RESPONSE,0x4f,failed,sizeof(failed),&o)==BB_NAS_OBS_ERROR&&o.qmi_error==74&&o.nr_rsrp==BB_NAS_RSRP_UNKNOWN);
    assert(check(BBQ_RESPONSE,0x4f,contradiction,sizeof(contradiction),&o)==BB_NAS_OBS_INVALID);
    assert(check(BBQ_RESPONSE,0x4f,sig_only,sizeof(sig_only),&o)==BB_NAS_OBS_INVALID);
    assert(check(BBQ_INDICATION,0x51,sig_duplicate,sizeof(sig_duplicate),&o)==BB_NAS_OBS_INVALID);
    assert(check(BBQ_RESPONSE,0x4d,sys,sizeof(sys),&o)==BB_NAS_OBS_OK&&o.lte_service==0&&o.nr_service==2&&o.lte_domain==-1&&o.nr_domain==2&&o.lte_voice_raw==0&&o.ims_voice_raw==1&&o.nr_vendor_bit_raw==0);
    assert(check(BBQ_INDICATION,0x4e,sys_ind,sizeof(sys_ind),&o)==BB_NAS_OBS_OK&&o.nr_service==2&&o.nr_domain==2&&o.nr_vendor_bit_raw==1&&o.ims_voice_raw==-1);
    assert(check(BBQ_INDICATION,0x4e,sys_duplicate,sizeof(sys_duplicate),&o)==BB_NAS_OBS_INVALID);
    assert(check(BBQ_RESPONSE,0x73,pref,sizeof(pref),&o)==BB_NAS_OBS_OK&&o.pref_mode_raw==12&&o.pref_low2_raw==3);
    assert(check(BBQ_INDICATION,0x74,pref_ind,sizeof(pref_ind),&o)==BB_NAS_OBS_OK&&o.pref_mode_raw==0&&o.pref_low2_raw==1);
    assert(check(BBQ_REQUEST,0x4f,success,sizeof(success),&o)==BB_NAS_OBS_IGNORED);
    uint8_t frame[128];unsigned n=sdu(frame,BBQ_RESPONSE,0x4f,sig,sizeof(sig));
    for (unsigned i=0;i<n;i++)assert(bb_nas_observe(frame,i,&o)==(i<7?BB_NAS_OBS_IGNORED:BB_NAS_OBS_INVALID));
    assert(bb_nas_observe(frame,n,&o)==BB_NAS_OBS_OK);
    const uint8_t on[]={0x11,1,0,1}, off[]={0x11,1,0,0}, other[]={0x10,1,0,1}, bad[]={0x11,1,0,2}, dup[]={0x11,1,0,1,0x11,1,0,0};
    assert(ctl(BBQ_REQUEST,0x4a,NULL,0)==BB_WMS_CTL_GET);
    assert(ctl(BBQ_REQUEST,0x4a,on,sizeof(on))==BB_WMS_CTL_INVALID);
    assert(ctl(BBQ_REQUEST,0x47,on,sizeof(on))==BB_WMS_CTL_IND_ENABLE);
    assert(ctl(BBQ_REQUEST,0x47,off,sizeof(off))==BB_WMS_CTL_IND_DISABLE);
    assert(ctl(BBQ_REQUEST,0x47,other,sizeof(other))==BB_WMS_CTL_IND_ABSENT);
    assert(ctl(BBQ_REQUEST,0x47,bad,sizeof(bad))==BB_WMS_CTL_INVALID);
    assert(ctl(BBQ_REQUEST,0x47,dup,sizeof(dup))==BB_WMS_CTL_INVALID);
    assert(ctl(BBQ_RESPONSE,0x47,success,sizeof(success))==BB_WMS_CTL_IND_ACK_OK);
    assert(ctl(BBQ_RESPONSE,0x47,failed,sizeof(failed))==BB_WMS_CTL_IND_ACK_ERROR);
    assert(ctl(BBQ_RESPONSE,0x47,contradiction,sizeof(contradiction))==BB_WMS_CTL_INVALID);
    assert(ctl(BBQ_RESPONSE,0x4a,success,sizeof(success))==BB_WMS_CTL_COUNT);
    puts("NAS read-only raw signal/domain/pref and WMS control parser: PASS");return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    path=Path(d); src=path/"test.c"; src.write_text(SOURCE)
    for cc,language,std in (("clang","c","c11"),("clang++","c++","c++17")):
        binary=path/"test"
        subprocess.run([cc,"-x",language,"-std="+std,"-O1","-g","-Wall","-Wextra","-Werror","-fsanitize=address,undefined","-fno-sanitize-recover=all","-I",str(DEV),str(src),"-o",str(binary)],check=True)
        subprocess.run([str(binary)],check=True)
