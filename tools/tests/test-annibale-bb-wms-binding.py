#!/usr/bin/env python3
"""C11/C++17 sanitizer tests for passive WMS client-generation correlation."""
from pathlib import Path
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[2]
DEV=ROOT/'xnu/files/bsd/dev/annibale'
SOURCE=r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "annibale_bb_wms_binding.h"
static uint32_t sdu(uint8_t *o,uint8_t type,uint16_t txn,uint16_t msg,const uint8_t *tlv,uint32_t n){
    o[0]=type;bbq_wr16(o+1,txn);bbq_wr16(o+3,msg);bbq_wr16(o+5,n);if(n)memcpy(o+7,tlv,n);return n+7;
}
static enum bb_wms_assoc_parse parse(uint8_t t,uint16_t txn,uint16_t m,const uint8_t *tlv,uint32_t len,struct bb_wms_assoc_event *o){
    uint8_t f[128],before[128];uint32_t n=sdu(f,t,txn,m,tlv,len);memcpy(before,f,n);
    enum bb_wms_assoc_parse p=bb_wms_assoc_parse_event(f,n,o);assert(!memcmp(f,before,n));return p;
}
static void begin(struct bb_wms_assoc_state *s,uint16_t txn,uint16_t m,const uint8_t *v,uint32_t n,bool wanted){
    struct bb_wms_assoc_event e;enum bb_wms_assoc_parse p=parse(BBQ_REQUEST,txn,m,v,n,&e);
    assert(p==BB_WMS_ASSOC_VALID);assert(bb_wms_assoc_begin(s,&e,p)==wanted);
}
static void finish(struct bb_wms_assoc_state *s,uint8_t t,uint16_t txn,uint16_t m,const uint8_t *v,uint32_t n,bool late,bool wanted){
    struct bb_wms_assoc_event e;enum bb_wms_assoc_parse p=parse(t,txn,m,v,n,&e);
    assert(p!=BB_WMS_ASSOC_IGNORED);assert(bb_wms_assoc_finish(s,&e,p,42,late)==wanted);
}
int main(void){
    static const uint8_t bind0[]={1,1,0,0},bind1[]={1,1,0,1},badbind[]={1,4,0,1,0,0,0},dupb[]={1,1,0,0,1,1,0,1};
    static const uint8_t ok[]={2,4,0,0,0,0,0},err[]={2,4,0,1,0,0x35,0},contradict[]={2,4,0,0,0,0x35,0};
    static const uint8_t get0[]={2,4,0,0,0,0,0,0x10,1,0,0};
    static const uint8_t ready0[]={2,4,0,0,0,0,0,0x11,4,0,0,0,0,0},ready1[]={2,4,0,0,0,0,0,0x11,4,0,1,0,0,0};
    static const uint8_t ready_unknown[]={2,4,0,0,0,0,0,0x11,4,0,9,0,0,0};
    static const uint8_t ready_bad[]={2,4,0,0,0,0,0,0x11,1,0,1};
    static const uint8_t ready_ind[]={1,4,0,4,0,0,0},layer1[]={2,4,0,0,0,0,0,0x10,1,0,1},layer0[]={1,1,0,0};
    struct bb_wms_assoc_event e;
    assert(parse(BBQ_REQUEST,1,0x4c,bind0,sizeof(bind0),&e)==BB_WMS_ASSOC_VALID&&e.value==0&&e.kind==BB_WMS_BIND_SET);
    assert(parse(BBQ_REQUEST,1,0x4c,badbind,sizeof(badbind),&e)==BB_WMS_ASSOC_INVALID&&e.value==-1);
    assert(parse(BBQ_REQUEST,1,0x4c,dupb,sizeof(dupb),&e)==BB_WMS_ASSOC_INVALID&&e.value==-1);
    assert(parse(BBQ_RESPONSE,1,0x4c,contradict,sizeof(contradict),&e)==BB_WMS_ASSOC_INVALID);
    assert(parse(BBQ_RESPONSE,1,0x5c,ready_unknown,sizeof(ready_unknown),&e)==BB_WMS_ASSOC_VALID&&e.value==-1);
    assert(parse(BBQ_RESPONSE,1,0x5c,ready_bad,sizeof(ready_bad),&e)==BB_WMS_ASSOC_INVALID);
    assert(parse(BBQ_RESPONSE,1,0x5c,err,sizeof(err),&e)==BB_WMS_ASSOC_ERROR&&e.value==-1);
    assert(parse(BBQ_RESPONSE,1,0x5c,ok,sizeof(ok),&e)==BB_WMS_ASSOC_VALID&&e.value==-1);
    assert(parse(BBQ_RESPONSE,1,0x20,ok,sizeof(ok),&e)==BB_WMS_ASSOC_IGNORED);
    uint8_t f[64];unsigned n=sdu(f,BBQ_RESPONSE,1,0x5c,ready1,sizeof(ready1));
    for(unsigned i=0;i<n;i++)assert(bb_wms_assoc_parse_event(f,i,&e)==(i<7?BB_WMS_ASSOC_IGNORED:BB_WMS_ASSOC_INVALID));
    struct bb_wms_assoc_state s;memset(&s,0,sizeof(s));bb_wms_assoc_generation(&s,7);
    assert(bb_wms_assoc_group(&s)==BB_WMS_SUB_UNKNOWN&&s.ready==-1&&s.layer==-1);
    begin(&s,10,0x4c,bind1,sizeof(bind1),true);
    assert(bb_wms_assoc_group(&s)==BB_WMS_SUB_UNKNOWN);
    finish(&s,BBQ_RESPONSE,11,0x4c,ok,sizeof(ok),false,false);assert(s.sub==-1&&s.pending[BB_WMS_BIND_SET].pending);
    finish(&s,BBQ_RESPONSE,10,0x4c,ok,sizeof(ok),false,true);assert(bb_wms_assoc_group(&s)==1&&s.bind_at==42);
    begin(&s,12,0x5c,NULL,0,true);finish(&s,BBQ_RESPONSE,12,0x5c,ready0,sizeof(ready0),false,true);assert(s.ready==0);
    begin(&s,13,0x48,NULL,0,true);finish(&s,BBQ_RESPONSE,13,0x48,layer1,sizeof(layer1),false,true);assert(s.layer==1);
    finish(&s,BBQ_INDICATION,0,0x5d,ready_ind,sizeof(ready_ind),false,true);assert(s.ready==4);
    finish(&s,BBQ_INDICATION,0,0x49,layer0,sizeof(layer0),false,true);assert(s.layer==0);
    bool tracked=false,matched=false;
    assert(bb_wms_assoc_raw_begin(&s,31,bb_wms_assoc_group(&s),&tracked)==1&&tracked);
    begin(&s,14,0x5c,NULL,0,true);/* status query predates rebind */
    begin(&s,15,0x4c,bind0,sizeof(bind0),true);assert(s.ready==-1&&s.layer==-1&&bb_wms_assoc_group(&s)==BB_WMS_SUB_UNKNOWN);
    finish(&s,BBQ_RESPONSE,14,0x5c,ready1,sizeof(ready1),false,false);assert(s.ready==-1);
    finish(&s,BBQ_RESPONSE,15,0x4c,ok,sizeof(ok),false,true);assert(bb_wms_assoc_group(&s)==0);
    assert(bb_wms_assoc_raw_finish(&s,31,false,&matched)==1&&matched);/* prior binding, not current */
    begin(&s,16,0x58,NULL,0,true);finish(&s,BBQ_RESPONSE,16,0x58,get0,sizeof(get0),false,true);assert(bb_wms_assoc_group(&s)==0);
    begin(&s,17,0x5c,NULL,0,true);finish(&s,BBQ_RESPONSE,17,0x5c,ready1,sizeof(ready1),true,false);assert(s.ready==-1);
    begin(&s,18,0x5c,NULL,0,true);finish(&s,BBQ_RESPONSE,18,0x5c,ready1,sizeof(ready1),false,true);assert(s.ready==1);
    begin(&s,19,0x4c,bind1,sizeof(bind1),true);begin(&s,20,0x4c,bind0,sizeof(bind0),false);
    finish(&s,BBQ_RESPONSE,19,0x4c,ok,sizeof(ok),false,false);finish(&s,BBQ_RESPONSE,20,0x4c,ok,sizeof(ok),false,false);
    assert(bb_wms_assoc_group(&s)==BB_WMS_SUB_UNKNOWN&&!bb_wms_assoc_stable(&s));
    bb_wms_assoc_generation(&s,8);assert(bb_wms_assoc_group(&s)==BB_WMS_SUB_UNKNOWN&&bb_wms_assoc_stable(&s));
    begin(&s,19,0x4c,bind1,sizeof(bind1),true);finish(&s,BBQ_RESPONSE,19,0x4c,ok,sizeof(ok),false,true);assert(s.sub==1);
    begin(&s,20,0x5c,NULL,0,true);begin(&s,21,0x5c,NULL,0,false);
    finish(&s,BBQ_RESPONSE,20,0x5c,ready1,sizeof(ready1),false,false);finish(&s,BBQ_RESPONSE,21,0x5c,ready1,sizeof(ready1),false,false);assert(s.ready==-1);
    assert(bb_wms_assoc_raw_begin(&s,33,1,&tracked)==1&&tracked);assert(bb_wms_assoc_raw_begin(&s,33,1,&tracked)==BB_WMS_SUB_UNKNOWN&&!tracked);
    assert(bb_wms_assoc_raw_finish(&s,33,false,&matched)==BB_WMS_SUB_UNKNOWN&&!matched);
    assert(bb_wms_assoc_raw_begin(&s,33,1,&tracked)==BB_WMS_SUB_UNKNOWN&&!tracked);
    bb_wms_assoc_generation(&s,81);assert(!s.raw_wire_uncertain);
    for(unsigned i=0;i<BB_WMS_ASSOC_RAW_MAX;i++)assert(bb_wms_assoc_raw_begin(&s,(uint16_t)(40+i),1,&tracked)==1&&tracked);
    assert(bb_wms_assoc_raw_begin(&s,50,1,&tracked)==BB_WMS_SUB_UNKNOWN&&!tracked);
    assert(bb_wms_assoc_raw_finish(&s,40,true,&matched)==BB_WMS_SUB_UNKNOWN&&!matched);
    assert(bb_wms_assoc_raw_begin(&s,51,BB_WMS_SUB_UNKNOWN,&tracked)==BB_WMS_SUB_UNKNOWN&&!tracked);
    bb_wms_assoc_generation(&s,9);assert(bb_wms_assoc_raw_finish(&s,51,false,&matched)==BB_WMS_SUB_UNKNOWN&&!matched);
    assert(bb_wms_assoc_group(&s)==BB_WMS_SUB_UNKNOWN&&s.ready==-1&&s.layer==-1);
    begin(&s,61,0x4c,bind1,sizeof(bind1),true);
    assert(bb_wms_assoc_retire_request(&s,0x4c,60,true)==false);
    assert(bb_wms_assoc_retire_request(&s,0x4c,61,true));
    assert(s.pending[BB_WMS_BIND_SET].txn==0&&!s.pending[BB_WMS_BIND_SET].pending&&s.pending[BB_WMS_BIND_SET].conflict);
    finish(&s,BBQ_RESPONSE,61,0x4c,ok,sizeof(ok),false,false);
    assert(bb_wms_assoc_group(&s)==BB_WMS_SUB_UNKNOWN);
    bb_wms_assoc_generation(&s,10);
    begin(&s,62,0x4c,bind1,sizeof(bind1),true);finish(&s,BBQ_RESPONSE,62,0x4c,ok,sizeof(ok),false,true);
    begin(&s,63,0x5c,NULL,0,true);assert(bb_wms_assoc_retire_request(&s,0x5c,63,false));
    begin(&s,64,0x5c,NULL,0,true);finish(&s,BBQ_RESPONSE,64,0x5c,ready1,sizeof(ready1),false,true);assert(s.ready==1);
    assert(bb_wms_assoc_raw_begin(&s,65,1,&tracked)==1&&tracked);
    assert(bb_wms_assoc_retire_request(&s,0x20,65,true));
    assert(bb_wms_assoc_raw_finish(&s,65,false,&matched)==BB_WMS_SUB_UNKNOWN&&!matched);
    assert(bb_wms_assoc_raw_begin(&s,65,1,&tracked)==BB_WMS_SUB_UNKNOWN&&!tracked);
    bb_wms_assoc_generation(&s,11);
    assert(bb_wms_assoc_raw_begin(&s,65,1,&tracked)==1&&tracked);
    assert(bb_wms_assoc_retire_request(&s,0x20,65,false));
    assert(bb_wms_assoc_raw_begin(&s,65,1,&tracked)==1&&tracked);
    assert(bb_wms_assoc_raw_finish(&s,65,false,&matched)==1&&matched);
    puts("WMS passive binding/readiness/transport generation + txn association: PASS");return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    path=Path(d);src=path/'case.c';src.write_text(SOURCE)
    for cc,lang,std in (('clang','c','c11'),('clang++','c++','c++17')):
        binary=path/'test';subprocess.run([cc,'-x',lang,'-std='+std,'-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all','-I',str(DEV),str(src),'-o',str(binary)],check=True);subprocess.run([str(binary)],check=True)
