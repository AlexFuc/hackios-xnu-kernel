#!/usr/bin/env python3
"""Only synthetic artifact structures and controlled host mocks; no real CI/phone claims."""
import base64,contextlib,hashlib,io,json,os,struct,subprocess,sys,tempfile,unittest,zipfile
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
sys.path.insert(0,str(Path(__file__).resolve().parent))
import display_diag_artifact as a
import probe_mailbox_gate as g
import parse_probe_summary as summary

METAL=b'MTLB'+b'deterministic-fixture-only';C='1'*40;T='2'*40;SOURCE={n:'3'*64 for n in a.SRC};EXPECTED=b'fixture expected digest table';SOURCE[a.TEST_DIR+a.EXPECTED]=a.sha_bytes(EXPECTED)
# Actual CMS SignedData of fixed synthetic text, created using an ephemeral
# self-signed test EC certificate and verified by OpenSSL. The public CMS
# contains no private key, user identity, or executable signature.
REAL_CMS=base64.b64decode('MIIDJgYJKoZIhvcNAQcCoIIDFzCCAxMCAQExDTALBglghkgBZQMEAgEwQQYJKoZIhvcNAQcBoDQEMldhdmU0NSBzeW50aGV0aWMgbmVnYXRpdmUgZml4dHVyZSwgbm90IGV4ZWN1dGFibGUuoIIBojCCAZ4wggFFoAMCAQICFCDFxeKGcG4gK46VMNlShCJB+OobMAoGCCqGSM49BAMCMCUxIzAhBgNVBAMMGldhdmU0NSBzeW50aGV0aWMgdGVzdCBvbmx5MB4XDTI2MTIyNTA1MDEzNFoXDTI2MTIyNjA1MDEzNFowJTEjMCEGA1UEAwwaV2F2ZTQ1IHN5bnRoZXRpYyB0ZXN0IG9ubHkwWTATBgcqhkjOPQIBBggqhkjOPQMBBwNCAASmxHrhluRz3IxzfTD2dHHHixfLJqJwaK7v222V7ZXS98T2o/NS1G6hfFKP33e5oPINLyHhex4UpXxKgunCcQ2ao1MwUTAdBgNVHQ4EFgQUG+ygKYkFKa3BJQVPDk27tU8emRowHwYDVR0jBBgwFoAUG+ygKYkFKa3BJQVPDk27tU8emRowDwYDVR0TAQH/BAUwAwEB/zAKBggqhkjOPQQDAgNHADBEAiBf2eML5KnPdJLHvsa5+M5odsVoPiu4NPkrCKY34XZRbQIgUmE4P9MPYjf4ve0rEGuZsJDTNIm6gP49D2p/Y3SeqQwxggEUMIIBEAIBATA9MCUxIzAhBgNVBAMMGldhdmU0NSBzeW50aGV0aWMgdGVzdCBvbmx5AhQgxcXihnBuICuOlTDZUoQiQfjqGzALBglghkgBZQMEAgGgaTAYBgkqhkiG9w0BCQMxCwYJKoZIhvcNAQcBMBwGCSqGSIb3DQEJBTEPFw0yNjEyMjUwNTAxMzRaMC8GCSqGSIb3DQEJBDEiBCAY7QCeHuMmmNASBylELY8mOt4iO5IhJtu99DH0GXeg3TAKBggqhkjOPQQDAgRIMEYCIQDw+HO15OLabNUMBQ6zGtna5CzPA8qB6MhuTkuOcoSq+AIhAOYS3dT2cJaHx0uvOYcyA4rGo297RPfyUl9cx4vV93qs')
REAL_CMS_SHA='b742c18c1e0bfc2efa80c074fcb508ce2fa69bc7a5b9fc81955f90cdff9e4d22'
def sigblob(magic,payload=b''):
    return struct.pack('>II',magic,8+len(payload))+payload

def macho(metal=METAL,entitlement=False,sdk=(26<<16)|(5<<8),platform=2,flags=2,duplicate=False,bad_dep=False,mutable=False,entrypoint=True,cms=None,extra=(),cd_platform=0,team=0,exec_flags=0,tail=b'',cd_slot=0):
    def dylib(name):
        s=name.encode()+b'\0';size=(24+len(s)+7)&~7;return struct.pack('<6I',0xc,size,24,0,0,0)+s+b'\0'*(size-24-len(s))
    deps=dylib('/usr/lib/libSystem.B.dylib')+dylib('/System/Library/Frameworks/Metal.framework/Metal')
    if bad_dep:deps+=dylib('/System/Library/Frameworks/AVFoundation.framework/AVFoundation')
    suffix=metal*(2 if duplicate else 1);count=5+int(bad_dep)+int(entrypoint) # segment, build, signature, two deps, main
    size=72+24+16+len(deps)+(24 if entrypoint else 0);mpos=32+size;pos=mpos+len(suffix)
    cd=bytearray(88);struct.pack_into('>4I',cd,0,0xfade0c02,len(cd),0x20400,flags);cd[38]=cd_platform
    struct.pack_into('>I',cd,48,team);struct.pack_into('>Q',cd,80,exec_flags)
    parts=[(cd_slot,bytes(cd))]
    if entitlement:parts.append((5,sigblob(0xfade7171,b'fixture')))
    if cms is not None:parts.append((0x10000,sigblob(0xfade0b01,cms)))
    parts.extend(extra);n=len(parts);off=12+n*8;index=b'';body=b''
    for slot,component in parts:
        index+=struct.pack('>II',slot,off+len(body));body+=component
    sig=struct.pack('>III',0xfade0cc0,off+len(body)+len(tail),n)+index+body+tail
    seg=struct.pack('<II16sQQQQIIII',0x19,72,b'__TEXT',0x100000000,pos,0,pos,5,7 if mutable else 5,0,0)
    b=struct.pack('<8I',0xfeedfacf,0x100000c,0x80000002,2,count,size,0,0)+seg+struct.pack('<6I',0x32,24,platform,26<<16,sdk,0)+deps
    if entrypoint:b+=struct.pack('<IIQQ',0x80000028,24,mpos,0)
    b+=struct.pack('<4I',0x1d,16,pos,len(sig))+suffix+sig;return b

def receipts():
    e=summary.expected();rows=['wdp1 backend=waffle_fd750 uid=501']
    for name in summary.ORDER:
        h=e[name]['sha256'];rows.extend([f'wdp1 case={name} pixels={e[name]["pixels"]} mismatch=0 black=0 sentinel=0 stale=0 wrong=0 bbox=none',f'wdp1 expected={name} sha256={h}',f'wdp1 actual={name} sha256={h}'])
    return rows+['wdp1 complete=6']
class ArtifactTests(unittest.TestCase):
    def test_structural_fixture_valid_not_real_executable(self):
        c=a.verify_binary(macho(),METAL);self.assertTrue(c['no_entitlement_blobs']);self.assertEqual(c['embedded_metallib_sha256'],a.sha_bytes(METAL));self.assertEqual(c['cms_wrapper'],'absent')
    def test_exact_empty_apple_wrapper_is_not_cms(self):
        for flags in (2,0x20002):
            with self.subTest(flags=flags):
                c=a.verify_binary(macho(cms=b'',flags=flags,extra=((2,sigblob(0xfade0c01,b'\0'*4)),)),METAL)
                self.assertEqual(c['cms_wrapper'],'empty_placeholder')
                self.assertEqual([x for x in c['signature_components'] if x['slot']==0x10000],[{'slot':0x10000,'magic':0xfade0b01,'length':8}])
    def test_genuine_cms_and_every_nonempty_or_malformed_wrapper_refused(self):
        self.assertEqual(a.sha_bytes(REAL_CMS),REAL_CMS_SHA)
        for payload in (REAL_CMS,b'\x00',b'\x00'*128,b'\x30\x00'):
            with self.subTest(payload_len=len(payload)),self.assertRaisesRegex(a.Refuse,'nonempty CMS'):
                a.verify_binary(macho(cms=payload),METAL)
        for slot,component in ((0x10000,sigblob(0x12345678)),(0x10000,struct.pack('>II',0xfade0b01,7)),(0x10000,struct.pack('>II',0xfade0b01,0x100000)),(6,sigblob(0xfade0b01)),(2,sigblob(0xfade0b01,REAL_CMS)),(0x10001,sigblob(0xfade0b01))):
            with self.subTest(slot=slot,component_len=len(component)),self.assertRaises(a.Refuse):a.verify_binary(macho(extra=((slot,component),)),METAL)
        for kw in ({'cms':b'','extra':((0x10000,sigblob(0xfade0b01)),)}, {'extra':((0x10000,sigblob(0xfade0b01)+REAL_CMS),)}, {'cms':b'','tail':REAL_CMS}, {'cd_slot':0x1000,'cms':b''}):
            with self.subTest(case=list(kw)),self.assertRaises(a.Refuse):a.verify_binary(macho(**kw),METAL)
    def test_apple_display_must_report_unambiguous_identity_free_adhoc(self):
        good='Executable=/fixture/tool\nSignature=adhoc\nTeamIdentifier=not set\n'
        self.assertEqual(a.verify_adhoc_display(good),{'signature':'adhoc','authority_count':0,'team_identifier':'not set'})
        for bad in (good+'Authority=synthetic\n',good+'Signature=adhoc\n',good+'TeamIdentifier=not set\n',good.replace('adhoc','size=1234'),good.replace('TeamIdentifier=not set','TeamIdentifier=FIXTURE'),good.replace('Signature=adhoc\n',''),good.replace('TeamIdentifier=not set\n','')):
            with self.subTest(case=bad),self.assertRaises(a.Refuse):a.verify_adhoc_display(bad)
    def test_producer_never_emits_manifest_without_both_real_apple_check_commands(self):
        # Only host mocks, not real codesign execution or a publishable artifact.
        with tempfile.TemporaryDirectory() as tmp,patch.object(a,'ci_identity',return_value=(C,T,1234,SOURCE)),contextlib.redirect_stdout(io.StringIO()):
            repo=Path(tmp);root=repo/a.TEST_DIR;root.mkdir(parents=True);(root/a.EXPECTED).write_bytes(EXPECTED)
            build=repo/'build';build.mkdir();(build/a.LIB).write_bytes(METAL);binary=build/a.BIN
            verify=['codesign','--verify','--strict',str(binary)]
            display=['codesign','--display','--verbose=4',str(binary)]
            good_output='Signature=adhoc\nTeamIdentifier=not set\n'
            good=subprocess.CompletedProcess(display,0,stdout=good_output)
            strict=subprocess.CompletedProcess(verify,0)
            for name,payload,effects,error,calls in (
                    ('strict_failure',b'',[subprocess.CalledProcessError(1,verify)],subprocess.CalledProcessError,[verify]),
                    ('cms_even_if_strict_ok',REAL_CMS,[strict],a.Refuse,[verify]),
                    ('display_failure',b'',[strict,subprocess.CalledProcessError(1,display)],subprocess.CalledProcessError,[verify,display]),
                    ('certificate_authority',b'',[strict,subprocess.CompletedProcess(display,0,stdout=good_output+'Authority=fixture\n')],a.Refuse,[verify,display])):
                with self.subTest(case=name):
                    binary.write_bytes(macho(cms=payload));out=repo/name
                    with patch.object(a.subprocess,'run',side_effect=effects) as r,self.assertRaises(error):a.create_ci(repo,build,out)
                    self.assertFalse(out.exists());self.assertEqual([call.args[0] for call in r.call_args_list],calls)
            binary.write_bytes(macho(cms=b''));out=repo/'synthetic_success'
            with patch.object(a.subprocess,'run',side_effect=[strict,good]) as r,patch.object(a.subprocess,'check_output',side_effect=[b'Xcode 26.6\nBuild version 17F113\n',b'26.5\n']):a.create_ci(repo,build,out)
            self.assertEqual([call.args[0] for call in r.call_args_list],[verify,display])
            m=json.loads((out/a.META).read_bytes());self.assertEqual(m['schema'],3);self.assertEqual(m['native_contract']['cms_wrapper'],'empty_placeholder');self.assertEqual(m['codesign_identity'],a.verify_adhoc_display(good_output))
    def test_reject_entitlements_signature_flags_and_wrong_target(self):
        for kw in ({'entitlement':True},{'flags':0},{'flags':0x04000002},{'flags':6},{'flags':10},{'flags':0x8002},{'flags':0x4002},{'flags':0x10000002},{'flags':0x80000002},{'cd_platform':1},{'team':88},{'exec_flags':0x10},{'exec_flags':0x40},{'exec_flags':0x100},{'platform':1},{'sdk':26<<16},{'bad_dep':True},{'duplicate':True},{'mutable':True},{'entrypoint':False}):
            with self.subTest(kw=kw),self.assertRaises(a.Refuse):a.verify_binary(macho(cms=b'',**kw),METAL)
        for slot,magic in ((5,0xfade7171),(7,0xfade7172),(5,0xfade7172),(7,0xfade7171),(2,0xfade7171),(6,0xfade7172),(5,0xfade0b01),(7,0xfade0b01),(8,0xfade8181),(0x10002,0xfade0b01)):
            for payload in (b'',b'fixture entitlement'):
                with self.subTest(slot=slot,magic=magic,n=len(payload)),self.assertRaises(a.Refuse):
                    a.verify_binary(macho(cms=b'',extra=((slot,sigblob(magic,payload)),)),METAL)
    def test_mismatched_shader_and_truncated_signature_rejected(self):
        for b,m in ((macho(),b'MTLBwrong'),(macho()[:-1],METAL),(macho()+b'\x00',METAL)):
            with self.assertRaises(a.Refuse):a.verify_binary(b,m)
    def bundle(self,d):
        binary=macho();con=a.verify_binary(binary,METAL);files={a.BIN:binary,a.LIB:METAL,a.EXPECTED:EXPECTED};meta={'schema':3,'purpose':'test_only_display_diagnostic_not_deployment','repository':a.REPO,'repository_id':a.REPO_ID,'head_branch':a.BRANCH,'event':a.EVENT,'source_commit':C,'source_tree':T,'run_id':1234,'run_attempt':1,'workflow':a.WORKFLOW,'job':a.JOB,'runner':'macos-26-intel','xcode':'26.6/17F113','sdk':'26.5','source_sha256':SOURCE,'file_sha256':{n:a.sha_bytes(b) for n,b in files.items()},'native_contract':con,'codesign_verified':True,'codesign_identity':{'signature':'adhoc','authority_count':0,'team_identifier':'not set'}};files[a.META]=json.dumps(meta).encode();zp=d/'test.zip'
        with zipfile.ZipFile(zp,'w') as z:
            for n,b in files.items():z.writestr(n,b)
        def stamp(i):return f'2026-12-25T00:{i:02d}:00Z'
        run={'id':1234,'head_sha':C,'head_branch':a.BRANCH,'repository':{'id':a.REPO_ID,'full_name':a.REPO},'head_repository':{'id':a.REPO_ID,'full_name':a.REPO},'run_attempt':1,'name':a.WORKFLOW,'event':a.EVENT,'status':'completed','conclusion':'success','path':a.WF,'created_at':stamp(0),'run_started_at':stamp(0),'updated_at':stamp(9)}
        j={'id':54321,'name':a.JOB,'workflow_name':a.WORKFLOW,'head_branch':a.BRANCH,'run_id':1234,'head_sha':C,'run_attempt':1,'status':'completed','conclusion':'success','labels':['macos-26-intel'],'started_at':stamp(0),'completed_at':stamp(8),'steps':[{'name':n,'status':'completed','conclusion':'success','started_at':stamp(i+1),'completed_at':stamp(i+2)} for i,n in enumerate(a.STEPS)]}
        url=f'https://api.github.com/repos/{a.REPO}/actions/artifacts/9876'
        art={'id':9876,'name':a.ARTIFACT,'expired':False,'digest':'sha256:'+a.sha(zp),'size_in_bytes':zp.stat().st_size,'url':url,'archive_download_url':url+'/zip','workflow_run':{'id':1234,'head_sha':C,'head_branch':a.BRANCH,'repository_id':a.REPO_ID,'head_repository_id':a.REPO_ID},'created_at':stamp(6),'updated_at':stamp(7)}
        rp,jp,ap=d/'run.json',d/'jobs.json',d/'artifacts.json'
        joblist={'total_count':1,'jobs':[j]};artlist={'total_count':1,'artifacts':[art]}
        def write():rp.write_text(json.dumps(run));jp.write_text(json.dumps(joblist));ap.write_text(json.dumps(artlist))
        write();return zp,rp,jp,ap,run,j,art,joblist,artlist,write
    def test_current_exact_metadata_fixture_and_bad_variants(self):
        with tempfile.TemporaryDirectory() as tmp,patch.object(a,'source_proof',return_value=SOURCE):
            d=Path(tmp);zp,rp,jp,ap,r,j,v,jl,al,write=self.bundle(d);args=(d,C,T,zp,rp,jp,ap);verified=a.verify_ci(*args);self.assertEqual(verified.artifact_id,9876);self.assertEqual(verified.zip_sha256,a.sha(zp));self.assertEqual(verified.proof_hashes,{n:a.sha(p) for n,p in (('run',rp),('jobs',jp),('artifacts',ap))})
            ar=v['workflow_run']
            variants=((r,'head_sha','0'*40),(r,'run_attempt',2),(r,'run_attempt',True),(r,'event','workflow_dispatch'),(r,'event','pull_request'),(r,'head_branch','dot/wave45-display-test-only-20261225'),(r,'head_branch','dot/wave45-display-test-only-v2-20261225'),(r,'path',a.WF+'@refs/heads/oneplus12'),(r,'status','in_progress'),(r,'conclusion','failure'),(r['repository'],'full_name','Other/repo'),(r['repository'],'id',1),(r['head_repository'],'full_name','Other/repo'),(r['head_repository'],'id',1),(r,'created_at','2026-12-25T01:00:00Z'),(jl,'total_count',2),(jl,'total_count',True),(jl,'jobs',[]),(j,'id',0),(j,'run_id',2),(j,'head_sha','0'*40),(j,'run_attempt',2),(j,'run_attempt',True),(j,'workflow_name','other'),(j,'head_branch','other'),(j,'labels',['macos-26']),(j,'steps',j['steps'][1:]),(j['steps'][0],'conclusion','failure'),(al,'total_count',2),(al,'total_count',True),(al,'artifacts',[]),(v,'size_in_bytes',zp.stat().st_size+1),(v,'digest','sha256:'+'f'*64),(v,'created_at','2026-12-25T00:01:00Z'),(v,'expired',True),(v,'archive_download_url','https://example.invalid/archive'),(ar,'id',1),(ar,'head_sha','f'*40),(ar,'head_branch','other'),(ar,'repository_id',1),(ar,'head_repository_id',1))
            for obj,key,bad in variants:
                old=obj[key];obj[key]=bad;write()
                with self.subTest(key=key),self.assertRaises(a.Refuse):a.verify_ci(*args)
                obj[key]=old;write()
            with zipfile.ZipFile(zp,'a') as z:z.writestr('extra.bin',b'bad')
            v['digest']='sha256:'+a.sha(zp);v['size_in_bytes']=zp.stat().st_size;write()
            with self.assertRaises(a.Refuse):a.verify_ci(*args)
    def test_old_or_tampered_manifest_rejected_even_with_matching_zip_digest_size(self):
        with tempfile.TemporaryDirectory() as tmp,patch.object(a,'source_proof',return_value=SOURCE):
            d=Path(tmp);zp,rp,jp,ap,r,j,v,jl,al,write=self.bundle(d);args=(d,C,T,zp,rp,jp,ap)
            with zipfile.ZipFile(zp) as z:files={n:z.read(n) for n in a.FILES}
            good=json.loads(files[a.META])
            for key,bad in (('schema',1),('schema',2),('repository','Other/repo'),('repository_id',1),('head_branch','dot/wave45-display-test-only-20261225'),('event','workflow_dispatch'),('run_attempt',2),('run_attempt',True),('source_sha256',{k:h for k,h in SOURCE.items() if k!=a.WF}),('source_sha256',{**SOURCE,a.WF:'0'*64}),('codesign_verified',False),('codesign_identity',{'signature':'adhoc','authority_count':1,'team_identifier':'not set'}),('codesign_identity',{'signature':'cms','authority_count':0,'team_identifier':'not set'}),('codesign_identity',{'signature':'adhoc','authority_count':0,'team_identifier':'FIXTURE'})):
                with self.subTest(key=key):
                    files[a.META]=json.dumps({**good,key:bad}).encode()
                    with zipfile.ZipFile(zp,'w') as z:
                        for n,b in files.items():z.writestr(n,b)
                    v['digest']='sha256:'+a.sha(zp);v['size_in_bytes']=zp.stat().st_size;write()
                    with self.assertRaises(a.Refuse):a.verify_ci(*args)

class SourceTests(unittest.TestCase):
    def test_actual_git_objects_and_exact_added_path_modes_hashes(self):
        # Real, disposable Git object/index fixture only; no checkout/refs in user's repo.
        with tempfile.TemporaryDirectory() as tmp:
            repo=Path(tmp);env={**os.environ,'GIT_CONFIG_GLOBAL':os.devnull,'GIT_CONFIG_NOSYSTEM':'1','GIT_CONFIG_COUNT':'0','GIT_AUTHOR_NAME':'fixture','GIT_AUTHOR_EMAIL':'fixture@example.invalid','GIT_COMMITTER_NAME':'fixture','GIT_COMMITTER_EMAIL':'fixture@example.invalid'}
            for name in ('GIT_DIR','GIT_COMMON_DIR','GIT_WORK_TREE','GIT_INDEX_FILE','GIT_OBJECT_DIRECTORY','GIT_ALTERNATE_OBJECT_DIRECTORIES','GIT_CONFIG','GIT_CONFIG_PARAMETERS'):env.pop(name,None)
            def git(*args,data=None):
                return subprocess.check_output(['git','-c','protocol.allow=never','-c','commit.gpgsign=false','-C',str(repo),*args],input=data,env=env,stderr=subprocess.DEVNULL,timeout=30).decode().strip()
            def set_blob(path,data,mode='100644'):
                oid=git('hash-object','-w','--stdin',data=data);git('update-index','--add','--cacheinfo',mode+','+oid+','+path)
            def commit(parent=None):
                tree=git('write-tree');c=git('commit-tree',tree,*(['-p',parent] if parent else []),'-m','fixture')
                return c,tree
            git('init','-q','--template=')
            set_blob('production.c',b'unchanged');set_blob('old-test.txt',b'base');base,_=commit()
            actual={path:('fixture '+path+'\n').encode() for path in a.SRC}
            for path,data in actual.items():set_blob(path,data)
            good,gt=commit(base)
            with patch.object(a,'BASE',base):
                self.assertEqual(a.source_proof(repo,good,gt),{p:a.sha_bytes(data) for p,data in actual.items()})
                with self.assertRaises(a.Refuse):a.source_proof(repo,good,'0'*40)
                # Same direct parent, but missing/extra/production modification/removal,
                # rename-like substitution, mode change, symlink or submodule forbidden.
                changes=[
                    lambda:git('update-index','--force-remove',a.WF),
                    lambda:set_blob(a.TEST_DIR+'extra.py',b'extra'),
                    lambda:set_blob('production.c',b'changed'),
                    lambda:git('update-index','--force-remove','old-test.txt'),
                    lambda:(git('update-index','--force-remove',a.WF),set_blob(a.TEST_DIR+'substitute.py',b'extra')),
                    lambda:set_blob(a.WF,actual[a.WF],'100755'),
                    lambda:set_blob(a.TEST_DIR+'README.md',b'production.c','120000'),
                    lambda:git('update-index','--cacheinfo','160000,'+good+','+a.TEST_DIR+'README.md')]
                for i,mutate in enumerate(changes):
                    with self.subTest(mutation=i):
                        git('read-tree',gt);mutate();c,t=commit(base)
                        with self.assertRaises(a.Refuse):a.source_proof(repo,c,t)
                git('read-tree',gt);c,t=commit(good)
                with self.assertRaises(a.Refuse):a.source_proof(repo,c,t)
                c,t=commit()
                with self.assertRaises(a.Refuse):a.source_proof(repo,c,t)
                # Producer verification reads actual CI checkout bytes, not a substituted index.
                git('update-ref','HEAD',good)
                for path,data in actual.items():
                    dst=repo/path;dst.parent.mkdir(parents=True,exist_ok=True);dst.write_bytes(data)
                e={'GITHUB_ACTIONS':'true','GITHUB_WORKFLOW':a.WORKFLOW,'GITHUB_JOB':a.JOB,'GITHUB_REPOSITORY':a.REPO,'GITHUB_REPOSITORY_ID':str(a.REPO_ID),'GITHUB_EVENT_NAME':a.EVENT,'GITHUB_REF':a.REF,'GITHUB_RUN_ATTEMPT':'1','GITHUB_SHA':good,'GITHUB_RUN_ID':'1234'}
                with patch.dict(os.environ,e):
                    self.assertEqual(a.ci_identity(repo),(good,gt,1234,{p:a.sha_bytes(b) for p,b in actual.items()}))
                    for key in e:
                        with self.subTest(env=key),patch.dict(os.environ,{key:'0'}),self.assertRaises(a.Refuse):a.ci_identity(repo)
                    for path,b in actual.items():
                        dst=repo/path;dst.write_bytes(b+b'tamper')
                        with self.subTest(tampered=path),self.assertRaises(a.Refuse):a.ci_identity(repo)
                        dst.write_bytes(b)
class MailboxTests(unittest.TestCase):
    def setup_gate(self,mode='clean'):
        blob=b'a'*8192;p={'name':g.PROBE,'path':g.COMMAND,'size':len(blob),'tail_offset':4096,'prefix_sha256':a.sha_bytes(blob[:4096]),'suffix_sha256':a.sha_bytes(blob[4096:]),'full_sha256':a.sha_bytes(blob),'expected_digest_sha256':g.EXPECTED_SHA}
        m={'source_commit':C,'source_tree':T,'token':'1'*32,'profile':'live','root_sha256':'2'*64,'kernel_sha256':'3'*64,'kernel_uuid':'fixture-kernel','userland_proof':{**{f'core{i}':{} for i in range(14)},g.PROBE:{k:p[k] for k in ('size','tail_offset','prefix_sha256','suffix_sha256')}},'userland_sha256':{g.PROBE:p['full_sha256']}}
        proof={'purpose':'test_only_apfs_prepared_no_payload_no_deployment','release_eligible':False,'source_commit':C,'source_tree':T,'test_root_sha256':m['root_sha256'],'kernel_sha256':m['kernel_sha256'],'probe_runtime_proof':p}
        class Tport:
            checked_live=True;last_seq=50
            def __init__(self):self.calls=[]
            def call(self,c):
                self.calls.append(c);self.last_seq+=1
                if mode=='uncertain':raise g.ProbeStop('fixture uncertain transport')
                if mode=='ambiguous':self.last_seq+=1
                if c==g.COMMAND:
                    if mode=='timeout':return ['wdp1 backend=waffle_fd750 uid=501','wdp1 stop=completion_timeout'],124,1.0
                    if mode=='bad_receipt':return [],0,1.0
                    return receipts(),0,1.0
                return [b'b'*4096 if mode=='mismatch' else blob[:4096]],0,1.0
        class R:
            def __init__(self):self.identity={'source_commit':C,'source_tree':T,'package_token':m['token'],'kernel_uuid':m['kernel_uuid'],'osversion':'23G90'};self.results=[SimpleNamespace(id=x,status='PASS') for x in ('transport','build.kernel_package',*(f'build.files.core{i}' for i in range(14)))]
            def add(self,i,s,scope,detail,**metrics):self.results.append(SimpleNamespace(id=i,status=s,metrics=metrics))
        return Tport(),R(),m,proof,lambda rows,off,size:rows[0]
    def test_exact_allowlist_rejects_args_and_other_commands(self):
        t,r,m,p,parse=self.setup_gate();self.assertTrue(g.extra_allowed(g.COMMAND,m,p));self.assertTrue(g.extra_allowed('cat '+g.COMMAND+' 0',m,p));self.assertTrue(g.extra_allowed('cat '+g.COMMAND+' 4096',m,p))
        for cmd in (g.COMMAND+' test',g.COMMAND+';id','cat '+g.COMMAND+' 1','cat /etc/passwd 0','sysctl -a','oem screenshot','waffle_probe audio','waffle_probe telephony'):
            self.assertFalse(g.extra_allowed(cmd,m,p))
    def test_three_exact_calls_then_reuse_refused(self):
        t,r,m,p,parse=self.setup_gate();o=g.OneShot();v=o.run(t,r,m,p,parse,authorized_exact_role_context=True);self.assertEqual(v['status'],'PASS');self.assertEqual(t.calls,['cat '+g.COMMAND+' 0','cat '+g.COMMAND+' 4096',g.COMMAND])
        with self.assertRaises(g.ProbeStop):o.run(t,r,m,p,parse,authorized_exact_role_context=True)
        self.assertEqual(len(t.calls),3)
    def test_unauthorized_and_incomplete_identity_no_calls(self):
        t,r,m,p,parse=self.setup_gate();o=g.OneShot()
        with self.assertRaises(g.ProbeStop):o.run(t,r,m,p,parse)
        r.results.pop()
        with self.assertRaises(g.ProbeStop):o.run(t,r,m,p,parse,authorized_exact_role_context=True)
        self.assertEqual(t.calls,[])
    def test_uncertain_mismatch_ambiguity_and_probe_timeout_no_replay(self):
        for mode,n in (('uncertain',1),('mismatch',1),('ambiguous',1),('timeout',3),('bad_receipt',3)):
            with self.subTest(mode=mode):
                t,r,m,p,parse=self.setup_gate(mode);o=g.OneShot()
                with self.assertRaises(g.ProbeStop):o.run(t,r,m,p,parse,authorized_exact_role_context=True)
                self.assertEqual(len(t.calls),n)
                with self.assertRaises(g.ProbeStop):o.run(t,r,m,p,parse,authorized_exact_role_context=True)
                self.assertEqual(len(t.calls),n)
if __name__=='__main__':unittest.main(verbosity=2)