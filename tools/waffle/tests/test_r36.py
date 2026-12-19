"""Host regressions for Waffle command lines, ramdisk and AudioReach."""
import hashlib
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import pack_waffle as pack
from camera_profiles import HEADER, FRONT
from uefi_dualboot_prep import main as plan_dualboot, validate_boot_image
from waffle_root import DEFAULT_APFS, INPUT26_TARGETS, inspect_root, load_apfs_tools, rebuild, volume

STAGE = pack.WORKSPACE_ROOT / 'stageB'
NEW = STAGE / 'images/root-r36-fw.apfs'
OLD = STAGE / 'images/root-r34.apfs'


class WaffleTests(unittest.TestCase):
    def test_profiles(self):
        for profile in pack.PROFILE_SPECS:
            cmd = pack.build_cmdline(profile, perf=True, bt_addr='')
            pack.validate_cmdline(profile, cmd)
            self.assertEqual('bb_sim_activation=1' in cmd, profile in ('live', 'full'))
            self.assertNotIn('adreno8_ifpc=1', cmd)
        cmd = pack.build_cmdline('live', extra_args=['bb_sim_activation=0'])
        self.assertNotIn('bb_sim_activation=1', cmd)
        with self.assertRaises(ValueError):
            pack.validate_cmdline('live', 'embedded\0argument')

    def test_resident_segments(self):
        segment = struct.pack('<II16sQQQQIIII', 0x19, 72, b'__TEXT',
                              pack.RESIDENT_BASE, 0x1000, 0, 0, 5, 5, 0, 0)
        header = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0, 2, 1, len(segment), 0, 0)
        with tempfile.TemporaryDirectory() as tmp:
            root, kernel = Path(tmp) / 'root.apfs', Path(tmp) / 'kernel.bin'
            root.write_bytes(bytes(4096))
            kernel.write_bytes(header + segment)
            self.assertEqual(pack.check_resident_fit(kernel, root)[:2], (4096, 4096))
            for invalid in (header + segment[:-1], header + bytes(72)):
                kernel.write_bytes(invalid)
                with self.assertRaises(ValueError):
                    pack.check_resident_fit(kernel, root)

    def test_dualboot_preflight(self):
        header = bytearray(4096)
        struct.pack_into('<8s4I', header, 0, b'ANDROID!', 4096, 0, 0, 1584)
        struct.pack_into('<I', header, 40, 4)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'candidate.img'
            path.write_bytes(header)
            with self.assertRaisesRegex(ValueError, 'truncated'):
                validate_boot_image(path)
            path.write_bytes(header + bytes(4096))
            self.assertEqual(validate_boot_image(path)['header_version'], 4)
            for name in ('dtbo_a', 'dtbo_b'):
                (Path(tmp) / f'{name}.orig.img').write_bytes(b'backup')
            args = ['--verify-image', str(path), '--backup-dir', tmp,
                    '--no-dry-run', '--i-understand-flash-risk']
            self.assertEqual(plan_dualboot(args), 2)
            self.assertEqual(plan_dualboot(args + ['--active-slot', 'a']), 2)

    def test_rebuild_firmware(self):
        apfs_tools = Path(os.environ.get('WAFFLE_TEST_APFS_TOOLS', DEFAULT_APFS))
        if not (apfs_tools / 'mkapfs.py').is_file():
            self.skipTest('K90 APFS tools required')
        load_apfs_tools(apfs_tools)
        import mkapfs

        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            base, output = work / 'base.apfs', work / 'output.apfs'
            tree = mkapfs.Node('', stat.S_IFDIR | 0o755)
            original = work / 'original'
            original.write_bytes(b'original data')
            node = mkapfs.Node('original', stat.S_IFREG | 0o600, source=original)
            node.uid, node.gid = 501, 20
            tree.children['original'] = node
            tree.children['fw'] = mkapfs.Node('fw', stat.S_IFDIR | 0o755)
            artifacts = work / 'input26'
            artifacts.mkdir()
            for path in INPUT26_TARGETS:
                directory = tree
                parts = path.split('/')
                for part in parts[:-1]:
                    directory = directory.children.setdefault(part, mkapfs.Node(part, stat.S_IFDIR | 0o755))
                name = parts[-1]
                directory.children[name] = mkapfs.Node(name, stat.S_IFREG | 0o755, source=original)
                payload = name.encode('ascii')
                (artifacts / name).write_bytes(payload)
                (artifacts / (name + '.sha256')).write_text(
                    f'{hashlib.sha256(payload).hexdigest()}  {name}\n', encoding='ascii')
            container = mkapfs.Container([mkapfs.Volume(0, 'Boot', tree, False, 1)], 128, 'base')
            container.layout()
            container.write(str(base))

            firmware = work / 'input-fw'
            sensors = firmware / 'sns' / 'odm'
            sensors.mkdir(parents=True)
            manifest = sensors.parent / 'MANIFEST'
            manifest.write_text('odm/test.json\n', encoding='utf-8')
            (sensors / 'test.json').write_bytes(b'{}')
            (firmware / 'imx615.tab').write_bytes(HEADER.pack(
                b'WCAMTAB1', HEADER.size, 16, 22, 0x615, 1, 3280, 2464, 4, 43,
                30000, 3768, 2512, 286520000, 0, 0, 0, 0, 0, b'\x01' * 32))
            for name in ('bdwlan.b0c', 'amss20.bin', 'regdb.bin'):
                (firmware / name).write_bytes(b'test fixture')

            manifest.write_text('../original\n', encoding='utf-8')
            with self.assertRaisesRegex(ValueError, 'invalid sensor manifest path'):
                rebuild(base, firmware, output, apfs_tools=apfs_tools)
            self.assertFalse(output.exists())
            manifest.write_text('odm/test.json\n', encoding='utf-8')
            digest = artifacts / 'input26-service.sha256'
            good_digest = digest.read_bytes()
            digest.write_bytes(b'0' * 64)
            with self.assertRaisesRegex(ValueError, 'invalid input26 artifact digest'):
                rebuild(base, firmware, output, apfs_tools=apfs_tools, input26_artifacts=artifacts)
            self.assertFalse(output.exists())
            digest.write_bytes(good_digest)
            rebuild(base, firmware, output, apfs_tools=apfs_tools, input26_artifacts=artifacts)
            result = volume(output, apfs_tools=apfs_tools)
            original_after = result.inode(result.lookup('/original')[0])
            self.assertEqual((original_after.mode, original_after.owner, original_after.group),
                             (stat.S_IFREG | 0o600, 501, 20))
            self.assertEqual(original_after.contents(), original.read_bytes())
            self.assertIsNotNone(result.lookup('/fw/' + FRONT))
            self.assertIsNotNone(result.lookup('/fw/sns/odm/test.json'))
            for path in INPUT26_TARGETS:
                built = result.inode(result.lookup('/' + path)[0])
                self.assertEqual(built.contents(), (artifacts / Path(path).name).read_bytes())
                self.assertEqual(built.mode, stat.S_IFREG | 0o755)

    @unittest.skipUnless(NEW.exists() and OLD.exists(), 'local images required')
    def test_images(self):
        with self.assertRaisesRegex(ValueError, 'bdwlan.b0c'):
            inspect_root(OLD)
        inspect_root(NEW)
        def entries(v, oid=2, path=''):
            for name, child, kind in v.dir_entries(oid):
                key = path + '/' + name
                if key == '/fw':
                    continue
                i = v.inode(child)
                yield key, i.mode, i.owner, i.group, i.contents() if kind != 4 else None
                if kind == 4:
                    yield from entries(v, child, key)
        self.assertTrue(sorted(entries(volume(NEW))) == sorted(entries(volume(OLD))))

    @unittest.skipUnless((STAGE / 'payload/stageR36_fw_live.bin').exists(), 'local payload required')
    def test_payload(self):
        data = (STAGE / 'payload/stageR36_fw_live.bin').read_bytes()
        self.assertEqual(struct.unpack_from('<4sI', data), (b'XNUP', len(data)-8))
        parts = {}
        pos = 8
        while pos < len(data):
            name, size, _ = struct.unpack_from('<16sII', data, pos)
            pos += 24
            parts[name.rstrip(b'\0')] = data[pos:pos+size]
            pos += (size+15) & ~15
        self.assertEqual(pos, len(data))
        self.assertTrue(parts[b'ramdisk'] == NEW.read_bytes())
        self.assertTrue(parts[b'kernel'] == (STAGE / 'images/kernel-r35-extracted.bin').read_bytes())
        self.assertIn(b'fb_beat=0', parts[b'cmdline'])
        self.assertIn(b'bb_sim_activation=1', parts[b'cmdline'])

    @unittest.skipUnless(shutil.which('gcc'), 'host gcc required')
    def test_priming(self):
        source = (TOOLS.parents[1] / 'xnu/files/bsd/dev/annibale/annibale_audio_reach.c').read_text()
        start = source.index('static struct {', source.index('One period out of the ring'))
        body = source[start:source.index('/* Consume audio from ring', start)]
        macros = ('RATE','CHANNELS','RING_FRAMES','RING_MASK','PRIME_FRAMES','PERIOD_FRAMES',
                  'FADE_IN_FRAMES','FADE_OUT_FRAMES')
        defines = '\n'.join(line for line in source.splitlines()
                            if line.startswith('#define ') and line.split()[1] in macros)
        test = '''
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#define NSEC_PER_SEC 1000000000ULL
static uint64_t now=10;
static uint64_t mach_absolute_time(void){return now;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *n){*n=t;}
static int16_t ring_storage[65536], pcm[1920];
static uint32_t ring_head=480, ring_tail;
''' + defines + '\n' + body + '''
int main(void){
    for(int i=0;i<65536;i++) ring_storage[i]=100;
    for(int i=0;i<3;i++) assert(!take_period(pcm,960) && ring_tail==0);
    now+=20000000;
    assert(take_period(pcm,960) && ring_tail==480);
    assert(pcm[0]==0 && pcm[400]==100 && pcm[1919]==0);
    ring_head+=PRIME_FRAMES;
    assert(take_period(pcm,960) && ring_tail==1440);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / ('test.exe' if os.name == 'nt' else 'test')
            subprocess.run(['gcc','-std=c11','-x','c','-','-o',str(exe)],input=test,text=True,check=True)
            subprocess.run([str(exe)],check=True)


if __name__ == '__main__':
    unittest.main()
