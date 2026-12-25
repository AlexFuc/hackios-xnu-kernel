#!/usr/bin/env python3
"""Test-only allowlist and one-shot bridge for an already-authorized exact live controller.
No standalone device CLI, no USB/shell transport construction. Do not import in production controllers.
"""
import hashlib,re
from parse_probe_summary import parse_completed_rows,EXPECTED_SHA
PROBE='waffle_display_diag';COMMAND='/annibale/bin/'+PROBE
HEX64=re.compile(r'[a-f0-9]{64}');TOKEN=re.compile(r'[a-f0-9]{32}');HEX40=re.compile(r'[a-f0-9]{40}')
class ProbeStop(RuntimeError):pass
def require(ok,msg):
    if not ok:raise ProbeStop(msg)

def exact_proof(manifest,pack_proof):
    require(pack_proof.get('purpose')=='test_only_apfs_prepared_no_payload_no_deployment' and pack_proof.get('release_eligible') is False,'missing test-only preparation provenance')
    p=pack_proof.get('probe_runtime_proof',{});q=manifest.get('userland_proof',{}).get(PROBE,{})
    require(set(p)=={'name','path','size','tail_offset','prefix_sha256','suffix_sha256','full_sha256','expected_digest_sha256'} and p['name']==PROBE and p['path']==COMMAND,'probe identity differs')
    require(type(p['size']) is int and 0<p['size']<=12*1024*1024 and type(p['tail_offset']) is int and p['tail_offset']==max(0,p['size']-4096),'invalid executable proof bounds')
    require(all(isinstance(p[k],str) and HEX64.fullmatch(p[k]) for k in ('prefix_sha256','suffix_sha256','full_sha256','expected_digest_sha256')) and p['expected_digest_sha256']==EXPECTED_SHA,'test digest identity differs')
    require(q=={k:p[k] for k in ('size','tail_offset','prefix_sha256','suffix_sha256')} and manifest.get('userland_sha256',{}).get(PROBE)==p['full_sha256'],'candidate manifest does not pin added test executable')
    require(manifest.get('source_commit')==pack_proof.get('source_commit') and manifest.get('source_tree')==pack_proof.get('source_tree') and manifest.get('root_sha256')==pack_proof.get('test_root_sha256') and manifest.get('kernel_sha256')==pack_proof.get('kernel_sha256'),'test-only candidate root/kernel/source differ')
    require(HEX40.fullmatch(manifest.get('source_commit','')) and HEX40.fullmatch(manifest.get('source_tree','')) and TOKEN.fullmatch(manifest.get('token','')) and manifest.get('profile')=='live','unknown candidate identity')
    return p

def extra_allowed(command,manifest,pack_proof):
    """Only the fixed zero-argument probe and its exact two binary-edge sample commands.
    Caller must bind candidate/provenance and authorized live context before using these in its allowlist.
    """
    try:p=exact_proof(manifest,pack_proof)
    except (ProbeStop,KeyError,TypeError,ValueError):return False
    return command in (COMMAND,f'cat {COMMAND} 0',f'cat {COMMAND} {p["tail_offset"]}')

class OneShot:
    def __init__(self):self.used=False
    def run(self,t,report,manifest,pack_proof,parse_cat,*,authorized_exact_role_context=False):
        """Call only under existing exclusive physical controller, exact new complete SHA authorized and consumed.
        Caller must persist its consumption marker and verify actual artifact provenance before this call.
        Never call via old v31-v44 acceptance nor retry an uncertain or failed sequence.
        """
        require(not self.used and authorized_exact_role_context is True,'no verified one-time test-only live role approval')
        p=exact_proof(manifest,pack_proof);identity=report.identity;passed={x.id for x in report.results if x.status=='PASS'}
        core={'build.files.'+n for n in manifest['userland_proof'] if n!=PROBE}
        require(getattr(t,'checked_live',False) and type(t.last_seq) is int and t.last_seq>0 and {'transport','build.kernel_package'}<=passed and len(core)>=14 and core<=passed,'normal exact live acceptance/core identity missing')
        require(identity.get('source_commit')==manifest['source_commit'] and identity.get('source_tree')==manifest['source_tree'] and identity.get('package_token')==manifest['token'] and identity.get('kernel_uuid')==manifest.get('kernel_uuid') and identity.get('osversion')=='23G90','actual live identity differs')
        self.used=True # Any exception, uncertainty or failed evidence irrevocably consumes this instance.
        def completed(cmd):
            require(extra_allowed(cmd,manifest,pack_proof),'non-test mailbox command refused');prev=t.last_seq
            rows,rc,_=t.call(cmd) # Existing transport owns unique sequence/start/exit/no dropped/no later; Stop propagates.
            require(type(t.last_seq) is int and t.last_seq==prev+1,'ambiguous probe mailbox sequence')
            return rows,rc
        for tag,off in (('prefix',0),('suffix',p['tail_offset'])):
            if tag=='suffix' and off==0:
                # Identical required prefix/suffix only when small exact executable; never send duplicate edge command.
                require(p['prefix_sha256']==p['suffix_sha256'],'contradictory same-offset proof');continue
            rows,rc=completed(f'cat {COMMAND} {off}');require(rc==0,'test binary edge read not completed successfully')
            try:got=hashlib.sha256(parse_cat(rows,off,p['size'])).hexdigest()
            except (ValueError,TypeError):raise ProbeStop('test binary edge sample incomplete; no replay') from None
            require(got==p[tag+'_sha256'],'test binary edge sample digest mismatch; no replay')
        report.add('build.files.'+PROBE,'PASS','identity_sample_only','Exact test-only installed file size and first/last sample SHA match; host full APFS digest separately required.')
        rows,rc=completed(COMMAND)
        try:receipt=parse_completed_rows(rows,rc,'waffle_fd750')
        except (ValueError,TypeError,KeyError):raise ProbeStop('test-only fixed probe receipt incomplete; no replay') from None
        for case in receipt['cases']:
            report.add('display.offscreen.'+case['case'],case['status'],'fixed_synthetic_gpu_readback','Exact synthetic target comparison only; not native screenshot or optical display.',pixels=case['pixels'],mismatch=case['mismatch'],black=case['black'],sentinel=case['unwritten_sentinel'],stale=case['stale_previous_pixel_candidates'],wrong=case['other_expected_pixel_candidates'],expected_sha256=case['expected_sha256'],actual_sha256=case['actual_sha256'],bbox=case['bbox'])
        for name in receipt['not_observed']:report.add('display.offscreen.'+name,'SKIP','fixed_synthetic_gpu_readback','Not observed; no retry.')
        report.add('display.offscreen.summary',receipt['status'],'fixed_synthetic_gpu_readback','Fixed offscreen probe only; no screen/optical inference.',exit_code=rc)
        require(receipt['status']!='FAIL','test-only probe failed/uncertain; stop without replay or later commands')
        return receipt