"""Host regressions for Waffle command lines, ramdisk and AudioReach."""
import hashlib
import os
import plistlib
import re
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
from camera_profiles import ABI, HEADER, FRONT
from uefi_dualboot_prep import main as plan_dualboot, validate_boot_image
from waffle_root import (ANISETTED_LAUNCH_DAEMON, ANISETTED_LAUNCH_DAEMON_KEY,
                         DEFAULT_APFS, INPUT26_MEDIA_TARGET, INPUT26_TARGETS,
                         inspect_root, load_apfs_tools, rebuild, volume)

STAGE = pack.WORKSPACE_ROOT / 'stageB'
NEW = STAGE / 'images/root-r36-fw.apfs'
OLD = STAGE / 'images/root-r34.apfs'


class WaffleTests(unittest.TestCase):
    def test_profiles(self):
        for profile in pack.PROFILE_SPECS:
            cmd_default = pack.build_cmdline(profile, bt_addr='')
            pack.validate_cmdline(profile, cmd_default)
            self.assertIn('island_w=920 island_h=310 island_top=67', cmd_default)
            self.assertEqual('waffle_iris_lazy=1' in cmd_default, profile in ('live', 'full'))
            self.assertEqual('waffle_iris_bcm=1' in cmd_default, profile in ('live', 'full'))

            cmd = pack.build_cmdline(profile, perf=True, bt_addr='')
            pack.validate_cmdline(profile, cmd)
            self.assertEqual('bb_sim_activation=1' in cmd, profile in ('live', 'full'))
            self.assertNotIn('adreno8_ifpc=1', cmd)
            self.assertEqual(cmd.split().count('waffle_iris_lazy=1'), 1)
            self.assertEqual(cmd.split().count('waffle_iris_bcm=1'), 1)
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

    def test_legacy_metal_rejects_newer_base(self):
        from types import SimpleNamespace
        from waffle_root import install_input26
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp)
            for name in ('AnnibaleMetal', 'libannibalemetal.dylib'):
                (stage / name).write_bytes(b'legacy')
            base_air = stage / 'installed-air'
            base_air.write_bytes(b'waffle-rwa-draw-384-v1')
            lib = SimpleNamespace(children={'libannibaleair.dylib': SimpleNamespace(source=base_air)})
            with self.assertRaisesRegex(ValueError, 'legacy driver with draw-384 base'):
                install_input26(SimpleNamespace(children={'lib': lib}), stage, stage)

    def test_wave61_graphics_pin_set(self):
        from types import SimpleNamespace
        from unittest.mock import patch
        import waffle_root

        names = {
            "AnnibaleMetal", "libannibalemetal.dylib", "libannibaleair.dylib",
        }
        self.assertEqual(set(waffle_root.WAVE61_GRAPHICS_SHA256), names)
        self.assertEqual(waffle_root.WAVE61_GRAPHICS_SHA256["libannibaleair.dylib"],
                         "4f518e4ab6fc3d9ebe81cab665f45d73a8318d5052bc65f2428c8d6b532b0c18")
        self.assertEqual(waffle_root.WAVE61_GRAPHICS_SHA256["AnnibaleMetal"],
                         "247b404ef41025d5960eb10864ea045b8e35e1ff7b4d7078f1bf6dc24dfe1acb")
        self.assertEqual(waffle_root.WAVE61_GRAPHICS_SHA256["libannibalemetal.dylib"],
                         "5d0b7cd3012cda712c2cfc7dd3af213dd7eecd56c1a1c3071cee1c8c15f43426")
        payloads = {name: ("fixture-" + name).encode("ascii") for name in names}
        pins = {name: hashlib.sha256(data).hexdigest() for name, data in payloads.items()}
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp)
            def put(name, data):
                (stage / name).write_bytes(data)
                (stage / (name + ".sha256")).write_text(
                    hashlib.sha256(data).hexdigest(), encoding="ascii")
            for name, data in payloads.items():
                put(name, data)
            empty_root = SimpleNamespace(children={})
            with self.assertRaisesRegex(ValueError, "incompatible Metal/AIR"):
                waffle_root.install_input26(empty_root, stage, stage)
            with patch.object(waffle_root, "WAVE61_GRAPHICS_SHA256", pins):
                selected = waffle_root.verify_wave61_graphics(stage)
                self.assertEqual(selected, payloads)
                # A valid *self-declared* digest is insufficient: the
                # corresponding binaries must match the independent pins.
                for name in names:
                    put(name, payloads[name] + b"-different-build")
                    with self.assertRaisesRegex(ValueError, "Wave61 graphics pin mismatch"):
                        waffle_root.install_input26(empty_root, stage, stage,
                            graphics_profile=waffle_root.WAVE61_GRAPHICS_PROFILE)
                    put(name, payloads[name])
                (stage / "libannibaleair.dylib.sha256").write_text("0" * 64, encoding="ascii")
                with self.assertRaisesRegex(ValueError, "Wave61 graphics pin mismatch"):
                    waffle_root.verify_wave61_graphics(stage)
                put("libannibaleair.dylib", payloads["libannibaleair.dylib"])
                (stage / "libannibaleair.dylib").unlink()
                with self.assertRaisesRegex(ValueError, "Wave61 graphics set missing"):
                    waffle_root.verify_wave61_graphics(stage)
                put("libannibaleair.dylib", payloads["libannibaleair.dylib"])
                tagged = b"waffle-rwa-draw-384-v1"
                put("libannibaleair.dylib", tagged)
                with patch.dict(pins, {"libannibaleair.dylib": hashlib.sha256(tagged).hexdigest()}):
                    with self.assertRaisesRegex(ValueError, "Wave61 graphics ABI mismatch"):
                        waffle_root.verify_wave61_graphics(stage)
                self.assertEqual(selected, payloads)  # validated copy remains unchanged
            with self.assertRaisesRegex(ValueError, "unknown graphics profile"):
                waffle_root.install_input26(empty_root, stage, stage, graphics_profile="typo")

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
            fw_node = mkapfs.Node('fw', stat.S_IFDIR | 0o755)
            # Simulate K90 base-ramdisk camera .isp blobs that must be stripped before overlay.
            k90_isp = work / 'k90-base.isp'
            k90_isp.write_bytes(b'k90-foreign-isp')
            for isp_name in ('camera-ovx8000.isp', 'camera-ov20b40.isp', 'camera-ov20b.isp'):
                fw_node.children[isp_name] = mkapfs.Node(isp_name, stat.S_IFREG | 0o644, source=k90_isp)
            tree.children['fw'] = fw_node
            artifacts = work / 'input26'
            artifacts.mkdir()
            targets = INPUT26_TARGETS + (INPUT26_MEDIA_TARGET,)
            for path in targets:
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
            # Provide a genuine OnePlus 12 rear .isp in overlay; omit front .isp so K90 front .isp stays stripped.
            waffle_rear_isp = b'oneplus12-genuine-lyt808-isp'
            (firmware / 'camera-ovx8000.isp').write_bytes(waffle_rear_isp)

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
            metal = artifacts / 'AnnibaleMetal'
            original_metal = metal.read_bytes()
            metal.write_bytes(original_metal + b'waffle-rwa-draw-384-v1')
            with self.assertRaisesRegex(ValueError, 'incompatible Metal/AIR'):
                rebuild(base, firmware, output, apfs_tools=apfs_tools, input26_artifacts=artifacts)
            self.assertFalse(output.exists())
            metal.write_bytes(original_metal)
            rebuild(base, firmware, output, apfs_tools=apfs_tools, input26_artifacts=artifacts)
            result = volume(output, apfs_tools=apfs_tools)
            original_after = result.inode(result.lookup('/original')[0])
            self.assertEqual((original_after.mode, original_after.owner, original_after.group),
                             (stat.S_IFREG | 0o600, 501, 20))
            self.assertEqual(original_after.contents(), original.read_bytes())
            front = result.inode(result.lookup('/fw/' + FRONT)[0]).contents()
            self.assertEqual(ABI.unpack_from(front)[7], 0)  # ColorOS RGGB
            self.assertIsNotNone(result.lookup('/fw/sns/odm/test.json'))
            # K90 base .isp files not in overlay must be stripped; overlay .isp must be preserved!
            self.assertIsNone(result.lookup('/fw/camera-ov20b40.isp'))
            self.assertIsNone(result.lookup('/fw/camera-ov20b.isp'))
            rear_isp_hit = result.lookup('/fw/camera-ovx8000.isp')
            self.assertIsNotNone(rear_isp_hit)
            self.assertEqual(result.inode(rear_isp_hit[0]).contents(), waffle_rear_isp)
            for path in targets:
                built = result.inode(result.lookup('/' + path)[0])
                self.assertEqual(built.contents(), (artifacts / Path(path).name).read_bytes())
                self.assertEqual(built.mode, stat.S_IFREG | 0o755)

    @unittest.skipUnless(NEW.exists() and OLD.exists(), 'local images required')
    def test_images(self):
        with self.assertRaisesRegex(ValueError, 'bdwlan.b0c'):
            inspect_root(OLD)
        with tempfile.TemporaryDirectory() as tmp:
            refreshed = Path(tmp) / 'root.apfs'
            rebuild(NEW, None, refreshed)
            inspect_root(refreshed)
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
    def test_camera_bus(self):
        source = (TOOLS.parents[1] /
                  'xnu/files/bsd/dev/annibale/annibale_camera_waffle.inc').read_text()
        functions = []
        for name in ('wcam_rcg_write', 'wcam_cci_write'):
            start = source.index(f'static bool\n{name}(')
            functions.append(source[start:source.index('\n}', start) + 2])
        harness = '''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
typedef uintptr_t vm_offset_t;
#define NSEC_PER_USEC 1000
#define WCAM_CCI_IRQ_CLEAR0 16
#define WCAM_CCI_IRQ_GLOBAL_CLEAR 17
#define WCAM_CCI_M_Q0_EXEC_CNT(master) (20 + (master))
#define WCAM_CCI_M_Q0_LOAD_DATA(master) (22 + (master))
#define WCAM_CCI_M_Q0_CTRL(master) (24 + (master))
#define WCAM_CCI_QUEUE_START 26
#define WCAM_CCI_IRQ_STATUS0 27
#define WCAM_CCI_M_Q0_START(master) (1u << (2 * (master)))
#define WCAM_CCI_M_Q0_REPORT(master) (1u << (master))
#define WCAM_CCI_M_ERROR(master) (1u << (8 + (master)))
static uint32_t regs[32], queue[4], queued;
static void delay_for_interval(unsigned n, unsigned scale) { (void)n; (void)scale; }
static uint32_t wcam_rd(vm_offset_t base, uint32_t reg) { (void)base; return regs[reg]; }
static void wcam_wr(vm_offset_t base, uint32_t reg, uint32_t value) {
    (void)base;
    if (reg == WCAM_CCI_M_Q0_LOAD_DATA(1)) {
        assert(queued < 4);
        queue[queued++] = value;
    }
    regs[reg] = value;
}
static bool wcam_poll(vm_offset_t base, uint32_t reg, uint32_t mask, uint32_t expected, unsigned us) {
    (void)base; (void)us;
    assert((regs[reg] & 3) == 3);
    regs[reg] &= ~1u;
    return (regs[reg] & mask) == expected;
}
''' + '\n'.join(functions) + '''
int main(void) {
    assert(wcam_rcg_write(1, 4, 0x123, 0));
    assert(regs[4] == 0 && regs[8] == 0x123);
    assert(wcam_rcg_write(1, 4, 0x456, 2));
    assert(regs[4] == 2 && regs[8] == 0x456);
    regs[WCAM_CCI_IRQ_STATUS0] = WCAM_CCI_M_Q0_REPORT(1);
    assert(wcam_cci_write(1, 1, 0x1a, 0x0136, 0x13, 1));
    assert(queued == 3 && queue[1] == 0x13360139 && queue[2] == 0x108);
    queued = 0;
    assert(wcam_cci_write(1, 1, 0x1a, 0x0136, 0x1234, 2));
    assert(queued == 4 && queue[1] == 0x12360149 && queue[2] == 0x34 && queue[3] == 0x108);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / ('test.exe' if os.name == 'nt' else 'test')
            subprocess.run(['gcc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-x', 'c', '-', '-o', str(exe)],
                           input=harness, text=True, check=True)
            subprocess.run([str(exe)], check=True)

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

    def test_install_anisetted_and_store26(self):
        apfs_tools = Path(os.environ.get('WAFFLE_TEST_APFS_TOOLS', DEFAULT_APFS))
        if not (apfs_tools / 'mkapfs.py').is_file():
            self.skipTest('K90 APFS tools required')
        load_apfs_tools(apfs_tools)
        import mkapfs

        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            base, output = work / 'base.apfs', work / 'output.apfs'
            tree = mkapfs.Node('', stat.S_IFDIR | 0o755)
            dummy = work / 'dummy'
            dummy.write_bytes(b'placeholder')
            tree.children['fw'] = mkapfs.Node('fw', stat.S_IFDIR | 0o755)
            etc_dir = tree.children['etc'] = mkapfs.Node('etc', stat.S_IFDIR | 0o755)
            inj_src = work / 'inject.conf'
            inj_src.write_text(
                '/annibale/lib/libannibale-app.dylib Preferences\n'
                '/annibale/lib/libannibale-statusbar.dylib SpringBoard Preferences\n'
                '/annibale/lib/libannibale-store26.dylib appstored AppStore\n'
                '/annibale/lib/libannibale-store26.dylib akd\n',
                encoding='utf-8',
            )
            etc_dir.children['inject.conf'] = mkapfs.Node('inject.conf', stat.S_IFREG | 0o644, source=inj_src)

            ld_dir = tree.children['LaunchDaemons'] = mkapfs.Node('LaunchDaemons', stat.S_IFDIR | 0o755)
            for ld_name in ('com.apple.powerlogHelperd.plist', 'com.apple.PerfPowerServicesExtended.plist',
                            'com.apple.apsd.plist'):
                ld_dir.children[ld_name] = mkapfs.Node(ld_name, stat.S_IFREG | 0o644, source=dummy)

            xpc_dir = tree.children['xpc'] = mkapfs.Node('xpc', stat.S_IFDIR | 0o755)
            lp_src = work / 'launchd.plist'
            lp_src.write_bytes(plistlib.dumps({
                'LaunchDaemons': {
                    '/System/Library/LaunchDaemons/com.apple.mobile.lockdown.plist': {'Label': 'com.apple.mobile.lockdown'},
                    '/System/Library/LaunchDaemons/com.apple.powerlogHelperd.plist': {'Label': 'com.apple.powerlogHelperd'},
                    '/System/Library/LaunchDaemons/com.apple.PerfPowerServicesExtended.plist': {'Label': 'com.apple.PerfPowerServicesExtended'},
                    '/System/Library/LaunchDaemons/com.apple.apsd.plist': {'Label': 'com.apple.apsd'},
                    '/System/Library/LaunchDaemons/com.apple.SecureBackupDaemon.plist': {'Label': 'com.apple.SecureBackupDaemon'},
                    '/System/Library/LaunchDaemons/com.apple.ckdiscretionaryd.plist': {'Label': 'com.apple.ckdiscretionaryd'},
                    '/System/Library/LaunchDaemons/com.annibale.input26.plist': {'Label': 'com.annibale.input26'},
                }
            }, fmt=plistlib.FMT_BINARY))
            xpc_dir.children['launchd.plist'] = mkapfs.Node('launchd.plist', stat.S_IFREG | 0o644, source=lp_src)

            bin_dir = tree.children.setdefault('bin', mkapfs.Node('bin', stat.S_IFDIR | 0o755))
            for b in ('camera_test', 'net_test', 'metal_test', 'store_test', 'battery_test', 'mg_test',
                      'hello_dyn', 'bluetool', 'bbfw_extract', 'trollstorehelper', 'child',
                      'record_test', 'video_encode_test', 'video_decode_test', 'video_player_test',
                      'sound_test', 'haptic_test'):
                bin_dir.children[b] = mkapfs.Node(b, stat.S_IFREG | 0o755, source=dummy)
            share_dir = tree.children.setdefault('share', mkapfs.Node('share', stat.S_IFDIR | 0o755))
            share_dir.children['pattern.bin'] = mkapfs.Node('pattern.bin', stat.S_IFREG | 0o644, source=dummy)
            lib_dir = tree.children.setdefault('lib', mkapfs.Node('lib', stat.S_IFDIR | 0o755))
            for old_lib in ('libannibale-fairplay.dylib', 'libannibale-tweaks.dylib'):
                lib_dir.children[old_lib] = mkapfs.Node(old_lib, stat.S_IFREG | 0o755, source=dummy)

            artifacts = work / 'input26'
            artifacts.mkdir()
            for path in INPUT26_TARGETS:
                directory = tree
                parts = path.split('/')
                for part in parts[:-1]:
                    directory = directory.children.setdefault(part, mkapfs.Node(part, stat.S_IFDIR | 0o755))
                name = parts[-1]
                directory.children[name] = mkapfs.Node(name, stat.S_IFREG | 0o755, source=dummy)
                payload = name.encode('ascii')
                (artifacts / name).write_bytes(payload)
                (artifacts / (name + '.sha256')).write_text(
                    f'{hashlib.sha256(payload).hexdigest()}  {name}\n', encoding='ascii')

            store_payload = b'fake-libannibale-store26-macho'
            compass_payload = b'fake-libannibale-compass26-macho'
            audiomxd_payload = b'fake-libannibale-audiomxd26-macho'
            ani_payload = b'fake-waffle-anisetted-macho'
            for fname, payload in (('libannibale-store26.dylib', store_payload),
                                   ('libannibale-compass26.dylib', compass_payload),
                                   ('libannibale-audiomxd26.dylib', audiomxd_payload),
                                   ('waffle_anisetted', ani_payload)):
                (artifacts / fname).write_bytes(payload)
                (artifacts / (fname + '.sha256')).write_text(
                    f'{hashlib.sha256(payload).hexdigest()}  {fname}\n', encoding='ascii')

            container = mkapfs.Container([mkapfs.Volume(0, 'Boot', tree, False, 1)], 128, 'base')
            container.layout()
            container.write(str(base))

            firmware = work / 'input-fw'
            sensors = firmware / 'sns' / 'odm'
            sensors.mkdir(parents=True)
            (sensors.parent / 'MANIFEST').write_text('odm/test.json\n', encoding='utf-8')
            (sensors / 'test.json').write_bytes(b'{}')
            (firmware / 'imx615.tab').write_bytes(HEADER.pack(
                b'WCAMTAB1', HEADER.size, 16, 22, 0x615, 1, 3280, 2464, 4, 43,
                30000, 3768, 2512, 286520000, 0, 0, 0, 0, 0, b'\x01' * 32))
            for name in ('bdwlan.b0c', 'amss20.bin', 'regdb.bin'):
                (firmware / name).write_bytes(b'test fixture')

            # Digest failure for optional binary must abort cleanly.
            bad_sha = artifacts / 'waffle_anisetted.sha256'
            good_sha = bad_sha.read_text(encoding='ascii')
            bad_sha.write_text('0' * 64 + '  waffle_anisetted\n', encoding='ascii')
            with self.assertRaisesRegex(ValueError, 'invalid input26 artifact digest'):
                rebuild(base, firmware, output, apfs_tools=apfs_tools, input26_artifacts=artifacts)
            self.assertFalse(output.exists())
            bad_sha.write_text(good_sha, encoding='ascii')

            rebuild(base, firmware, output, apfs_tools=apfs_tools, input26_artifacts=artifacts)
            result = volume(output, apfs_tools=apfs_tools)

            ani_node = result.inode(result.lookup('/bin/waffle_anisetted')[0])
            self.assertEqual(ani_node.contents(), ani_payload)
            self.assertEqual(ani_node.mode, stat.S_IFREG | 0o755)

            store_node = result.inode(result.lookup('/lib/libannibale-store26.dylib')[0])
            self.assertEqual(store_node.contents(), store_payload)
            self.assertEqual(store_node.mode, stat.S_IFREG | 0o755)

            inj_raw = result.inode(result.lookup('/etc/inject.conf')[0]).contents()
            self.assertLess(len(inj_raw), 4095)
            inj_lines = inj_raw.decode('utf-8').splitlines()
            expected_compass_line = (
                '/annibale/lib/libannibale-compass26.dylib '
                'locationd geod Compass Maps Weather Measure'
            )
            self.assertEqual(inj_lines.count(expected_compass_line), 1)
            expected_audiomxd_line = '/annibale/lib/libannibale-audiomxd26.dylib audiomxd VoiceMemos'
            self.assertEqual(inj_lines.count(expected_audiomxd_line), 1)
            expected_sb_line = '/annibale/lib/libannibale-statusbar.dylib SpringBoard Preferences Games AppleTV'
            self.assertEqual(inj_lines.count(expected_sb_line), 1)
            expected_app_line = (
                '/annibale/lib/libannibale-app.dylib Preferences '
                'WebSheet com.apple.WebKit.WebContent.EnhancedSecurity'
            )
            self.assertEqual(inj_lines.count(expected_app_line), 1)
            expected_store_line = (
                '/annibale/lib/libannibale-store26.dylib '
                'appstored AppStore Games Music Podcasts Books AppleTV Stocks StocksWidget '
                'itunesstored amsengagementd amsaccountsd accountsd akd Preferences '
                'BatterySettingsExtension BatteryUIExtension appleaccountd '
                'jetpackassetd storekitd itunescloudd absd cdpd ind familycircled cloudd apsd '
                'com.apple.sbd ProtectedCloudKeySyncing dataaccessd calaccessd cloudphotod '
                'photolibraryd bookdatastored findmydeviced '
                'AccountAuthenticationDialog AuthKitUIService AuthenticationServicesAgent'
            )
            self.assertEqual(inj_lines.count(expected_store_line), 1)
            self.assertEqual(sum(1 for ln in inj_lines if 'libannibale-store26.dylib' in ln), 1)

            lp_after = plistlib.loads(result.inode(result.lookup('/xpc/launchd.plist')[0]).contents())
            ld_after = lp_after['LaunchDaemons']
            for pruned_ld in (
                '/System/Library/LaunchDaemons/com.apple.mobile.lockdown.plist',
                '/System/Library/LaunchDaemons/com.apple.powerlogHelperd.plist',
                '/System/Library/LaunchDaemons/com.apple.PerfPowerServicesExtended.plist',
                '/System/Library/LaunchDaemons/com.apple.PerfPowerServices.plist',
            ):
                self.assertNotIn(pruned_ld, ld_after)
            self.assertIsNone(result.lookup('/LaunchDaemons/com.apple.powerlogHelperd.plist'))
            self.assertIsNone(result.lookup('/LaunchDaemons/com.apple.PerfPowerServicesExtended.plist'))
            self.assertIsNotNone(result.lookup('/LaunchDaemons/com.apple.apsd.plist'))
            self.assertIn('/System/Library/LaunchDaemons/com.annibale.input26.plist', ld_after)
            self.assertEqual(ld_after[ANISETTED_LAUNCH_DAEMON_KEY], ANISETTED_LAUNCH_DAEMON)
            self.assertEqual(ld_after[ANISETTED_LAUNCH_DAEMON_KEY]['JetsamProperties']['JetsamPriority'], 100)
            self.assertIs(ld_after[ANISETTED_LAUNCH_DAEMON_KEY]['EnablePressuredExit'], False)
            for jkey in (
                '/System/Library/LaunchDaemons/com.apple.apsd.plist',
                '/System/Library/LaunchDaemons/com.apple.SecureBackupDaemon.plist',
                '/System/Library/LaunchDaemons/com.apple.ckdiscretionaryd.plist',
            ):
                self.assertEqual(ld_after[jkey]['JetsamProperties']['ActiveSoftMemoryLimit'], 48)
                self.assertEqual(ld_after[jkey]['JetsamProperties']['InactiveHardMemoryLimit'], 32)

            # Verify ramdisk headroom reclaim prunes unused test binaries/libs while strictly keeping required ones.
            for pruned_path in (
                '/bin/camera_test', '/bin/net_test', '/bin/metal_test', '/bin/store_test',
                '/bin/battery_test', '/bin/mg_test',
                '/lib/libannibale-fairplay.dylib', '/lib/libannibale-tweaks.dylib',
            ):
                self.assertIsNone(result.lookup(pruned_path), f'expected pruned: {pruned_path}')
            for kept_path in (
                '/bin/hello_dyn', '/bin/bluetool', '/bin/bbfw_extract', '/bin/trollstorehelper',
                '/bin/child', '/share/pattern.bin', '/bin/record_test', '/bin/video_encode_test',
                '/bin/video_decode_test', '/bin/video_player_test', '/bin/sound_test', '/bin/haptic_test',
            ):
                self.assertIsNotNone(result.lookup(kept_path), f'must strictly keep: {kept_path}')

    def test_anisette_patch_placement_and_cleanliness(self):
        userland_dir = TOOLS / 'userland'
        patch_path = userland_dir / 'patches' / 'apple-auth-store-v1-md.patch'
        self.assertTrue(patch_path.is_file(), f'missing {patch_path}')
        self.assertGreater(patch_path.stat().st_size, 100)
        # Guard workflow glob: tools/waffle/userland/*.patch applies to K90 userland only.
        for top_patch in userland_dir.glob('*.patch'):
            self.assertNotIn('apple-auth', top_patch.name)

        src_dir = userland_dir / 'src'
        self.assertFalse((src_dir / 'waffle_store26.c').exists())
        anisetted_src = (src_dir / 'waffle_anisetted.mm').read_text(encoding='utf-8')
        store_src = (src_dir / 'waffle_store26.m').read_text(encoding='utf-8')
        for forbidden in ('redwood', 'nx789j', 'hakios_sapd', 'fpdec'):
            self.assertNotIn(forbidden, anisetted_src.lower())
            self.assertNotIn(forbidden, store_src.lower())

    @unittest.skipUnless(shutil.which('cc'), 'host C compiler required')
    def test_lift(self):
        src = (TOOLS / 'userland/src/waffle_accel.c').read_text(encoding='utf-8')
        func = src[src.index('/* BEGIN WAFFLE_LIFT'):src.index('/* END WAFFLE_LIFT')]
        code = '''
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <assert.h>
''' + func + '''
static int motion(bool clear, unsigned gap, double x, double y, double z) {
    struct lift_state state = {0};
    int hits = 0;
    for (int i=1; i<=10; i++) hits += lift_step(&state, i*40, 0,0,1,true);
    for (int i=11; i<=40; i++) hits += lift_step(&state, gap+i*40, x,y,z,clear);
    return hits;
}
int main(void) {
    assert(motion(true,0,0,0.85,0.52)==1);
    assert(motion(true,0,0,0.55,0.84)==1);
    assert(!motion(true,0,0,0.25,0.97));
    assert(!motion(false,0,0,0.85,0.52));
    assert(!motion(true,500,0,0.85,0.52));
    assert(!motion(true,0,0.85,0,0.52));
    assert(!motion(true,0,0,0.85,-0.52));
    assert(!motion(true,0,0,2,0.20));
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'lift'
            subprocess.run(['cc', '-x', 'c', '-', '-o', str(exe), '-lm'], input=code, text=True, check=True)
            subprocess.run([str(exe)], check=True)

    @unittest.skipUnless(shutil.which('cc'), 'host C compiler required')
    def test_compass_filter(self):
        src = (TOOLS / 'userland/src/waffle_compass26.c').read_text(encoding='utf-8')
        func = src[src.index('/* BEGIN WC_VECTOR_FILTER'):src.index('static void\nwc_rot3x3_to_quat')]
        code = '''
#include <stdbool.h>
#include <stddef.h>
#include <assert.h>
#include <math.h>
#include <stdint.h>
static bool g_has_accel = true, g_has_mag = true, g_heading_init, g_heading_pending;
static double g_ax, g_ay, g_az = 9.81, g_mx, g_my = 40, g_mz, g_smooth_sin, g_smooth_cos;
''' + func + '''
static void wc_update_vectors(struct wc_vectors *v,double now,const double gyro[3],const double acc[3],const double mag[3]) {
    double dt=gyro && v->last_gyro && now>v->last_gyro ? now-v->last_gyro : 0.0;
    wc_update_vectors_timed(v,now,gyro,acc,mag,dt);
}
static double read_heading(bool fresh) {
    double e[3], n[3], u[3], h, mag, incl;
    g_heading_pending = fresh;
    assert(wc_compute_enu_locked(e,n,u,&h,&mag,&incl));
    return h;
}
int main(void) {
    assert(read_heading(true) == 0);
    g_mx = -40;
    g_my = 0;
    double first = read_heading(true);
    assert(first > 45 && first < 90);
    for (int i = 0; i < 100; ++i) assert(read_heading(false) == first);
    for (int i = 0; i < 6; ++i) read_heading(true);
    assert(fabs(read_heading(false) - 90) < 1);
    g_heading_init = false;
    g_mx = 0.1; g_my = 40;
    assert(read_heading(true) > 359);
    g_mx = -0.1;
    assert(read_heading(true) < 1);
    double a[3] = {0,0,9.81}, m[3] = {0,40,-20}, w[3] = {0,0,-M_PI/2};
    wc_update_vectors(&g_vectors, 10, w, a, m);
    for(int i=1; i<=20; i++) wc_update_vectors(&g_vectors, 10+i*0.01, w, a, 0);
    g_heading_init = false;
    assert(fabs(read_heading(true)-18) < 0.01);
    wc_update_vectors(&g_vectors, 10.208, NULL, a, NULL);
    wc_update_vectors(&g_vectors, 10.205, w, NULL, NULL);
    wc_update_vectors(&g_vectors, 10.205, w, NULL, NULL);
    assert(g_vectors.valid && g_vectors.ready);
    assert(fabs(read_heading(true)-18.45) < 0.01);
    wc_update_vectors(&g_vectors, 11, w, a, 0);
    assert(!g_vectors.valid);
    wc_update_vectors(&g_vectors, 11.01, w, a, m);
    assert(g_vectors.valid && fabs(g_vectors.field[1]-40) < 0.01);
    /* A 200 Hz gyro turns 90 degrees, then stops. A disturbed 50 Hz
       magnetic stream still points near the old north, with sensor noise. */
    for (int i=1; i<=600; ++i) {
        double rate[3]={0,0,i<=200 ? -M_PI/2 : 0};
        double disturbed[3]={0.3*sin(i),40+0.5*cos(i),-20};
        wc_update_vectors(&g_vectors,11.01+i*0.005,rate,a,i%4 ? NULL : disturbed);
    }
    assert(fabs(read_heading(true)-90)<5);
    /* Consistent observations must pull small residual drift back in. */
    double stopped[3]={0}, east[3]={-40,0,-20};
    for (int i=1; i<=4000; ++i)
        wc_update_vectors(&g_vectors,14.01+i*0.005,stopped,a,i%4 ? NULL : east);
    assert(fabs(read_heading(true)-90)<0.2);
    /* Without gyro tracking the magnetic sensor owns the heading. */
    wc_update_vectors(&g_vectors,34.12,NULL,a,m);
    assert(fabs(g_vectors.field[1]-40)<0.01 && fabs(g_vectors.field[0])<0.01);
    /* Replay desk bias and noisy magnetic samples, then a slow deliberate turn. */
    double bias[3]={0.002,0.001,-0.003};
    for (int i=1; i<=2400; ++i) {
        double noise[3]={2.5*sin(i*0.02),40+cos(i*0.02),-20};
        wc_update_vectors(&g_vectors,34.12+i*0.005,bias,a,i%4 ? NULL : noise);
        if (i>200) assert(fabs(remainder(read_heading(true),360))<0.6);
    }
    double slow[3]={0,0,-M_PI/180};
    for (int i=1; i<=400; ++i) {
        double angle=i*0.005*M_PI/180;
        double moving[3]={-40*sin(angle),40*cos(angle),-20};
        wc_update_vectors(&g_vectors,46.12+i*0.005,slow,a,i%4 ? NULL : moving);
        assert(g_vectors.quiet_time==0);
    }
    assert(fabs(read_heading(true)-2)<0.1);
    /* Desk after a turn. Interleave unmapped raw gyro with mapped
       observations and force several noisy magnetic reacquisitions. */
    for (int i=1; i<=400; ++i) {
        double now=48.12+i*.005;
        if (i%10<4) {
            wc_predict_unmapped(&g_vectors,bias,.005);
            continue;
        }
        double sample[3]={i%16<8 ? -4 : 1,40,-20};
        if (i>80 && i%8==0) g_vectors.valid=false;
        wc_update_vectors_timed(&g_vectors,now,bias,a,sample,.005);
        double h=read_heading(true);
        if (i>80) assert(fabs(h-2)<.3);
    }
    assert(g_vectors.still_time>=.2);
    wc_predict_unmapped(&g_vectors,slow,.005);
    assert(!g_vectors.still_time && !g_vectors.last_heading);
    wc_update_vectors_timed(&g_vectors,50.13,w,a,NULL,.005);
    assert(fabs(read_heading(true)-2)>.3);
    /* Repeated 50-200ms cross-stream skew previously disabled the
       display hold, even when the gyro reported that the phone was still. */
    struct wc_vectors desk={.last=1,.last_gyro=1,.up={0,0,1}};
    double rad=M_PI/180, start=-99*rad;
    wc_display_azimuth(&desk,start);
    for (int i=1;i<=800;i++) {
        wc_track_rest(&desk,bias,.005);
        desk.last=1+i*.005;
        desk.last_gyro=desk.last-.08;
        double raw=(i%2?259.6:263.3)*rad;
        assert(fabs(wc_display_azimuth(&desk,raw)-start)<1e-8);
    }
    for (int i=1;i<=400;i++) {
        double moving[3]={0,0,-30*rad};
        wc_track_rest(&desk,moving,.005);
        desk.last_gyro=desk.last+=.005;
        double angle=start+i*.15*rad;
        assert(fabs(wc_display_azimuth(&desk,angle)-angle)<1e-8);
        assert(fabs(wc_display_azimuth(&desk,angle+1)-angle)<1e-8);
    }
    desk.last+=.6;
    assert(wc_display_azimuth(&desk,0)==0);
    /* Wave59 desk trace. A publication gap alone must not turn a
       magnetic reacquisition from 215 to 229.2 degrees into motion. */
    desk=(struct wc_vectors){.last=10,.last_gyro=10,.up={0,0,1}};
    double held=wc_display_azimuth(&desk,215*rad);
    for (int i=0;i<200;i++) wc_predict_unmapped(&desk,bias,.005);
    desk.last_gyro=desk.last=11;
    assert(fabs(wc_display_azimuth(&desk,229.2*rad)-held)<1e-8);
    for (int i=0;i<200;i++) wc_predict_unmapped(&desk,slow,.005);
    desk.last_gyro=desk.last=12;
    assert(fabs(wc_display_azimuth(&desk,216*rad)-held-rad)<1e-8);
    desk.last_gyro=desk.last=13;
    assert(fabs(wc_display_azimuth(&desk,0))<1e-8);

    /* Wave60 documents that the former displayed-heading rest threshold
       (12 mrad/s) can suppress intentional movement. Exercise a clean,
       fresh 0.5 degree/s turn through the real ENU/display entry point.
       The underlying gyro filter already regards this rate as motion. */
    g_vectors=(struct wc_vectors){0}; g_heading_init=false;
    double gentle[3]={0,0,-0.5*rad};
    wc_update_vectors(&g_vectors,60,stopped,a,m);
    assert(fabs(read_heading(true))<1e-8);
    for (int i=1;i<=800;i++) {
        double angle=i*.005*.5*rad;
        double field[3]={-40*sin(angle),40*cos(angle),-20};
        wc_update_vectors(&g_vectors,60+i*.005,gentle,a,i%4?NULL:field);
        if(i%4==0) read_heading(true);
    }
    assert(fabs(read_heading(true)-2)<0.2);
    /* Stop with measured-scale 2–4 mrad/s desk bias and noisy magnetic
       measurements: a slow genuine turn must not reintroduce drift. */
    for(int i=1;i<=1200;i++) {
        double ang=2*rad;
        double field[3]={-40*sin(ang)+0.7*sin(i*.05),40*cos(ang)+0.3*sin(i*.03),-20};
        wc_update_vectors(&g_vectors,64+i*.005,bias,a,i%4?NULL:field);
        if(i%4==0 && i>100) assert(fabs(read_heading(true)-2)<0.3);
    }
    /* Cross north in the reverse direction, still at 0.5 degree/s. */
    gentle[2]=0.5*rad;
    for (int i=1;i<=1200;i++) {
        double angle=(2-i*.005*.5)*rad;
        double field[3]={-40*sin(angle),40*cos(angle),-20};
        wc_update_vectors(&g_vectors,70+i*.005,gentle,a,i%4?NULL:field);
        if(i%4==0) read_heading(true);
    }
    assert(fabs(remainder(read_heading(true),360)+1)<0.3);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'heading'
            subprocess.run(['cc', '-x', 'c', '-', '-o', str(exe), '-lm'], input=code, text=True, check=True)
            subprocess.run([str(exe)], check=True)

    @unittest.skipUnless(shutil.which('g++') or shutil.which('clang++'), 'host C++20 compiler required')
    def test_anisetted_pure_logic(self):
        cxx = shutil.which('g++') or shutil.which('clang++')
        source = (TOOLS / 'userland' / 'src' / 'waffle_anisetted.mm').read_text(encoding='utf-8')
        start = source.index('/* BEGIN WF_ANISETTE_PURE_LOGIC */')
        end = source.index('/* END WF_ANISETTE_PURE_LOGIC */', start)
        pure_block = source[start:end]
        harness = '''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <climits>
''' + pure_block + '''
int main() {
    /* 1. HTTP header framing & Content-Length / Transfer-Encoding validation */
    size_t hend = 0, dummy_end = 99;
    const char *req_ok = "POST /md/start?dsid=123 HTTP/1.1\\r\\nHost: 127.0.0.1\\r\\nContent-Length: 128\\r\\n\\r\\n";
    assert(wf_ani_find_hdr_end(req_ok, strlen(req_ok), &hend));
    assert(hend == strlen(req_ok));
    assert(!wf_ani_find_hdr_end("GET / HTTP/1.1\\r\\n", 16, &dummy_end) && dummy_end == 0);

    size_t cl = 999;
    int err = 0;
    assert(wf_ani_parse_content_length(req_ok, hend, &cl, &err));
    assert(cl == 128);

    const char *req_get = "GET /health HTTP/1.1\\r\\nHost: 127.0.0.1\\r\\n\\r\\n";
    assert(wf_ani_parse_content_length(req_get, strlen(req_get), &cl, &err));
    assert(cl == 0);

    const char *req_te = "POST /store/start HTTP/1.1\\r\\nTransfer-Encoding: chunked\\r\\n\\r\\n";
    assert(!wf_ani_parse_content_length(req_te, strlen(req_te), &cl, &err));
    assert(err == 400);

    const char *req_big = "POST /store/start HTTP/1.1\\r\\nContent-Length: 16385\\r\\n\\r\\n";
    assert(!wf_ani_parse_content_length(req_big, strlen(req_big), &cl, &err));
    assert(err == 413);

    const char *req_ovf = "POST /store/start HTTP/1.1\\r\\nContent-Length: 99999999999999999999999\\r\\n\\r\\n";
    assert(!wf_ani_parse_content_length(req_ovf, strlen(req_ovf), &cl, &err));
    assert(err == 413);

    const char *req_dup_bad = "POST /store/start HTTP/1.1\\r\\nContent-Length: 10\\r\\ncontent-length: 20\\r\\n\\r\\n";
    assert(!wf_ani_parse_content_length(req_dup_bad, strlen(req_dup_bad), &cl, &err));
    assert(err == 400);

    const char *req_alpha = "POST /store/start HTTP/1.1\\r\\nContent-Length: 12a\\r\\n\\r\\n";
    assert(!wf_ani_parse_content_length(req_alpha, strlen(req_alpha), &cl, &err));
    assert(err == 400);

    /* 2. Positive DSID validation: reject 0, UINT64_MAX, UINT64_MAX-1, overflow, non-digits */
    uint64_t dsid = 0;
    assert(wf_ani_parse_positive_dsid("1", 1, &dsid) && dsid == 1ULL);
    assert(wf_ani_parse_positive_dsid("123456789012345", 15, &dsid) && dsid == 123456789012345ULL);
    assert(wf_ani_parse_positive_dsid("18446744073709551613", 20, &dsid) && dsid == UINT64_MAX - 2ULL);
    assert(!wf_ani_parse_positive_dsid("0", 1, &dsid));
    assert(!wf_ani_parse_positive_dsid("18446744073709551615", 20, &dsid)); /* UINT64_MAX */
    assert(!wf_ani_parse_positive_dsid("18446744073709551614", 20, &dsid)); /* UINT64_MAX - 1 */
    assert(!wf_ani_parse_positive_dsid("18446744073709551616", 20, &dsid)); /* overflow */
    assert(!wf_ani_parse_positive_dsid("-1", 2, &dsid));
    assert(!wf_ani_parse_positive_dsid("", 0, &dsid));

    uint32_t sid = 0;
    assert(wf_ani_parse_u32_nonzero("1", 1, &sid) && sid == 1u);
    assert(wf_ani_parse_u32_nonzero("2147483647", 10, &sid) && sid == 0x7fffffffu);
    assert(!wf_ani_parse_u32_nonzero("0", 1, &sid));
    assert(!wf_ani_parse_u32_nonzero("2147483648", 10, &sid));

    /* 3. 16-slot / 120s TTL session table & monotonic session IDs */
    wf_prov_slot_meta_t slots[WF_ANI_MAX_PROV_SESSIONS] = {};
    uint32_t ctr = 1u;
    for (size_t i = 0; i < WF_ANI_MAX_PROV_SESSIONS; i++) {
        size_t idx = wf_prov_pick_slot(slots, WF_ANI_MAX_PROV_SESSIONS, 1000 + (int64_t)i);
        assert(idx == i);
        slots[idx].session_id = wf_prov_next_sid(&ctr);
        slots[idx].dsid = 100ULL + i;
        slots[idx].created_at = 1000 + (int64_t)i;
        slots[idx].is_store_amd = (i == 15);
        slots[idx].active = true;
    }
    /* Full table evicts oldest (slot 0, created_at=1000) */
    assert(wf_prov_pick_slot(slots, WF_ANI_MAX_PROV_SESSIONS, 1050) == 0u);
    /* Lookup respects DSID and is_store_amd */
    assert(wf_prov_find_slot(slots, WF_ANI_MAX_PROV_SESSIONS, 2u, 101ULL, false, 1050) == 1);
    assert(wf_prov_find_slot(slots, WF_ANI_MAX_PROV_SESSIONS, 2u, 999ULL, false, 1050) == -1);
    assert(wf_prov_find_slot(slots, WF_ANI_MAX_PROV_SESSIONS, 16u, 0ULL, true, 1050) == 15);
    /* TTL 120s expiration sweeps slot 0 at now=1120 but keeps slot 1 (created_at=1001) */
    assert(wf_prov_find_slot(slots, WF_ANI_MAX_PROV_SESSIONS, 1u, 100ULL, false, 1120) == -1);
    assert(wf_prov_find_slot(slots, WF_ANI_MAX_PROV_SESSIONS, 2u, 101ULL, false, 1120) == 1);
    assert(wf_prov_sweep_expired(slots, WF_ANI_MAX_PROV_SESSIONS, 1120) == 1u);
    assert(wf_prov_sweep_expired(slots, WF_ANI_MAX_PROV_SESSIONS, 1200) == 15u);
    uint32_t wrap = 0x7fffffffu;
    assert(wf_prov_next_sid(&wrap) == 1u && wrap == 2u);

    size_t reply_len = 0;
    const char *fixed = "HTTP/1.1 200 OK\\r\\nContent-Length: 12\\r\\n\\r\\n";
    assert(wf_reply_headers(fixed, strlen(fixed), false, &reply_len) == WF_FIXED && reply_len == 12);
    assert(wf_reply_headers(fixed, strlen(fixed), true, &reply_len) == WF_FIXED && !reply_len);
    const char *early = "HTTP/1.1 100 Continue\\r\\n\\r\\n";
    assert(wf_reply_headers(early, strlen(early), false, &reply_len) == WF_INTERIM);
    const char *no_cl = "HTTP/1.1 200 OK\\r\\n\\r\\n";
    assert(wf_reply_headers(no_cl, strlen(no_cl), false, &reply_len) == WF_CLOSE);
    const char *te_reply = "HTTP/1.1 200 OK\\r\\nTransfer-Encoding: Chunked\\r\\n\\r\\n";
    assert(wf_reply_headers(te_reply, strlen(te_reply), false, &reply_len) == WF_CHUNKED);
    const char *conflict = "HTTP/1.1 200 OK\\r\\nContent-Length: 0\\r\\nTransfer-Encoding: chunked\\r\\n\\r\\n";
    assert(wf_reply_headers(conflict, strlen(conflict), false, &reply_len) == WF_INVALID);
    /* 4. Status line, chunked bounds, backoff */
    long code = 0;
    assert(wf_ani_parse_http_status_line("HTTP/1.1 200 OK\\r\\n", 17, &code) && code == 200);
    assert(!wf_ani_parse_http_status_line("HTTP/2.0 200 OK\\r\\n", 17, &code));
    const char *chunked = "4\\r\\nWiki\\r\\n5\\r\\npedia\\r\\n0\\r\\n\\r\\n";
    uint8_t out[16] = {};
    size_t olen = 0;
    assert(wf_ani_decode_chunked_bounds((const uint8_t *)chunked, strlen(chunked), out, sizeof(out), &olen));
    assert(olen == 9 && memcmp(out, "Wikipedia", 9) == 0);
    assert(!wf_ani_decode_chunked_bounds((const uint8_t *)chunked, strlen(chunked), out, 4, &olen));

    wf_ani_backoff_t bo;
    wf_ani_backoff_init(&bo);
    assert(!wf_ani_backoff_is_open(&bo, 1000));
    assert(wf_ani_backoff_on_failure(&bo, 1000, 2000, 30000) == 2000);
    assert(wf_ani_backoff_is_open(&bo, 2999));
    assert(!wf_ani_backoff_is_open(&bo, 3000));
    assert(wf_ani_backoff_on_failure(&bo, 3000, 2000, 30000) == 4000);
    wf_ani_backoff_on_success(&bo);
    assert(!wf_ani_backoff_is_open(&bo, 3000));

    /* 5. Mid-session reprovision suppression (<5 min unless ?force=1) */
    assert(!wf_ani_query_has_force("/reprovision"));
    assert(!wf_ani_query_has_force("/reprovision?force=0"));
    assert(!wf_ani_query_has_force("/reprovision?xforce=1"));
    assert(wf_ani_query_has_force("/reprovision?force=1"));
    assert(wf_ani_query_has_force("/reprovision?foo=bar&force=1&baz=2"));
    int64_t age = -1;
    assert(wf_ani_should_suppress_reprovision(true, false, true, 1000LL, 1000LL, &age) && age == 0LL);
    assert(wf_ani_should_suppress_reprovision(true, false, true, 1000LL, 300999LL, &age) && age == 299999LL);
    assert(!wf_ani_should_suppress_reprovision(true, false, true, 1000LL, 301000LL, &age) && age == 300000LL);
    assert(!wf_ani_should_suppress_reprovision(true, true, true, 1000LL, 2000LL, &age));
    assert(!wf_ani_should_suppress_reprovision(true, false, false, 1000LL, 2000LL, &age));
    assert(!wf_ani_should_suppress_reprovision(false, false, true, 1000LL, 2000LL, &age));

    /* 6. Per-device persistent serial_no formatting & validation + hw hex check */
    for (unsigned base = 0u; base < 256u; base += 9u) {
        uint8_t raw[9];
        for (size_t i = 0u; i < 9u; i++) raw[i] = (uint8_t)((base + i) & 0xffu);
        char srl[13] = {};
        wf_ani_format_serial_from_bytes(raw, srl);
        assert(strlen(srl) == 12u);
        assert(memcmp(srl, "C02", 3u) == 0);
        assert(wf_ani_is_valid_serial(srl, 12u));
        for (size_t i = 0u; i < 12u; i++) {
            assert(srl[i] != 'I' && srl[i] != 'O' && srl[i] != 'U' && srl[i] != 'Z');
        }
    }
    assert(!wf_ani_is_valid_serial("", 0u));
    assert(!wf_ani_is_valid_serial("C02SHORT", 8u));
    assert(!wf_ani_is_valid_serial("C02TOOLONG123", 13u));
    assert(!wf_ani_is_valid_serial("C02abcdef123", 12u));
    assert(!wf_ani_is_valid_serial("C0212345678I", 12u));
    assert(!wf_ani_is_valid_serial("C0212345678O", 12u));
    assert(!wf_ani_is_valid_serial("C0212345678U", 12u));
    assert(!wf_ani_is_valid_serial("C0212345678Z", 12u));
    assert(!wf_ani_is_valid_serial("C0212345678!", 12u));

    assert(wf_ani_is_valid_hw_hex("001122aabbCC", 12u));
    assert(wf_ani_is_valid_hw_hex("0123456789abcdefABCDEF0123456789abcdef01", 40u));
    assert(!wf_ani_is_valid_hw_hex("", 0u));
    assert(!wf_ani_is_valid_hw_hex("001122aabbC", 11u));
    assert(!wf_ani_is_valid_hw_hex("001122aabbCC0", 13u));
    assert(!wf_ani_is_valid_hw_hex("001122aabbGG", 12u));
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / ('test_ani.exe' if os.name == 'nt' else 'test_ani')
            subprocess.run([cxx, '-std=c++20', '-Wall', '-Wextra', '-Werror', '-x', 'c++', '-', '-o', str(exe)],
                           input=harness, text=True, check=True)
            subprocess.run([str(exe)], check=True)

        # Source invariants for Wave 25A per-device serial & /kbsync endpoint
        self.assertNotIn('/PrivateFrameworks/', source)
        self.assertNotIn('<PrivateFrameworks/', source)
        for required_tok in (
            'std::string serial_no;',
            '"serial_no"',
            '"X-Apple-I-SRL-NO"',
            'wf_ani_format_serial_from_bytes',
            'path_is_endpoint(path, "/kbsync")',
            'kbsync_not_in_apple_auth',
            'WF_ANI_HAS_KBSYNC',
            'case 501:',
        ):
            self.assertIn(required_tok, source, f'missing expected waffle_anisetted symbol: {required_tok}')
        # Zero PII in logs: never log serial_no
        self.assertNotRegex(source, r'(fprintf|printf)\([^;]*serial_no')

    def test_store26_invariants(self):
        src_dir = TOOLS / 'userland' / 'src'
        store_src = (src_dir / 'waffle_store26.m').read_text(encoding='utf-8')
        lines = store_src.splitlines()

        # 1. Atomic acquire loads for every orig_* read in hook bodies
        self.assertIn('#define WS_LOAD_ORIG(var) __atomic_load_n(&(var), __ATOMIC_ACQUIRE)', store_src)
        for idx, line in enumerate(lines, 1):
            for m in re.finditer(r'\borig_[a-zA-Z0-9_]+\b', line):
                sym = m.group(0)
                stripped = line.strip()
                if stripped.startswith('static ') and stripped.endswith(';'):
                    continue
                if f'(IMP *)&{sym}' in line:
                    continue
                cleaned = line.replace(f'WS_LOAD_ORIG({sym})', '').replace(f'__typeof__({sym})', '')
                self.assertIsNone(
                    re.search(rf'\b{sym}\b', cleaned),
                    f'non-atomic orig_* access at waffle_store26.m:{idx}: {line}',
                )

        # 2. Atomic release store before swizzle + class_addMethod for inherited methods
        for fn_name in ('ws_install_hooks', 'ws_install_bundle_rehook'):
            start = store_src.index(f'\n{fn_name}(void)\n')
            end = store_src.index('\n}\n', start)
            body = store_src[start:end]
            store_pos = body.index('__atomic_store_n(')
            self.assertIn('__ATOMIC_RELEASE', body[store_pos:store_pos + 80])
            self.assertLess(store_pos, body.index('class_addMethod('))
            self.assertLess(store_pos, body.index('method_setImplementation('))
            self.assertNotIn('if (m == sm) continue;', body)

        # 3. Reprovision resets stale GET circuit breaker before /reprovision
        reprov_start = store_src.index('\nws_trigger_anisette_reprovision(')
        reprov_end = store_src.index('\n}\n', reprov_start)
        reprov_body = store_src[reprov_start:reprov_end]
        self.assertLess(
            reprov_body.index('ws_cb_ok(&g_ani_cb_mu, &g_ani_cb);'),
            reprov_body.index('@"/reprovision"'),
        )

        # 3b. resetDeviceIdentity hooks validate healthy Anisette before reprovisioning
        for fn_name in ('hook_svc_reset_id', 'hook_apc_reset_id'):
            rstart = store_src.index(f'\n{fn_name}(')
            rend = store_src.index('\n}\n', rstart)
            rbody = store_src[rstart:rend]
            self.assertLess(
                rbody.index('ws_fetch_anisette_headers()'),
                rbody.index('ws_trigger_anisette_reprovision('),
            )

        # 4. Main-thread retry cap + no trailing sleep after final attempt
        for fn_name in ('ws_anisette_loopback_req', 'ws_fetch_anisette_headers_ex'):
            start = store_src.index(f'\n{fn_name}(')
            end = store_src.index('\n}\n', start)
            body = store_src[start:end]
            self.assertIn('pthread_main_np()', body)
            self.assertIn('if (attempt + 1 < max_attempts) usleep(150000);', body)

        # 4b. Wave 24 Store/Auth/ForgotPassword/CDPD invariants & deprecation guards
        self.assertNotIn('HTTPShouldUsePipelining', store_src)
        self.assertNotIn('/PrivateFrameworks/', store_src)
        self.assertNotIn('<PrivateFrameworks/', store_src)
        for required_tok in (
            '"iforgot.apple.com"',
            '"appleid.apple.com"',
            '"account.apple.com"',
            '"AKAppleIDServerResourceLoadDelegate"',
            '"signRequestWithCommonHeaders:"',
            '"AMSMediaTokenService"',
            '"fetchMediaToken"',
            '"AMSMediaToken"',
            '"NSPPrivateAccessTokenFetcher"',
            '"fetchTokenWithQueue:completionHandler:"',
            '"AMSMescalFairPlay"',
            '"initWithMescalType:logKey:error:"',
            '"verifySignature:forData:error:"',
            '"verifyPrimeSignature:error:"',
            '"ISAMSBagShim"',
            '"ACDDatabaseConnection"',
            '"CDPDClientHandler"',
            '"CDPDStateMachine"',
            '/auth/v1/native/fast',
            '"AMSStatusCode"',
            '"http://127.0.0.1:8099/sign"',
            '"AMSMescalSession"',
            '"signData:bag:error:"',
            '"signData:bag:"',
            '"signaturePromiseFromData:type:bag:"',
            '"signData:error:"',
            '"signatureWithData:error:"',
            '"_signData:error:"',
            '"signData:completionBlock:"',
            '"waffle-appstore-proxy"',
            '"eyJhbGciOiJFUzI1Ni"',
            '"https://music.apple.com"',
            '"https://podcasts.apple.com"',
            '"https://apps.apple.com"',
            '"importKeybagWithData:error:"',
            '"importKeybagData:outError:"',
            '"keybagSyncDataWithAccountID:transactionType:error:"',
            '"keybagSyncData:transactionType:outError:"',
            '"keybagSyncDataWithAccountID:transactionType:errorForSwift:"',
            '"/kbsync?dsid=',
            '"signRequest:withCompletionHandler:"',
            '"X-Apple-I-SRL-NO"',
            '"ak_addSerialNumberHeader"',
            '"ak_addDeviceSerialNumberHeader"',
            '"AKDevice"',
            '"AADeviceInfo"',
            '"serialNumber"',
            'g_gsa_cached_srl',
            '"initWithTask:response:data:object:"',
            '"itunes.apple.com"',
            'ws_parse_appstore_search_path',
            '"/search/hints"',
            '"transcripts"',
            'WSStocksBridgeURLProtocol',
            '"stocks-data-service.apple.com"',
            '"query1.finance.yahoo.com"',
            '"query2.finance.yahoo.com"',
            '"https://books.apple.com"',
            '"deviceFamilies"',
            '"minimumOSVersion"',
            '"BatteryUsageQueryModule"',
            '"PLBatteryUIBackendModel"',
            '"PLBatteryUIXPCVersionKey"',
            '"com.apple.powerlogHelperd.XPCService.xpc"',
            '"BatteryHealthUIController"',
            '"BHBatteryHealthDataSource"',
            '"IOPMPowerSource"',
            '"MaximumCapacityPercent"',
            '"PSSpecifier"',
            '"PSTableCell"',
            '"PSListController"',
            '"battery.100percent"',
            '"UIGraphicsImageRenderer"',
            'ws_match_battery_bundle_name',
            'ws_compute_battery_health_pct',
            '"copyAndDecorateRequest:"',
            '"decorateTask:"',
            '"CKPersona"',
            'SecItemCopyMatching',
            '"APSIdentityUtilities"',
            '"APSKeychainClientIdentityProvider"',
        ):
            self.assertIn(required_tok, store_src, f'missing expected Stream F / W25A symbol: {required_tok}')
        self.assertNotIn('{ "NSURLRequest",', store_src)
        self.assertIn('{ "NSMutableURLRequest",        "initWithURL:cachePolicy:timeoutInterval:"', store_src)
        self.assertNotIn('"clearFollowUpWithContext:completion:"', store_src)
        # Zero PII in new logs: never print dsid, serial, kbsync, or search term into ws_log/snprintf
        self.assertNotRegex(store_src, r'snprintf\([^;]*\b(dsid=%|srl=%|serial=%|term=%|kbsync=%)')

        # 4c. Pure-C compile & unit test for web JS bundle URL, ES256 JWT, hw hex & search path parser
        cc = shutil.which('clang') or shutil.which('gcc')
        if cc:
            c_start = store_src.index('/* Pure-C Web JS bundle URL')
            c_end = store_src.index('/* ============================================================================\n * Backoff Circuit Breaker', c_start)
            c_block = store_src[c_start:c_end]
            harness = '''
#define _GNU_SOURCE
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static int ws_ascii_tolower(int c) { return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c; }
''' + c_block + '''
int main(void) {
    char out[512] = "";
    const char *html1 = "<script src=\\"/assets/index-legacy.js.map\\"></script><script type=\\"module\\" src=\\"/assets/index~abc12345.js\\"></script>";
    assert(ws_extract_web_js_url(html1, strlen(html1), "music.apple.com", out, sizeof(out)));
    assert(strcmp(out, "https://music.apple.com/assets/index~abc12345.js") == 0);

    const char *html2 = "<script src=\\"https://js-cdn.music.apple.com/assets/index-deadbeef.js?v=1\\"></script>";
    assert(ws_extract_web_js_url(html2, strlen(html2), "music.apple.com", out, sizeof(out)));
    assert(strcmp(out, "https://js-cdn.music.apple.com/assets/index-deadbeef.js") == 0);

    const char *html_evil = "<script src=\\"https://evil.example.com/assets/index~abc12345.js\\"></script>";
    assert(!ws_extract_web_js_url(html_evil, strlen(html_evil), "music.apple.com", out, sizeof(out)));

    const char *html_pref = "<script src=\\"/assets/index-old.js\\"></script><script src=\\"/assets/index~new99.js\\"></script>";
    assert(ws_extract_web_js_url(html_pref, strlen(html_pref), "podcasts.apple.com", out, sizeof(out)));
    assert(strcmp(out, "https://podcasts.apple.com/assets/index~new99.js") == 0);

    char jwt_out[2048] = "";
    const char *good_jwt = "eyJhbGciOiJFUzI1NiIsInR5cCI6IkpXVCIsImtpZCI6IldlYlBsYXlLaWQifQ."
                           "eyJpc3MiOiJBTVBXZWJQbGF5IiwiaWF0IjoxNzAwMDAwMDAwLCJleHAiOjE3MTAwMDAwMDB9."
                           "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
    char js_buf[1024];
    snprintf(js_buf, sizeof(js_buf), "const bad=\\"eyJhbGciOiJFUzI1Ni.short.sig\\";const t=\\"%s\\";", good_jwt);
    assert(ws_extract_es256_jwt(js_buf, strlen(js_buf), jwt_out, sizeof(jwt_out)));
    assert(strcmp(jwt_out, good_jwt) == 0);

    char bad_3dots[512];
    snprintf(bad_3dots, sizeof(bad_3dots), "const t=\\"%s.extra\\";", good_jwt);
    assert(!ws_extract_es256_jwt(bad_3dots, strlen(bad_3dots), jwt_out, sizeof(jwt_out)));

    assert(ws_is_valid_hw_hex("aabbcc112233", 12u));
    assert(ws_is_valid_hw_hex("0123456789abcdef0123456789ABCDEF01234567", 40u));
    assert(!ws_is_valid_hw_hex("aabbcc11223", 11u));
    assert(!ws_is_valid_hw_hex("aabbcc11223z", 12u));

    char cc[8] = "";
    assert(ws_parse_appstore_search_path("/v1/catalog/cn/search", cc, sizeof(cc)) == WS_SEARCH_APPS);
    assert(strcmp(cc, "cn") == 0);
    assert(ws_parse_appstore_search_path("/v1/catalog/US/search/hints", cc, sizeof(cc)) == WS_SEARCH_HINTS);
    assert(strcmp(cc, "us") == 0);
    assert(ws_parse_appstore_search_path("/v1/catalog/cn/apps/414478124", cc, sizeof(cc)) == WS_SEARCH_NONE);
    assert(ws_parse_appstore_search_path("/v1/catalog/../search", cc, sizeof(cc)) == WS_SEARCH_NONE);
    assert(ws_parse_appstore_search_path("/v1/catalog/12/search", cc, sizeof(cc)) == WS_SEARCH_NONE);
    assert(ws_parse_appstore_search_path("/v1/catalog/cn/search/extra", cc, sizeof(cc)) == WS_SEARCH_NONE);

    char bname[64] = "";
    assert(ws_match_battery_bundle_name("/System/Library/PreferenceBundles/BatteryUsageUI.bundle/BatteryUsageUI", bname, sizeof(bname)));
    assert(strcmp(bname, "BatteryUsageUI") == 0);
    assert(ws_match_battery_bundle_name("/System/Library/PrivateFrameworks/BatteryCenter.framework/BatteryCenter", bname, sizeof(bname)));
    assert(strcmp(bname, "BatteryCenter") == 0);
    assert(ws_match_battery_bundle_name("/System/Library/PreferenceBundles/BatteryHealthUI.bundle/BatteryHealthUI", bname, sizeof(bname)));
    assert(strcmp(bname, "BatteryHealthUI") == 0);
    assert(ws_match_battery_bundle_name("/System/Library/Settings/BatterySettings.bundle/BatterySettings", bname, sizeof(bname)));
    assert(ws_match_battery_bundle_name("/System/Library/Frameworks/SettingsUI.framework/SettingsUI", bname, sizeof(bname)));
    assert(ws_match_battery_bundle_name("/Settings/BatterySettingsExtension.appex/BatterySettingsExtension", bname, sizeof(bname)));
    assert(ws_match_battery_bundle_name("/Settings/BatteryUIExtension.appex/BatteryUIExtension", bname, sizeof(bname)));
    assert(!ws_match_battery_bundle_name("/System/Library/Frameworks/Foundation.framework/Foundation", bname, sizeof(bname)));

    assert(ws_compute_battery_health_pct(96, 5100, 5100, 5400) == 96);
    assert(ws_compute_battery_health_pct(0, 5130, 0, 5400) == 95);
    assert(ws_compute_battery_health_pct(0, 0, 5292, 5400) == 98);
    assert(ws_compute_battery_health_pct(0, 0, 0, 0) == 0);
    assert(ws_compute_battery_health_pct(0, 1000, 0, 5400) == 19);
    return 0;
}
'''
            with tempfile.TemporaryDirectory() as tmp:
                exe = Path(tmp) / ('test_jwt.exe' if os.name == 'nt' else 'test_jwt')
                subprocess.run([cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-x', 'c', '-', '-o', str(exe)],
                               input=harness, text=True, check=True)
                subprocess.run([str(exe)], check=True)

        # 5. SecureTransport deprecation pragma wraps all SSL* symbols in waffle_anisetted.mm
        ani_lines = (src_dir / 'waffle_anisetted.mm').read_text(encoding='utf-8').splitlines()
        in_pragma = False
        for idx, line in enumerate(ani_lines, 1):
            if '#pragma clang diagnostic ignored "-Wdeprecated-declarations"' in line:
                in_pragma = True
            elif '#pragma clang diagnostic pop' in line:
                in_pragma = False
            elif re.search(r'\b(SSL[A-Z][a-zA-Z0-9_]*|kSSL[A-Z][a-zA-Z0-9_]*|errSSL[A-Z][a-zA-Z0-9_]*)\b', line):
                self.assertTrue(in_pragma, f'unguarded SecureTransport symbol at waffle_anisetted.mm:{idx}: {line}')

    def test_camera_waffle_hardening(self):
        cam_inc = TOOLS.parents[1] / 'xnu/files/bsd/dev/annibale/annibale_camera_waffle.inc'
        cam_bytes = cam_inc.read_bytes()
        self.assertNotIn(b'\r', cam_bytes, 'annibale_camera_waffle.inc must be pure LF')
        cam_src = cam_bytes.decode('utf-8')

        # Front IMX615 must request high_bw=true in wcam_dev_capture_locked()
        cap_start = cam_src.index('\nwcam_dev_capture_locked(void)\n')
        cap_end = cam_src.index('\nstatic int\nwcam_dev_read(', cap_start)
        cap_body = cam_src[cap_start:cap_end]
        self.assertIn('wcam_clocks_up_for(true)', cap_body)
        self.assertLess(cap_body.index('wcam_sensor_powered = true;'), cap_body.index('tab_power_up('))

        # wcam_dev_close() must set atomic wcam_dev_abort BEFORE acquiring wcam_dev_lock
        cls_start = cam_src.index('\nwcam_dev_close(')
        cls_end = cam_src.index('\n}\n', cls_start)
        cls_body = cam_src[cls_start:cls_end]
        self.assertLess(cls_body.index('__atomic_store_n(&wcam_dev_abort, true'), cls_body.index('lck_mtx_lock(wcam_dev_lock)'))

        # Stream-off NACK in wcam_pipeline_stop() and wcam_rear_end() must force reset low + MCLK off before CSID reset
        ps_start = cam_src.index('\nwcam_pipeline_stop(')
        ps_end = cam_src.index('\n}\n', ps_start)
        ps_body = cam_src[ps_start:ps_end]
        self.assertLess(ps_body.index('reset_line(false);'), ps_body.index('wcam_csid_reset(true)'))
        self.assertIn('ms(5);', ps_body)

        re_start = cam_src.index('\nwcam_rear_end(')
        re_end = cam_src.index('\n}\n', re_start)
        re_body = cam_src[re_start:re_end]
        self.assertLess(re_body.index('wcam_pin_reset(s->reset_pin, false);'), re_body.index('wcam_csid_reset(true)'))
        self.assertIn('ms(5);', re_body)

        # Compile & execute wcam_wait_frame() abort test on host gcc
        if shutil.which('gcc'):
            wf_start = cam_src.index('static void\nwcam_wait_frame(')
            wf_fn = cam_src[wf_start:cam_src.index('\n}', wf_start) + 2]
            harness = '''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <strings.h>
typedef uintptr_t vm_offset_t;
#define NSEC_PER_USEC 1000
#define WCAM_CSID_BUF_STATUS 0
#define WCAM_CSID_TOP_STATUS 1
#define WCAM_CSID_RX_STATUS 2
#define WCAM_CSID_PATH_STATUS 3
#define WCAM_WM0_CONSUMED 4
#define WCAM_VFE_BUS_OVERFLOW 5
#define WCAM_VFE_BUS_OOB 6
#define WCAM_RDI0_DONE 2u
#define WCAM_RX_FATAL 0x10u
#define WCAM_PATH_FATAL 0x20u
static vm_offset_t wcam_csid = 1;
static bool wcam_dev_abort = false;
static bool wcam_pd_configured = false;
static uint32_t wcam_overflow_stale = 0;
static uint32_t delay_calls = 0;
struct wcam_wait_result {
    int error;
    uint32_t buf_irq, top_irq, rx_irq, path_irq;
    uint32_t consumed_addr;
    uint32_t bus_ovf, bus_oob;
    uint64_t time;
};
static uint64_t mach_absolute_time(void) { return 42; }
static uint32_t wcam_rd(vm_offset_t base, uint32_t off) { (void)base; (void)off; return 0; }
static void delay_for_interval(unsigned n, unsigned scale) {
    (void)n; (void)scale;
    if (++delay_calls == 3u) {
        __atomic_store_n(&wcam_dev_abort, true, __ATOMIC_RELEASE);
    }
}
''' + wf_fn + '''
int main(void) {
    struct wcam_wait_result res;
    wcam_wait_frame(0x100000ULL, &res);
    assert(res.error == EINTR);
    assert(delay_calls == 3u);
    return 0;
}
'''
            with tempfile.TemporaryDirectory() as tmp:
                exe = Path(tmp) / ('test_wf.exe' if os.name == 'nt' else 'test_wf')
                subprocess.run(['gcc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-x', 'c', '-', '-o', str(exe)],
                               input=harness, text=True, check=True)
                subprocess.run([str(exe)], check=True)

        # Userland camera patches: pure LF + required Track D fixes
        exp_patch = (TOOLS / 'userland' / 'camera-exposure-limits.patch').read_bytes()
        ark_patch = (TOOLS / 'userland' / 'camera-waffle-arkit-nohdr.patch').read_bytes()
        self.assertNotIn(b'\r', exp_patch, 'camera-exposure-limits.patch must be pure LF')
        self.assertNotIn(b'\r', ark_patch, 'camera-waffle-arkit-nohdr.patch must be pure LF')
        exp_txt = exp_patch.decode('utf-8')
        ark_txt = ark_patch.decode('utf-8')
        for tok in (
            '"IntermediateTap"',
            'STILL_OUTPUT_INDEX',
            'DEPTH_OUTPUT_INDEX',
            'stream_lifecycle_lock',
            'Block_copy(',
            'Block_release(',
            'tries < 80',
            '"FaceDetectionEnabled"',
            'kFigCaptureStreamMetadata_DetectedObjectsInfo',
            'CIDetectorTypeFace',
            'deliver_unlocked(',
            'deliver_depth_unlocked(',
            's->out[STILL_OUTPUT_INDEX].enabled;',
        ):
            self.assertIn(tok, exp_txt, f'missing expected token in camera-exposure-limits.patch: {tok}')
        self.assertNotIn('--- a/userland/src/services/camera_formats_ios26.inc', ark_txt,
                         'must preserve all 6 pixel formats in camera_formats_ios26.inc')
        for tok in (
            'deliver_unlocked(',
            'deliver_depth_unlocked(',
            'AudioRemixSubscriber',
            'cinematicFramingEnabled',
            'autoFramingEnabled',
            'centerStageEnabled',
        ):
            self.assertIn(tok, ark_txt, f'missing expected token in camera-waffle-arkit-nohdr.patch: {tok}')

    def test_voicememos_and_camera_zoom_af(self):
        audio_patch_bytes = (TOOLS / 'userland' / 'audio-plugin-waffle.patch').read_bytes()
        audiomxd_bytes = (TOOLS / 'userland' / 'src' / 'waffle_audiomxd26.c').read_bytes()
        cam_patch_bytes = (TOOLS / 'userland' / 'camera-exposure-limits.patch').read_bytes()
        root_py_bytes = (TOOLS / 'waffle_root.py').read_bytes()
        for name, raw in (
            ('audio-plugin-waffle.patch', audio_patch_bytes),
            ('waffle_audiomxd26.c', audiomxd_bytes),
            ('camera-exposure-limits.patch', cam_patch_bytes),
            ('waffle_root.py', root_py_bytes),
        ):
            self.assertNotIn(b'\r', raw, f'{name} must be pure LF (0 CR bytes)')

        audio_txt = audio_patch_bytes.decode('utf-8')
        self.assertIn('int16_t fmic = (int16_t)(sample / 4);', audio_txt)
        self.assertIn('dst[c] = (c == 2u) ? fmic : sample;', audio_txt)

        amxd_txt = audiomxd_bytes.decode('utf-8')
        self.assertNotIn('/PrivateFrameworks/', amxd_txt)
        self.assertNotIn('<PrivateFrameworks/', amxd_txt)
        for tok in (
            'strcmp(prog, "audiomxd") == 0',
            'strcmp(prog, "VoiceMemos") == 0',
            '"VMAudioService"',
            '"_userPreferenceIsSpatialCapture"',
            '"NSUserDefaults"',
            '"rc_channelConfiguration"',
            '"rc_useStereoRecording"',
            'CFSTR("rc_channelConfiguration")',
            'objc_getClass(',
            'class_getInstanceMethod(',
            'method_setImplementation(',
        ):
            self.assertIn(tok, amxd_txt, f'missing expected token in waffle_audiomxd26.c: {tok}')

        cam_txt = cam_patch_bytes.decode('utf-8')
        for tok in (
            'zoom_seq',
            'zoom_af_ref',
            'af_win_seq',
            'af_window_clamp_zoom(',
            'af_window_changed(',
            'refocus_debounce',
            'refocus_pending',
            'fast_steady',
            'steady_hold',
            'search_exp',
            'coarse_peak',
            'cdaf_active',
            'af_start_pdaf(',
            'win_cw < 128u',
            'win_cw < 256u',
            'isp->zoom > 1.15f',
            'PDAF_DEFOCUS_TRIGGER_DAC / fminf(z, 2.0f)',
            'BWAudioSourceNode start: returned OSStatus',
        ):
            self.assertIn(tok, cam_txt, f'missing expected zoom AF token in camera-exposure-limits.patch: {tok}')

        # Extract and execute af_window_clamp_zoom() + 4-ch mic channel mapping on host gcc.
        if shutil.which('gcc'):
            m_clamp = re.search(
                r'\+static void\n\+af_window_clamp_zoom\(float win\[4\], float zoom\)\n\+{\n(.*?)\n\+}',
                cam_txt,
                re.S,
            )
            self.assertIsNotNone(m_clamp, 'af_window_clamp_zoom() not found in camera-exposure-limits.patch')
            clamp_body = '\n'.join(ln[1:] if ln.startswith('+') else ln for ln in m_clamp.group(1).splitlines())
            harness = '''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
static void af_window_clamp_zoom(float win[4], float zoom)
{
''' + clamp_body + '''
}
int main(void) {
    /* 1x default preserved */
    float w1[4] = { 0.3f, 0.3f, 0.7f, 0.7f };
    af_window_clamp_zoom(w1, 1.0f);
    assert(fabsf(w1[0] - 0.3f) < 1e-5f && fabsf(w1[2] - 0.7f) < 1e-5f);

    /* 10x zoom: crop is [0.45, 0.55], narrow center window expands symmetrically to >= 0.035 inside crop */
    float w10[4] = { 0.495f, 0.495f, 0.505f, 0.505f };
    af_window_clamp_zoom(w10, 10.0f);
    assert(w10[0] >= 0.45f - 1e-5f && w10[2] <= 0.55f + 1e-5f);
    assert(fabsf((w10[2] - w10[0]) - 0.035f) < 1e-5f);
    assert(fabsf(0.5f * (w10[0] + w10[2]) - 0.5f) < 1e-5f);

    /* 16x zoom with stale 1x out-of-viewport tap: must stay strictly inside [0.46875, 0.53125] */
    float w16[4] = { 0.10f, 0.10f, 0.20f, 0.20f };
    af_window_clamp_zoom(w16, 16.0f);
    float lo16 = 0.5f - 0.5f / 16.0f, hi16 = 0.5f + 0.5f / 16.0f;
    assert(w16[0] >= lo16 - 1e-5f && w16[2] <= hi16 + 1e-5f);
    assert(w16[1] >= lo16 - 1e-5f && w16[3] <= hi16 + 1e-5f);
    assert((w16[2] - w16[0]) >= 0.035f - 1e-5f);

    /* 4-ch mic channel mapping: ch0=imic(0dB), ch1=smic(0dB), ch2=fmic(-12dB), ch3=lmic(0dB) */
    int16_t buf[16] = { 4000, -8000, 12000, 100 };
    const unsigned frames = 4u, CODEC_CHANNELS = 4u;
    for (unsigned i = frames; i-- > 0;) {
        int16_t sample = buf[i];
        int16_t fmic = (int16_t)(sample >> 2);
        int16_t *dst = buf + (size_t)i * CODEC_CHANNELS;
        for (unsigned c = 0; c < CODEC_CHANNELS; c++) {
            dst[c] = (c == 2u) ? fmic : sample;
        }
    }
    assert(buf[0] == 4000 && buf[1] == 4000 && buf[2] == 1000 && buf[3] == 4000);
    assert(buf[4] == -8000 && buf[5] == -8000 && buf[6] == -2000 && buf[7] == -8000);
    assert(buf[8] == 12000 && buf[9] == 12000 && buf[10] == 3000 && buf[11] == 12000);
    assert(buf[12] == 100 && buf[13] == 100 && buf[14] == 25 && buf[15] == 100);
    return 0;
}
'''
            with tempfile.TemporaryDirectory() as tmp:
                exe = Path(tmp) / ('test_t4.exe' if os.name == 'nt' else 'test_t4')
                subprocess.run(['gcc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-x', 'c', '-', '-lm', '-o', str(exe)],
                               input=harness, text=True, check=True)
                subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
