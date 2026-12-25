#!/usr/bin/env python3
"""Test-only Wave45 artifact validator. Validates bytes + exact CI provenance; never deploys."""
from __future__ import annotations
import argparse,hashlib,io,json,os,re,struct,subprocess,sys,zipfile
from dataclasses import dataclass
from datetime import datetime,timezone
from pathlib import Path
BASE='0d6515c79b1c3972a6590b319d13bc6aa54f1e82'
TEST_DIR='tools/waffle/tests/display_diag_test/'
WF='.github/workflows/waffle-display-diag-test.yml'
WORKFLOW='waffle-display-diag-test';JOB='build-test-only';ARTIFACT='waffle-display-diag-test'
REPO='AlexFuc/hackios-xnu-kernel';REPO_ID=1499276348
BRANCH='dot/wave45-display-test-only-v3-20261225';REF='refs/heads/'+BRANCH;EVENT='push'
SRC=(WF,*(TEST_DIR+n for n in ('README.md','build_ios.sh','display_diag.metal','display_diag_artifact.py','display_diag_probe.m','expected_digest.json','parse_probe_summary.py','pattern_palette.h','prepare_test_root.py','probe_mailbox_gate.py','test_display_diag_artifact.py','test_prepare_root.py','test_probe_summary.py')))
BIN='waffle_display_diag';LIB='display_diag.metallib';EXPECTED='expected_digest.json';META='build.json';FILES=(BIN,LIB,EXPECTED,META)
HEX40=re.compile(r'[a-f0-9]{40}');HEX64=re.compile(r'[a-f0-9]{64}');MAX_BYTES=12*1024*1024
DYLIBS={'/usr/lib/libSystem.B.dylib','/usr/lib/libobjc.A.dylib','/System/Library/Frameworks/Foundation.framework/Foundation','/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation','/System/Library/Frameworks/Metal.framework/Metal','/System/Library/Frameworks/IOSurface.framework/IOSurface'}
STEPS=('Verify exact committed test-only source','Verify pinned Xcode and iOS SDK','Offline fixed receipt regression','Build stand-alone signed diagnostic only','Verify artifact manifest and absent elevated entitlements','Upload display diagnostic test-only artifact')
class Refuse(ValueError):pass
def need(v,msg):
    if not v:raise Refuse(msg)
def sha_bytes(b):return hashlib.sha256(b).hexdigest()
def sha(p):
    h=hashlib.sha256()
    with Path(p).open('rb') as f:
        for b in iter(lambda:f.read(1024*1024),b''):h.update(b)
    return h.hexdigest()
def regular(p,limit=MAX_BYTES):
    p=Path(p);need(p.is_file() and not p.is_symlink() and not (hasattr(p,'is_junction') and p.is_junction()) and 0<p.stat().st_size<=limit,'unsafe/missing/oversize file');return p

def bounded_bytes(p,limit=MAX_BYTES):
    with regular(p,limit).open('rb') as f:b=f.read(limit+1)
    need(0<len(b)<=limit,'unsafe/missing/oversize file');return b

def readj(p):return json.loads(bounded_bytes(p,2*1024*1024))
def savej(p,v):
    with Path(p).open('x',encoding='utf8',newline='\n') as f:json.dump(v,f,indent=2,sort_keys=True);f.write('\n')

def git(repo,*args):
    return subprocess.check_output(['git','-c','protocol.allow=never','-C',str(repo),*args],env={**os.environ,'GIT_NO_REPLACE_OBJECTS':'1','GIT_NO_LAZY_FETCH':'1','GIT_TERMINAL_PROMPT':'0'},stderr=subprocess.DEVNULL,timeout=30)

def source_proof(repo,commit,tree):
    need(isinstance(commit,str) and HEX40.fullmatch(commit) and isinstance(tree,str) and HEX40.fullmatch(tree),'invalid immutable source identity')
    need(git(repo,'rev-parse',commit+'^{commit}').decode().strip()==commit and git(repo,'rev-parse',commit+'^{tree}').decode().strip()==tree,'source commit/tree differs')
    parents=git(repo,'show','-s','--format=%P',commit).decode().split();need(parents==[BASE],'candidate must be direct independent change from exact W44')
    raw=git(repo,'diff','--name-status','--no-renames','--no-ext-diff','--no-textconv','-z',BASE,commit,'--').decode().split('\0')
    need(raw[-1:]==[''] and len(raw)==2*len(SRC)+1,'exact fourteen added files required')
    changes=list(zip(raw[::2][:-1],raw[1::2]))
    need(len(changes)==len(SRC) and set(changes)=={('A',p) for p in SRC},'require exact A-only test/workflow changes against W44')
    entries=git(repo,'ls-tree','-r','-z',commit,'--',*SRC).decode().split('\0')
    need(entries[-1:]==[''] and len(entries)==len(SRC)+1,'unexpected source tree layout')
    paths=set()
    for entry in entries[:-1]:
        meta,path=entry.split('\t',1);mode,kind,oid=meta.split(' ')
        need(path in SRC and path not in paths and mode=='100644' and kind=='blob' and HEX40.fullmatch(oid),'all fourteen sources must be ordinary immutable blobs')
        paths.add(path)
    need(paths==set(SRC),'source path set differs')
    return {path:sha_bytes(git(repo,'show',commit+':'+path)) for path in SRC}

def ci_identity(repo):
    env={'GITHUB_ACTIONS':'true','GITHUB_WORKFLOW':WORKFLOW,'GITHUB_JOB':JOB,'GITHUB_REPOSITORY':REPO,'GITHUB_REPOSITORY_ID':str(REPO_ID),'GITHUB_EVENT_NAME':EVENT,'GITHUB_REF':REF,'GITHUB_RUN_ATTEMPT':'1'}
    need(all(os.environ.get(k)==v for k,v in env.items()),'only exact branch push first attempt of test-only CI may produce artifacts')
    commit=git(repo,'rev-parse','HEAD').decode().strip();tree=git(repo,'rev-parse','HEAD^{tree}').decode().strip()
    need(os.environ.get('GITHUB_SHA')==commit,'checkout SHA differs')
    runid=int(os.environ.get('GITHUB_RUN_ID','0'));need(runid>0,'missing CI run identity')
    src=source_proof(repo,commit,tree)
    # Producer checks the actual checkout bytes before build and again before receipt.
    # The Intel macOS Git checkout must have the exact LF committed source bytes.
    need(all(sha(regular(Path(repo)/path))==digest for path,digest in src.items()),'working source bytes differ from committed blobs')
    return commit,tree,runid,src

def verify_binary(binary,metallib,*,report=False):
    """Structural identity/no entitlements. Real codesign verification required from pinned successful CI."""
    need(0<len(binary)<=MAX_BYTES and metallib[:4]==b'MTLB' and 4<len(metallib)<=4*1024*1024,'invalid thin binary/metallib size/magic')
    need(len(binary)>=32,'short Mach-O');magic,cpu,subtype,ft,ncmds,sz,_,_=struct.unpack_from('<8I',binary)
    need((magic,cpu,subtype,ft)==(0xfeedfacf,0x100000c,0x80000002,2) and 0<ncmds<=sz//8 and 32+sz<=len(binary),'require arm64e thin MH_EXECUTE')
    off=32;build=[];sign=[];deps=[];segments=[];entrypoints=[]
    for _ in range(ncmds):
        need(off+8<=32+sz,'short Mach-O command');cmd,size=struct.unpack_from('<II',binary,off);need(8<=size and size%8==0 and off+size<=32+sz,'unbounded Mach-O command')
        if cmd==0x19:
            need(size>=72,'short executable segment');name,vmaddr,vmsize,fileoff,filesize,maxprot,initprot,nsects,flags=struct.unpack_from('<16sQQQQIIII',binary,off+8)
            need(size==72+nsects*80 and fileoff+filesize<=len(binary) and filesize<=vmsize,'invalid executable segment range');segments.append((name.split(b'\0',1)[0],fileoff,filesize,initprot))
        elif cmd==0x80000028:
            need(size==24,'invalid LC_MAIN');entrypoints.append(struct.unpack_from('<Q',binary,off+8)[0])
        elif cmd==0x32:
            need(size>=24,'short platform command');platform,minos,sdk,tools=struct.unpack_from('<4I',binary,off+8);need(size==24+tools*8,'invalid platform tools');build.append((platform,minos,sdk))
        elif cmd==0x1d:
            need(size==16,'code signature command malformed');sign.append(struct.unpack_from('<II',binary,off+8))
        elif cmd in (0xc,0x80000018,0x8000001f,0x80000023,0x20):
            need(size>=24,'short dependency command');p=struct.unpack_from('<I',binary,off+8)[0];need(24<=p<size,'invalid dependency path');name=binary[off+p:off+size].split(b'\0',1)[0].decode('ascii','strict');deps.append(name)
        elif cmd in (0x8000001c,0xd,0x27):
            # Never accept arbitrary rpaths or dylib identities/reexports in fixed executable.
            need(False,'unexpected dynamic-search or dylib identity command')
        off+=size
    need(off==32+sz and build==[(2,26<<16,(26<<16)|(5<<8))],'require iOS26.0 minimum and SDK26.5')
    need(len(sign)==1 and set(deps)<=DYLIBS and {'/usr/lib/libSystem.B.dylib','/System/Library/Frameworks/Metal.framework/Metal'}<=set(deps),'dependency or signature contract differs')
    pos,length=sign[0];need(32+sz<=pos and 12<=length and pos+length==len(binary),'unbounded/trailing signature blob')
    text=[s for s in segments if s[0]==b'__TEXT'];need(len(text)==1 and text[0][1]==0 and text[0][3]&5==5 and not text[0][3]&2 and len(entrypoints)==1 and 32+sz<=entrypoints[0]<text[0][2]<=pos,'missing bounded executable entrypoint')
    blob=binary[pos:pos+length];mag,total,n=struct.unpack_from('>III',blob)
    need(mag==0xfade0cc0 and 12+n*8<=total<=len(blob) and 0<n<=32,'invalid signature superblob')
    need(all(b==0 for b in blob[total:]),'nonzero signature padding')
    ranges=[];slots=set();directories=0;components=[];cms_wrapper='absent'
    for i in range(n):
        slot,at=struct.unpack_from('>II',blob,12+i*8);need(slot not in slots and 12+n*8<=at<=total-8,'bad signature index');slots.add(slot);magic,size=struct.unpack_from('>II',blob,at)
        need(8<=size<=total-at,'bad signature component');ranges.append((at,at+size))
        item={'slot':slot,'magic':magic,'length':size};components.append(item)
        if report:print(f'codesign slot=0x{slot:08x} magic=0x{magic:08x} length={size}',flush=True)
        need(slot not in (5,7) and magic not in (0xfade7171,0xfade7172),'test binary may not contain any entitlement blob')
        if slot==0x10000:
            # Apple Security signMachO wraps the zero-length signature from a null
            # ad-hoc identity in a BlobWrapper (two uint32 header words only).
            # This is *not* SignedData. Every nonempty payload, even zero bytes,
            # or non-wrapper magic remains a hard rejection. Never alter bytes.
            need(magic==0xfade0b01 and size==8,'nonempty CMS or noncanonical empty signature wrapper not allowed')
            cms_wrapper='empty_placeholder'
        elif slot==0 or 0x1000<=slot<0x1005:
            need(magic==0xfade0c02 and size>=44,'invalid code directory slot')
            version,flags=struct.unpack_from('>II',blob,at+8);platform_byte=blob[at+38]
            # Only ad hoc, optionally Apple's benign linker-generated marker.
            # No elevated flag, platform code, team identity or exec privilege.
            need(flags in (2,0x20002) and platform_byte==0,'require plain non-platform ad-hoc flags')
            if version>=0x20200:
                need(size>=52 and struct.unpack_from('>I',blob,at+48)[0]==0,'no code directory team identifier allowed')
            if version>=0x20400:
                need(size>=88 and struct.unpack_from('>Q',blob,at+80)[0] in (0,1),'no elevated executable segment flags allowed')
            item.update(flags=flags,platform=platform_byte)
            if report:print(f'codesign directory flags=0x{flags:08x} platform={platform_byte}',flush=True)
            directories+=1
        else:
            # The fixed standalone executable needs only an optional requirements
            # vector, CodeDirectories, and the possible empty signature wrapper.
            # Fail closed on aliases, launch constraints, tickets, unknown blobs.
            need(slot==2 and magic==0xfade0c01 and size>=12,'unexpected code signature slot/magic')
    ranges.sort();need(0 in slots and directories>=1 and all(ranges[i][1]<=ranges[i+1][0] for i in range(len(ranges)-1)),'primary code directory absent/overlapping')
    end=12+n*8
    for first,last in ranges:
        need(not any(blob[end:first]),'nonzero unindexed signature bytes')
        end=last
    need(not any(blob[end:total]),'nonzero unindexed signature tail')
    need(binary[:pos].count(metallib)==1,'exact embedded precompiled metallib missing or ambiguous')
    mpos=binary.index(metallib);need(any(off<=mpos and mpos+len(metallib)<=off+size and prot&1 and not prot&2 for _,off,size,prot in segments),'shader not embedded in mapped read-only data')
    return {'arch':'arm64e','platform':2,'minos':'26.0','sdk':'26.5','no_entitlement_blobs':True,'adhoc_structure':True,'cms_wrapper':cms_wrapper,'signature_components':sorted(components,key=lambda i:i['slot']),'embedded_metallib_sha256':sha_bytes(metallib),'dependencies':sorted(set(deps))}

def verify_adhoc_display(output):
    # Apple codesign --display is independent of the structural parser.
    # Do not log any arbitrary signer text/certificate names.
    lines=output.splitlines()
    signatures=[line for line in lines if line.startswith('Signature=')]
    teams=[line for line in lines if line.startswith('TeamIdentifier=')]
    authorities=[line for line in lines if line.startswith('Authority=')]
    need(signatures==['Signature=adhoc'] and teams==['TeamIdentifier=not set'] and not authorities,'Apple codesign did not report an identity-free ad-hoc signature')
    return {'signature':'adhoc','authority_count':0,'team_identifier':'not set'}

def create_ci(repo,build,out):
    commit,tree,runid,src=ci_identity(repo);root=Path(repo)/TEST_DIR
    binary=regular(build/BIN).read_bytes();metal=regular(build/LIB).read_bytes();digest=regular(root/EXPECTED).read_bytes();need(sha_bytes(digest)==src[TEST_DIR+EXPECTED],'expected source digest differs')
    # The same authoritative Apple verifier remains mandatory, independently of
    # the offline structural contract. No signing, stripping, or mutation here.
    subprocess.run(['codesign','--verify','--strict',str(build/BIN)],check=True,timeout=30)
    # Log only bounded numeric slot evidence even if the strict parser refuses.
    contract=verify_binary(binary,metal,report=True)
    shown=subprocess.run(['codesign','--display','--verbose=4',str(build/BIN)],check=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=30,env={**os.environ,'LC_ALL':'C'}).stdout
    identity=verify_adhoc_display(shown)
    need(sha(regular(build/BIN))==sha_bytes(binary),'verified binary changed')
    print('codesign identity: adhoc; authority_count=0; team identifier not set',flush=True)
    xv=subprocess.check_output(['xcodebuild','-version'],timeout=30).decode().splitlines();sdk=subprocess.check_output(['xcrun','--sdk','iphoneos','--show-sdk-version'],timeout=30).decode().strip()
    need(xv==['Xcode 26.6','Build version 17F113'] and sdk=='26.5','CI toolchain differs')
    need(not out.exists(),'output directory already exists');out.mkdir()
    for n,b in ((BIN,binary),(LIB,metal),(EXPECTED,digest)):(out/n).write_bytes(b)
    meta={'schema':3,'purpose':'test_only_display_diagnostic_not_deployment','repository':REPO,'repository_id':REPO_ID,'head_branch':BRANCH,'event':EVENT,'source_commit':commit,'source_tree':tree,'run_id':runid,'run_attempt':1,'workflow':WORKFLOW,'job':JOB,'runner':'macos-26-intel','xcode':'26.6/17F113','sdk':'26.5','source_sha256':src,'file_sha256':{n:sha(out/n) for n in (BIN,LIB,EXPECTED)},'native_contract':contract,'codesign_verified':True,'codesign_identity':identity}
    savej(out/META,meta)

def utc(s):
    need(isinstance(s,str),'missing UTC');d=datetime.fromisoformat(s.replace('Z','+00:00'));need(d.tzinfo is not None and d.utcoffset().total_seconds()==0,'non UTC timestamp');return d
@dataclass(frozen=True)
class VerifiedArtifact:
    binary:bytes
    metallib:bytes
    expected:bytes
    source_commit:str
    source_tree:str
    run_id:int
    artifact_id:int
    zip_sha256:str
    contract:dict
    proof_hashes:dict

def verify_ci(repo,commit,tree,zip_path,run_path,jobs_path,artifacts_path):
    src=source_proof(repo,commit,tree)
    # Hash exactly the bytes parsed below; do not reopen a changing proof/ZIP path.
    proof={n:bounded_bytes(p,2*1024*1024) for n,p in (('run',run_path),('jobs',jobs_path),('artifacts',artifacts_path))}
    run,jobs,arts=(json.loads(proof[n]) for n in ('run','jobs','artifacts'))
    need(all(isinstance(d,dict) for d in (run,jobs,arts)),'invalid CI metadata object')
    rid=run.get('id');need(type(rid) is int and rid>0 and run.get('head_sha')==commit and type(run.get('run_attempt')) is int and run['run_attempt']==1 and run.get('name')==WORKFLOW and run.get('event')==EVENT and run.get('head_branch')==BRANCH and run.get('status')=='completed' and run.get('conclusion')=='success','not exact first successful branch push CI run')
    for identity in ('repository','head_repository'):
        r=run.get(identity);need(isinstance(r,dict) and r.get('full_name')==REPO and r.get('id')==REPO_ID,'wrong GitHub repository identity')
    need(run.get('path') in (WF,WF+'@'+REF),'unexpected workflow path')
    alljobs=jobs.get('jobs');need(type(jobs.get('total_count')) is int and jobs['total_count']==1 and isinstance(alljobs,list) and len(alljobs)==1,'unexpected current CI job set')
    j=alljobs[0];need(isinstance(j,dict) and type(j.get('id')) is int and j['id']>0 and j.get('name')==JOB and j.get('workflow_name')==WORKFLOW and j.get('head_branch')==BRANCH and j.get('run_id')==rid and j.get('head_sha')==commit and type(j.get('run_attempt')) is int and j['run_attempt']==1 and j.get('status')=='completed' and j.get('conclusion')=='success' and j.get('labels')==['macos-26-intel'],'wrong exact current CI producer')
    js,je=utc(j['started_at']),utc(j['completed_at']);need(utc(run['created_at'])<=utc(run['run_started_at'])<=js<=je<=utc(run['updated_at']),'job outside exact run window')
    windows=[]
    for name in STEPS:
        matches=[s for s in j.get('steps',[]) if s.get('name')==name];need(len(matches)==1 and matches[0].get('conclusion')=='success' and matches[0].get('status')=='completed','missing required CI successful step')
        st,en=utc(matches[0]['started_at']),utc(matches[0]['completed_at']);need(js<=st<=en<=je,'step outside exact job window');windows.append((st,en))
    need(all(windows[i][1]<=windows[i+1][0] for i in range(len(windows)-1)),'CI step order differs')
    allarts=arts.get('artifacts');need(type(arts.get('total_count')) is int and arts['total_count']==1 and isinstance(allarts,list) and len(allarts)==1 and isinstance(allarts[0],dict) and allarts[0].get('name')==ARTIFACT,'wrong current CI artifact set')
    art=allarts[0];aid=art.get('id');rawzip=bounded_bytes(zip_path);zh=sha_bytes(rawzip)
    need(type(aid) is int and aid>0 and art.get('expired') is False and type(art.get('size_in_bytes')) is int and art['size_in_bytes']==len(rawzip) and art.get('digest')=='sha256:'+zh,'wrong raw artifact size/digest/identity')
    url=f'https://api.github.com/repos/{REPO}/actions/artifacts/{aid}'
    need(art.get('url')==url and art.get('archive_download_url')==url+'/zip','artifact download identity differs')
    arun=art.get('workflow_run',{});need(isinstance(arun,dict) and arun.get('id')==rid and arun.get('head_sha')==commit and arun.get('head_branch')==BRANCH and arun.get('repository_id')==REPO_ID and arun.get('head_repository_id')==REPO_ID,'artifact belongs to other repository/branch/source/run')
    created,updated=utc(art['created_at']),utc(art['updated_at']);need(windows[-1][0]<=created<=updated<=je,'artifact creation belongs to another producer window')
    with zipfile.ZipFile(io.BytesIO(rawzip)) as z:
        info=z.infolist();need(len(info)==len(FILES) and set(i.filename for i in info)==set(FILES) and all(0<i.file_size<=MAX_BYTES and not i.is_dir() for i in info) and sum(i.file_size for i in info)<=MAX_BYTES,'unexpected or overlarge test ZIP layout')
        files={n:z.read(n) for n in FILES}
    m=json.loads(files[META]);need(set(m)=={'schema','purpose','repository','repository_id','head_branch','event','source_commit','source_tree','run_id','run_attempt','workflow','job','runner','xcode','sdk','source_sha256','file_sha256','native_contract','codesign_verified','codesign_identity'},'unexpected build manifest schema')
    need(m['schema']==3 and m['purpose']=='test_only_display_diagnostic_not_deployment' and m['repository']==REPO and m['repository_id']==REPO_ID and m['head_branch']==BRANCH and m['event']==EVENT and m['source_commit']==commit and m['source_tree']==tree and m['run_id']==rid and type(m['run_attempt']) is int and m['run_attempt']==1 and m['workflow']==WORKFLOW and m['job']==JOB and m['runner']=='macos-26-intel' and m['xcode']=='26.6/17F113' and m['sdk']=='26.5' and m['codesign_verified'] is True and m['codesign_identity']=={'signature':'adhoc','authority_count':0,'team_identifier':'not set'},'wrong build manifest provenance')
    need(m['source_sha256']==src and m['file_sha256']=={n:sha_bytes(files[n]) for n in (BIN,LIB,EXPECTED)} and sha_bytes(files[EXPECTED])==src[TEST_DIR+EXPECTED],'build source/file digest differs')
    contract=verify_binary(files[BIN],files[LIB]);need(contract==m['native_contract'],'actual raw Mach-O differs from manifest')
    return VerifiedArtifact(files[BIN],files[LIB],files[EXPECTED],commit,tree,rid,aid,zh,contract,{n:sha_bytes(b) for n,b in proof.items()})

def main():
    p=argparse.ArgumentParser(description=__doc__);sub=p.add_subparsers(dest='cmd',required=True);i=sub.add_parser('verify-ci-source');i.add_argument('--repo',type=Path,required=True);c=sub.add_parser('create-ci-artifact');c.add_argument('--repo',type=Path,required=True);c.add_argument('--build',type=Path,required=True);c.add_argument('--out',type=Path,required=True)
    v=sub.add_parser('verify-ci-artifact');v.add_argument('--repo',type=Path,required=True);v.add_argument('--commit',required=True);v.add_argument('--tree',required=True)
    for n in ('zip','run','jobs','artifacts','output'):v.add_argument('--'+n,type=Path,required=True)
    a=p.parse_args()
    try:
        if a.cmd=='verify-ci-source':ci_identity(a.repo);return 0
        if a.cmd=='create-ci-artifact':create_ci(a.repo,a.build,a.out);return 0
        r=verify_ci(a.repo,a.commit,a.tree,a.zip,a.run,a.jobs,a.artifacts);savej(a.output,{'purpose':'verified_test_only_artifact_not_deployed','commit':r.source_commit,'tree':r.source_tree,'run_id':r.run_id,'artifact_id':r.artifact_id,'zip_sha256':r.zip_sha256,'binary_sha256':sha_bytes(r.binary),'expected_digest_sha256':sha_bytes(r.expected),'contract':r.contract,'proof_hashes':r.proof_hashes});return 0
    except (ValueError,KeyError,TypeError,OSError,subprocess.SubprocessError,zipfile.BadZipFile) as e:print('REFUSED: '+str(e)[:160],file=sys.stderr);return 3
if __name__=='__main__':raise SystemExit(main())