"""Host regressions for Waffle command lines, ramdisk and AudioReach."""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import pack_waffle as pack
from waffle_root import inspect_root, volume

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
