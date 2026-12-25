#!/usr/bin/env python3
"""Pure parser for fixed test-probe receipt. No USB, host execution, or raw logs."""
import argparse,hashlib,json,re,sys
from pathlib import Path
ROOT=Path(__file__).resolve().parent
ORDER=('clear','bgra_A','bgra_B','l10r_regular','l10r_buffer','l10r_surface')
EXPECTED_SHA='a06c832899326967ba29e1fdf2673f39b9b237cea2c54e015b28456ff06e6f69'
EXPECTED_FILE=ROOT/'expected_digest.json'
HEX=r'[a-f0-9]{64}'
STAT=re.compile(r'wdp1 case=([a-zA-Z0-9_]+) pixels=(\d{1,5}) mismatch=(\d{1,5}) black=(\d{1,5}) sentinel=(\d{1,5}) stale=(\d{1,5}) wrong=(\d{1,5}) bbox=(none|\d{1,3},\d{1,3},\d{1,3},\d{1,3})')
class Refuse(ValueError):pass
def need(ok,msg):
    if not ok:raise Refuse(msg)
def expected():
    content=EXPECTED_FILE.read_bytes();need(hashlib.sha256(content).hexdigest()==EXPECTED_SHA,'fixed expected digest file changed');v=json.loads(content);need(set(v)==set(ORDER),'expected case list differs');return v

def parse_completed_rows(rows,rc,required_backend='waffle_fd750'):
    """Call only AFTER existing exact Fastboot.call/parse_mailbox proves unique sequence+exit.
    This parser never decides whether a mailbox command completed, and never sends one.
    """
    e=expected();need(required_backend in ('waffle_fd750','native_reference'),'unknown backend contract')
    need(type(rc) is int and rc in (0,1,77,124),'unrecognized probe exit')
    need(isinstance(rows,list) and len(rows)<=600 and all(isinstance(x,str) and len(x)<=4096 for x in rows),'invalid mailbox row envelope')
    lines=[x for x in rows if x.startswith('wdp1 ')];need(0<len(lines)<=20 and all(len(x)<=160 for x in lines),'missing/oversized fixed probe receipt')
    results=[];i=0;backend=None;stop=None;complete=False
    if lines[0].startswith('wdp1 backend='):
        need(lines[0]==(f'wdp1 backend={required_backend}'+(' uid=501' if required_backend=='waffle_fd750' else '')),'backend/uid mismatch');backend=required_backend;i=1
    while i<len(lines):
        line=lines[i]
        if line=='wdp1 complete=6':
            need(i==len(lines)-1 and len(results)==6 and all(x['status']=='PASS' for x in results) and rc==0 and backend is not None,'incomplete/contradictory complete marker');complete=True;break
        q=re.fullmatch(r'wdp1 stop=([a-z0-9_]{1,48})',line)
        if q:
            need(i==len(lines)-1 and rc!=0,'unexpected stop placement or successful exit');stop=q[1];break
        q=STAT.fullmatch(line);need(q is not None and backend is not None and i+2<len(lines),'malformed fixed stats/digest triplet')
        name=q[1];need(len(results)<len(ORDER) and name==ORDER[len(results)] and all(x['status']=='PASS' for x in results),'unexpected, duplicated or post-failure case')
        n,bad,black,sentinel,stale,wrong=map(int,q.groups()[1:7]);box=q[8]
        need(n==e[name]['pixels'] and 0<=bad<=n and all(0<=v<=bad for v in (black,sentinel,stale,wrong)),'impossible pixel counters')
        if bad:
            need(box!='none','failure bbox absent');x0,y0,x1,y1=map(int,box.split(','));w,h=(64,96) if n==6144 else (4,2)
            need(0<=x0<x1<=w and 0<=y0<y1<=h and (x1-x0)*(y1-y0)>=bad,'invalid failure bbox')
        else:need(box=='none','nonempty bbox for no mismatch')
        ex=re.fullmatch(r'wdp1 expected='+re.escape(name)+r' sha256=('+HEX+r')',lines[i+1]);ac=re.fullmatch(r'wdp1 actual='+re.escape(name)+r' sha256=('+HEX+r')',lines[i+2]);need(ex is not None and ac is not None,'missing/malformed digest triplet')
        need(ex[1]==e[name]['sha256'] and ((bad==0)==(ac[1]==ex[1])),'fixed digest/mismatch disagreement')
        results.append({'case':name,'status':'FAIL' if bad else 'PASS','pixels':n,'mismatch':bad,'black':black,'unwritten_sentinel':sentinel,'stale_previous_pixel_candidates':stale,'other_expected_pixel_candidates':wrong,'bbox':box,'expected_sha256':ex[1],'actual_sha256':ac[1]});i+=3
    if rc==0:need(complete,'success exit without exact complete receipt')
    elif rc==77:need(stop in ('unsupported_backend','metallib_not_built','uid_501_unavailable') and not results,'invalid skip receipt')
    elif rc==124:need(stop=='completion_timeout' and all(x['status']=='PASS' for x in results),'invalid completion-timeout receipt')
    else:need(not complete and (stop or (results and results[-1]['status']=='FAIL')),'failure exit without explicit failure evidence')
    stat='PASS' if rc==0 else 'SKIP' if rc==77 else 'FAIL'
    return {'status':stat,'backend':backend,'probe_exit':rc,'stop':stop,'cases':results,'not_observed':[name for name in ORDER if name not in {r['case'] for r in results}], 'ignored_nonprobe_row_count':len(rows)-len(lines),'limits':'Only fixed offscreen synthetic content/readback, not surface composition, native screenshot or optical display.'}

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--fixture-transcript',type=Path,required=True);p.add_argument('--output',type=Path,required=True);p.add_argument('--ack-synthetic-only',action='store_true');a=p.parse_args()
    try:
        need(a.ack_synthetic_only and a.fixture_transcript.is_file() and not a.fixture_transcript.is_symlink() and a.fixture_transcript.stat().st_size<256000,'fixture-only input required')
        v=json.loads(a.fixture_transcript.read_bytes());need(set(v)=={'mode','backend','rc','rows'} and v['mode']=='synthetic_fixture','not a synthetic transcript')
        result=parse_completed_rows(v['rows'],v['rc'],v['backend']);result['mode']='synthetic_fixture_not_hardware'
        with a.output.open('x',encoding='utf8') as f:json.dump(result,f,indent=2,sort_keys=True);f.write('\n')
        print('OFFLINE fixture '+result['status']);return 0 if result['status']=='PASS' else 2 if result['status']=='SKIP' else 1
    except (ValueError,TypeError,KeyError,OSError) as exc:print('Refused incomplete fixed receipt: '+str(exc)[:150],file=sys.stderr);return 3
if __name__=='__main__':raise SystemExit(main())