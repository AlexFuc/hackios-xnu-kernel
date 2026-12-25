#!/usr/bin/env python3
"""Actual host mkapfs/APFS-reader fixtures; no real candidate, no device."""
import hashlib,json,os,stat,struct,sys,tempfile,unittest
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parent))
import prepare_test_root as p
import display_diag_artifact as a
TOOLS=Path(os.environ.get('WDP_APFS_TOOLS','/mnt/d/IOS-OnePlus12/ref/k90-userland-src/userland/tools/apfs'))
BLOB=b'synthetic-offscreen-test-binary-ONLY'*300 # not Mach-O, never installable through actual CI verifier
class Test(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not (TOOLS/'mkapfs.py').is_file():raise unittest.SkipTest('local APFS tools unavailable')
        p.waffle_root.load_apfs_tools(TOOLS)
    def write_tree(self,d,name,add=False,mutate=False,mode=False):
        import mkapfs
        root=mkapfs.Node('',stat.S_IFDIR|0o755);bin=mkapfs.Node('bin',stat.S_IFDIR|0o755);etc=mkapfs.Node('etc',stat.S_IFDIR|0o755);fw=mkapfs.Node('fw',stat.S_IFDIR|0o755);root.children.update({'bin':bin,'etc':etc,'fw':fw})
        sources=d/(name+'-sources');sources.mkdir();f=sources/'ordinary';f.write_bytes((b'changed' if mutate else b'known userland fixture content')*800);node=mkapfs.Node('ordinary',stat.S_IFREG|0o755,source=f);node.uid=501;node.gid=501;bin.children['ordinary']=node
        x=sources/'conf';x.write_bytes(b'fixed fixture configuration');etc.children['conf']=mkapfs.Node('conf',stat.S_IFREG|0o644,source=x)
        etc.children['alias']=mkapfs.Node('alias',stat.S_IFLNK|0o777,target=b'conf')
        if add:
            p.install_test_node(root,BLOB,sources)
            if mode:bin.children[p.PROBE].mode=stat.S_IFREG|0o644
        out=d/(name+'.apfs')
        with tempfile.TemporaryFile() as spool:
            v=mkapfs.Volume(0,'Boot',root,True,1,spool,['fw']);c=mkapfs.Container([v],128,name);c.layout();c.write(str(out))
        return out
    def test_actual_apfs_only_one_added_fixture(self):
        with tempfile.TemporaryDirectory() as tmp:
            d=Path(tmp);normal=self.write_tree(d,'normal');test=self.write_tree(d,'with-probe',True)
            q=p.verify_only_addition(normal,test,BLOB,TOOLS);self.assertEqual(q['added_path'],'/annibale/bin/waffle_display_diag');self.assertEqual(q['installed_sha256'],a.sha_bytes(BLOB));self.assertGreaterEqual(q['preserved_records'],7)
    def test_actual_apfs_changed_other_file_or_mode_fail_closed(self):
        with tempfile.TemporaryDirectory() as tmp:
            d=Path(tmp);normal=self.write_tree(d,'normal');changed=self.write_tree(d,'changed',True,True);wrong=self.write_tree(d,'wrong-mode',True,False,True)
            for path in (changed,wrong):
                with self.subTest(path=path.name),self.assertRaises(a.Refuse):p.verify_only_addition(normal,path,BLOB,TOOLS)
    def test_existing_probe_never_replace(self):
        import mkapfs
        with tempfile.TemporaryDirectory() as tmp:
            d=Path(tmp);r=mkapfs.Node('',stat.S_IFDIR|0o755);r.children['bin']=mkapfs.Node('bin',stat.S_IFDIR|0o755);p.install_test_node(r,BLOB,d)
            with self.assertRaises(a.Refuse):p.install_test_node(r,b'other',d)
    def test_actual_normal_manifest_shape_aliases_and_hashes_fixture(self):
        import mkapfs
        with tempfile.TemporaryDirectory() as tmp:
            d=Path(tmp);cand=d/'normal-fixture';cand.mkdir();stage=d/'input-fixture';stage.mkdir();root=mkapfs.Node('',stat.S_IFDIR|0o755);installed={};mapping={}
            for name,apfs_path in p.NORMAL_PATHS.items():
                f=stage/name;f.write_bytes(('only synthetic fixture '+name).encode());h=a.sha(f);installed[name]={'path':apfs_path,'sha256':h};mapping[name]=h
                node=root;parts=apfs_path[1:].split('/')
                for part in parts[:-1]:
                    if part not in node.children:node.children[part]=mkapfs.Node(part,stat.S_IFDIR|0o755)
                    node=node.children[part]
                node.children[parts[-1]]=mkapfs.Node(parts[-1],stat.S_IFREG|0o755,source=f)
            normal=cand/'root-wave45.apfs';container=mkapfs.Container([mkapfs.Volume(0,'Boot',root,False,1)],128,'normal-fixture');container.layout();container.write(str(normal))
            base=d/'base-fixture';base.write_bytes(b'not actual base');kernel=cand/'kernel.bin';kernel.write_bytes(b'not an actual kernel');commit='1'*40;tree='2'*40
            accept={'source_commit':commit,'source_tree':tree,'profile':'live','root_sha256':a.sha(normal),'kernel_sha256':a.sha(kernel),'userland_sha256':mapping}
            prepared={'source_commit':commit,'source_tree':tree,'files':{'base.apfs':a.sha(base),'kernel.bin':a.sha(kernel),normal.name:a.sha(normal)},'installed_userland':installed}
            a.savej(cand/'acceptance.json',accept);a.savej(cand/'prepared.json',prepared);complete={'source_commit':commit,'source_tree':tree,'state':'packed_unbooted','acceptance_sha256':a.sha(cand/'acceptance.json'),'prepared_sha256':a.sha(cand/'prepared.json'),'outputs':{normal.name:a.sha(normal)}};a.savej(cand/'complete.json',complete)
            self.assertEqual(p.verify_normal(cand,commit,tree,base,stage,TOOLS)[0],normal)
            (stage/'SwitchToColorOS-Info.plist').write_bytes(b'changed')
            with self.assertRaises(a.Refuse):p.verify_normal(cand,commit,tree,base,stage,TOOLS)
    def test_existing_resident_fit_gate_with_synthetic_kernel(self):
        with tempfile.TemporaryDirectory() as tmp:
            d=Path(tmp);root=self.write_tree(d,'test',True);size=(root.stat().st_size+0x3fff)&~0x3fff
            def kernel(name,vsize):
                f=d/name;f.write_bytes(struct.pack('<8I',0xfeedfacf,0x0100000c,0,2,1,72,0,0)+struct.pack('<II16sQQQQIIII',0x19,72,b'__TEXT',p.pack_waffle.RESIDENT_BASE,vsize,0,0,0,0,0,0));return f
            good=kernel('fixture-kernel-good',p.pack_waffle.RESIDENT_SAFE_MAX-size-0x4000);r=p.pack_waffle.check_resident_fit(good,root);self.assertEqual(r[2],(p.pack_waffle.RESIDENT_LIMIT-p.pack_waffle.RESIDENT_SAFE_MAX)+0x4000)
            bad=kernel('fixture-kernel-over',p.pack_waffle.RESIDENT_SAFE_MAX-size+0x4000)
            with self.assertRaises(AssertionError):p.pack_waffle.check_resident_fit(bad,root)
if __name__=='__main__':unittest.main(verbosity=2)