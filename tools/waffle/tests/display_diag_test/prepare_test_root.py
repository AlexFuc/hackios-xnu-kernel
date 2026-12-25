#!/usr/bin/env python3
"""Build a test-only APFS root from independently verified normal Wave45 and test CI inputs.
No deployment/payload/boot command; no production packing changes. This is a local preparation gate.
"""
from __future__ import annotations
import argparse,hashlib,json,os,stat,sys,tempfile
from pathlib import Path
import display_diag_artifact as artifact
BASE=artifact.BASE;PROBE=artifact.BIN;PROBE_PATH='bin/'+PROBE
# Exact W44 production builder's 19 staged input26/AIR outputs and installed path aliases.
NORMAL_PATHS={
    'AnnibaleAudio':'/lib/AnnibaleAudio.driver/AnnibaleAudio', 'AnnibaleMetal':'/lib/AnnibaleMetal.bundle/AnnibaleMetal',
    **{n:'/bin/'+n for n in ('input26-service','waffle_probe','waffle_anisetted')},
    **{n:'/lib/'+n for n in ('libannibale-audiomxd26.dylib','libannibale-compass26.dylib','libannibale-media.dylib','libannibale-oslog.dylib','libannibale-sbmetal-experiment.dylib','libannibale-statusbar.dylib','libannibale-store26.dylib','libannibale-waffle-bb26.dylib','libannibaleair.dylib','libannibalemetal.dylib')},
    **{a:'/apps/SwitchToColorOS.app/'+b for a,b in (
        ('SwitchToColorOS','SwitchToColorOS'),('SwitchToColorOS-AppIcon60x60@2x.png','AppIcon60x60@2x.png'),('SwitchToColorOS-AppIcon60x60@3x.png','AppIcon60x60@3x.png'),('SwitchToColorOS-Info.plist','Info.plist'))},
}
ROOT=Path(__file__).resolve().parents[2];sys.path.insert(0,str(ROOT))
import waffle_root,pack_waffle
from display_diag_artifact import need,sha,sha_bytes,savej,readj,regular,Refuse

def install_test_node(root,data,scratch):
    """Pure single additional non-autostart executable node. Never replace an existing file."""
    import mkapfs
    d=root.children.get('bin');need(d is not None and stat.S_ISDIR(d.mode) and PROBE not in d.children,'base /bin absent or diagnostic already present')
    f=scratch/PROBE
    with f.open('xb') as o:o.write(data)
    node=mkapfs.Node(PROBE,stat.S_IFREG|0o755,source=f);node.uid=0;node.gid=0;d.children[PROBE]=node

def logical_tree(path,apfs_tools):
    """Read all logical bytes, modes, owner/group, semantic xattr values. Not physical layout/OID/UUID/parent count."""
    v=waffle_root.volume(path,apfs_tools=apfs_tools);rows={};seen=set()
    def visit(path,oid):
        inode=v.inode(oid);need(path not in rows,'duplicate APFS directory entries')
        need(inode.is_dir or inode.is_reg or inode.is_link,'unsupported APFS inode type')
        xattrs={k:{'flags':int(inode.xattrs[k][0]),'sha256':sha_bytes(v.xattr_bytes(oid,k,inode.xattrs))} for k in inode.xattrs}
        row={'mode':inode.mode,'uid':inode.owner,'gid':inode.group,'xattr_sha256':xattrs,'sha256':None,'size':None}
        if inode.is_reg or inode.is_link:
            data=inode.contents();row['sha256']=sha_bytes(data);row['size']=len(data)
        rows[path]=row
        if inode.is_dir:
            need(oid not in seen,'directory recursion');seen.add(oid)
            for name,ino,_ in v.dir_entries(oid):visit(path+'/'+name if path else name,ino)
    visit('',2);return rows

def verify_only_addition(normal,test,blob,apfs_tools):
    a=logical_tree(normal,apfs_tools);b=logical_tree(test,apfs_tools)
    need(PROBE_PATH not in a and set(b)==set(a)|{PROBE_PATH},'APFS test-only path delta is not exactly one new probe')
    expected={'mode':stat.S_IFREG|0o755,'uid':0,'gid':0,'xattr_sha256':{},'sha256':sha_bytes(blob),'size':len(blob)}
    # mkapfs may compress the executable; semantic decompressed bytes already verified. Reject non-compression xattrs.
    row=b[PROBE_PATH];need(set(row['xattr_sha256'])<= {'com.apple.decmpfs','com.apple.ResourceFork'},'unexpected diagnostic xattrs')
    need({k:v for k,v in row.items() if k!='xattr_sha256'}=={k:v for k,v in expected.items() if k!='xattr_sha256'},'APFS diagnostic bytes/permissions differ')
    for k,v in a.items():need(v==b[k], 'non-test logical filesystem record changed')
    return {'preserved_records':len(a),'added_path':'/annibale/'+PROBE_PATH,'installed_sha256':row['sha256'],'mode':'0755','uid':0,'gid':0,'logical_scope':'path, mode, uid, gid, size, content SHA, semantic xattr values; not raw APFS layout'}

def verify_normal(candidate,commit,tree,base_root,input26,apfs_tools):
    """Require actual normal packed candidate derived from same exact test commit; upstream full CI and normal packer verification still required."""
    c=readj(candidate/'complete.json');m=readj(candidate/'acceptance.json');p=readj(candidate/'prepared.json')
    for v in (c,m,p):need(v.get('source_commit')==commit and v.get('source_tree')==tree,'normal candidate source differs')
    need(c.get('state')=='packed_unbooted' and c.get('acceptance_sha256')==sha(candidate/'acceptance.json') and c.get('prepared_sha256')==sha(candidate/'prepared.json') and m.get('profile')=='live','normal candidate manifest/complete linkage differs')
    files=p.get('files',{});need(isinstance(files,dict) and files.get('base.apfs')==sha(base_root),'normal stable base image differs')
    root_names=[n for n in c.get('outputs',{}) if re_full_root(n)]
    need(len(root_names)==1,'normal root output missing/ambiguous');normal_root=regular(candidate/root_names[0],128*1024*1024)
    kernel=regular(candidate/'kernel.bin',128*1024*1024)
    need(sha(normal_root)==m.get('root_sha256')==files.get(root_names[0])==c['outputs'][root_names[0]] and sha(kernel)==m.get('kernel_sha256')==files.get('kernel.bin'),'normal root/kernel digest mismatch')
    need(not(input26/PROBE).exists(),'production input26 staging must not contain diagnostic executable')
    supplied=p.get('installed_userland');need(isinstance(supplied,dict) and set(supplied)==set(NORMAL_PATHS),'normal installed userland proof incomplete')
    # Existing prepared schema's 19 basenames; checks full bytes of the actual staged input files against normal packer's digest.
    normal_volume=waffle_root.volume(normal_root,apfs_tools=apfs_tools)
    installed_hashes={}
    for name,entry in supplied.items():
        need(Path(name).name==name and isinstance(entry,dict) and set(entry)=={'path','sha256'} and entry['path']==NORMAL_PATHS[name] and artifact.HEX64.fullmatch(entry['sha256']),'normal installed proof shape')
        h=entry['sha256'];need(sha(regular(input26/name,128*1024*1024))==h,'normal staged userland digest differs')
        hit=normal_volume.lookup(entry['path']);need(hit is not None and hit[1]==8 and sha_bytes(normal_volume.inode(hit[0]).contents())==h,'normal APFS installed digest differs');installed_hashes[name]=h
    need(m.get('userland_sha256')==installed_hashes,'normal acceptance installed userland mapping differs')
    return normal_root,kernel,sha(candidate/'complete.json')

def re_full_root(n):return isinstance(n,str) and n=='root-wave45.apfs'

def prepare(args):
    need(args.output_root.name=='root-wave45-display-test.apfs' and not args.output_root.exists() and not args.output_proof.exists(),'new explicitly named local test root required')
    va=artifact.verify_ci(args.repo,args.commit,args.tree,args.zip,args.run,args.jobs,args.artifacts)
    norm,kernel,norm_c=verify_normal(args.normal_candidate,args.commit,args.tree,args.base_root,args.input26_artifacts,args.apfs_tools)
    # Source artifacts and original production rebuild are verified by upstream normal packer first.
    load=waffle_root.install_input26
    def test_install(root,artifacts,scratch):
        load(root,artifacts,scratch);install_test_node(root,va.binary,scratch)
    args.output_root.parent.mkdir(parents=False,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output_root.parent,prefix='display-test-root-') as tmp:
        staged=Path(tmp)/args.output_root.name
        # Isolated test process only; no edits to waffle_root or default install paths.
        waffle_root.install_input26=test_install
        try:waffle_root.rebuild(args.base_root,args.firmware,staged,apfs_tools=args.apfs_tools,input26_artifacts=args.input26_artifacts)
        finally:waffle_root.install_input26=load
        check=verify_only_addition(norm,staged,va.binary,args.apfs_tools)
        rel,rd,headroom=pack_waffle.check_resident_fit(kernel,staged)
        digest=sha(staged);n=len(va.binary);tail=max(0,n-4096)
        proof={'schema':1,'purpose':'test_only_apfs_prepared_no_payload_no_deployment','source_commit':args.commit,'source_tree':args.tree,'base_normal_complete_sha256':norm_c,'base_normal_root_sha256':sha(norm),'test_root_sha256':digest,'kernel_sha256':sha(kernel),'kernel_high':rel,'root_size':rd,'resident_headroom':headroom,'test_artifact':{'run_id':va.run_id,'artifact_id':va.artifact_id,'raw_zip_sha256':va.zip_sha256,'proof_hashes':va.proof_hashes,'contract':va.contract},'installed':check,'probe_runtime_proof':{'name':PROBE,'path':'/annibale/'+PROBE_PATH,'size':n,'tail_offset':tail,'prefix_sha256':sha_bytes(va.binary[:4096]),'suffix_sha256':sha_bytes(va.binary[tail:]),'full_sha256':sha_bytes(va.binary),'expected_digest_sha256':sha_bytes(va.expected)},'release_eligible':False,'requires':'new exact candidate manifest/token, verified full CI/artifact provenance, payload fit/loader check and informed user consent before any actual RAM boot'}
        # Atomic hardlink into explicitly chosen same filesystem; no overwrite and no boot payload produced.
        os.link(staged,args.output_root);savej(args.output_proof,proof)
    return proof

def main():
    p=argparse.ArgumentParser(description=__doc__)
    for name in ('repo','zip','run','jobs','artifacts','normal-candidate','base-root','input26-artifacts','apfs-tools','output-root','output-proof'):p.add_argument('--'+name,type=Path,required=True)
    p.add_argument('--firmware',type=Path);p.add_argument('--commit',required=True);p.add_argument('--tree',required=True)
    a=p.parse_args()
    try:prepare(a);print('TEST-ONLY APFS prepared; not full candidate, not payload, no device');return 0
    except (ValueError,KeyError,TypeError,OSError,AssertionError) as e:print('REFUSED: '+str(e)[:160],file=sys.stderr);return 3
if __name__=='__main__':raise SystemExit(main())