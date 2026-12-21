"""Inspect and rebuild mkapfs Waffle ramdisks, preserving modes and ownership."""
import argparse
import hashlib
import os
import plistlib
import stat
import sys
import tempfile
from pathlib import Path

from camera_profiles import descriptor, FRONT, BACK

TOOLS_ROOT = Path(__file__).resolve()
DEFAULT_APFS = TOOLS_ROOT.parents[4] / "ref/k90-userland-src/userland/tools/apfs"
INPUT26_TARGETS = (
    "bin/input26-service",
    "lib/AnnibaleMetal.bundle/AnnibaleMetal",
    "lib/libannibalemetal.dylib",
    "lib/libannibale-sbmetal-experiment.dylib",
    "lib/libannibale-statusbar.dylib",
)
INPUT26_MEDIA_TARGET = "lib/libannibale-media.dylib"
INPUT26_AUDIO_TARGET = "lib/AnnibaleAudio.driver/AnnibaleAudio"
INPUT26_OPTIONAL_DYLIBS = (
    ("lib/libannibale-compass26.dylib", "/annibale/lib/libannibale-compass26.dylib locationd Compass Maps Weather Measure"),
    ("lib/libannibale-store26.dylib", "/annibale/lib/libannibale-store26.dylib appstored AppStore Music itunesstored amsengagementd amsaccountsd accountsd akd"),
    ("lib/libannibale-oslog.dylib", "/annibale/lib/libannibale-oslog.dylib CommCenter"),
)
PRUNE_LAUNCH_DAEMONS = (
    "/System/Library/LaunchDaemons/com.apple.mobile.lockdown.plist",
)


class RawImage:
    def __init__(self, path):
        self.data = Path(path).read_bytes()

    def read(self, offset, count):
        return self.data[offset:offset + count]


def load_apfs_tools(apfs_tools):
    path = Path(apfs_tools or DEFAULT_APFS).resolve()
    if not all((path / name).is_file() for name in ("apfs_reader.py", "mkapfs.py")):
        raise FileNotFoundError(f"K90 APFS tools not found in {path}; use --apfs-tools")
    if str(path) not in sys.path:
        sys.path.insert(0, str(path))


def volume(path, *, apfs_tools=None):
    load_apfs_tools(apfs_tools)
    import apfs_reader

    v, = apfs_reader.Container(str(path), image=RawImage(path)).volumes()
    return v


def inspect_root(path, *, apfs_tools=None):
    v = volume(path, apfs_tools=apfs_tools)

    def read(name):
        hit = v.lookup('/fw/' + name)
        if not hit or hit[1] != 8:
            return b''
        node = v.inode(hit[0])
        if node.decmpfs:
            raise ValueError('compressed firmware: ' + name)
        return node.contents()

    required = ['bdwlan.b0c', 'amss20.bin', 'regdb.bin', 'imx615.tab', 'sns/MANIFEST']
    missing = [name for name in required if not read(name)]
    if missing:
        raise ValueError('missing firmware: ' + ', '.join(missing))
    seeds = read('sns/MANIFEST').decode().splitlines()
    if not seeds:
        raise ValueError('empty sensor manifest')
    for seed in seeds:
        if '\\' in seed or any(part in ('', '.', '..') for part in seed.split('/')):
            raise ValueError(f'invalid sensor manifest path: {seed!r}')
        entry = v.lookup('/fw/sns/' + seed)
        if entry is None or entry[1] != 8 or v.inode(entry[0]).decmpfs:
            raise ValueError(f'missing or unreadable sensor manifest entry: {seed!r}')
    cameras = []
    for name, profile, sensor in [('imx615.tab', FRONT, 2), ('lyt808.tab', BACK, 1)]:
        table = read(name)
        if not table:
            print('WARNING: no ' + name + ' - rear camera unavailable', file=sys.stderr)
            continue
        cameras.append(name)
        expected = descriptor(table, sensor)
        if read(profile) != expected:
            raise ValueError('missing or mismatched camera descriptor: ' + profile)
    print(f'{path}: verified board, WLAN, {len(seeds)} sensor entries and {cameras}')


def install_input26(root, artifacts, scratch):
    media = artifacts / Path(INPUT26_MEDIA_TARGET).name
    audio = artifacts / Path(INPUT26_AUDIO_TARGET).name
    # Earlier workflow artifacts did not include the camera or audio HAL binaries.
    paths = INPUT26_TARGETS
    if media.exists() or media.with_name(media.name + '.sha256').exists():
        paths += (INPUT26_MEDIA_TARGET,)
    if audio.exists() or audio.with_name(audio.name + '.sha256').exists():
        paths += (INPUT26_AUDIO_TARGET,)
    for path in paths:
        node = root
        for part in path.split('/'):
            node = node.children.get(part)
            if node is None:
                raise ValueError(f"base ramdisk is missing /{path}")
        if not stat.S_ISREG(node.mode):
            raise ValueError(f"expected regular userland file: /{path}")
        artifact = artifacts / node.name
        data = artifact.read_bytes()
        fields = artifact.with_name(artifact.name + '.sha256').read_text(encoding='ascii').split()
        if not data or not fields or hashlib.sha256(data).hexdigest() != fields[0].lower():
            raise ValueError(f"invalid input26 artifact digest: {artifact}")
        # The validated copy is the one mkapfs reads, even if the download is later replaced.
        staged = scratch / ('input26-' + node.name)
        staged.write_bytes(data)
        node.source = staged

    import mkapfs
    lib_dir = root.children.get('lib')
    etc_dir = root.children.get('etc')
    inject_node = etc_dir.children.get('inject.conf') if etc_dir else None
    inject_text = Path(inject_node.source).read_text(encoding='utf-8') if inject_node else ''
    inject_changed = False
    for rel_path, inject_line in INPUT26_OPTIONAL_DYLIBS:
        fname = Path(rel_path).name
        artifact = artifacts / fname
        if not artifact.exists():
            continue
        data = artifact.read_bytes()
        fields = artifact.with_name(fname + '.sha256').read_text(encoding='ascii').split()
        if not data or not fields or hashlib.sha256(data).hexdigest() != fields[0].lower():
            raise ValueError(f"invalid input26 artifact digest: {artifact}")
        staged = scratch / ('input26-' + fname)
        staged.write_bytes(data)
        if lib_dir is not None:
            lib_dir.children[fname] = mkapfs.Node(fname, stat.S_IFREG | 0o755, source=staged)
        if inject_node is not None:
            lib_prefix = f"/annibale/lib/{fname} "
            lines = inject_text.splitlines()
            replaced = False
            new_lines = []
            for ln in lines:
                if ln.startswith(lib_prefix) or ln == f"/annibale/lib/{fname}":
                    if not replaced:
                        new_lines.append(inject_line)
                        replaced = True
                    # Drop any duplicate entries for the same dylib.
                    if ln != inject_line:
                        inject_changed = True
                else:
                    new_lines.append(ln)
            if not replaced:
                new_lines.append(inject_line)
                inject_changed = True
            elif len(new_lines) != len(lines):
                inject_changed = True
            inject_text = '\n'.join(new_lines) + ('\n' if new_lines else '')
    if inject_changed and inject_node is not None:
        staged_inj = scratch / 'inject.conf'
        staged_inj.write_text(inject_text, encoding='utf-8', newline='\n')
        inject_node.source = staged_inj

    # Enable VirtualAudio DisableOutputProcessing=True so iOS 26 routes system/Control Center/button
    # volume directly through AnnibaleAudio.driver OBJECT_SPEAKER_VOLUME -> /dev/annibale-audio
    # instead of the iPhone 17 SmartAmp DSP graph (while keeping linear haptic Actuator active).
    var_dir = root.children.get('var')
    if var_dir is not None and etc_dir is not None:
        va_bytes = plistlib.dumps({'DisableOutputProcessing': True}, fmt=plistlib.FMT_BINARY)
        staged_va = scratch / 'com.apple.audio.virtualaudio.plist'
        staged_va.write_bytes(va_bytes)
        mob_dir = var_dir.children.get('mobile')
        lib_mob = mob_dir.children.get('Library') if mob_dir else None
        pref_mob = lib_mob.children.get('Preferences') if lib_mob else None
        if pref_mob is not None:
            pref_mob.children['com.apple.audio.virtualaudio.plist'] = mkapfs.Node(
                'com.apple.audio.virtualaudio.plist', stat.S_IFREG | 0o644, source=staged_va,
            )
            skel_node = etc_dir.children.get('var.skel')
            if skel_node is not None:
                skel_text = Path(skel_node.source).read_text(encoding='utf-8')
                va_lines = (
                    'f\t644\t501\t501\t/private/var/mobile/Library/Preferences/com.apple.audio.virtualaudio.plist\t/var/mobile/Library/Preferences/com.apple.audio.virtualaudio.plist',
                    'f\t644\t0\t0\t/private/var/root/Library/Preferences/com.apple.audio.virtualaudio.plist\t/var/mobile/Library/Preferences/com.apple.audio.virtualaudio.plist',
                    'f\t644\t0\t0\t/private/var/preferences/com.apple.audio.virtualaudio.plist\t/var/mobile/Library/Preferences/com.apple.audio.virtualaudio.plist',
                )
                skel_changed = False
                for vl in va_lines:
                    if vl not in skel_text:
                        if skel_text and not skel_text.endswith('\n'):
                            skel_text += '\n'
                        skel_text += vl + '\n'
                        skel_changed = True
                if skel_changed:
                    staged_skel = scratch / 'var.skel'
                    staged_skel.write_text(skel_text, encoding='utf-8', newline='\n')
                    skel_node.source = staged_skel

    # Prune K90-denied lockdownd (keep airplayd intact so VirtualAudio Speaker/Actuator routing stays healthy).
    xpc_dir = root.children.get('xpc')
    lp_node = xpc_dir.children.get('launchd.plist') if xpc_dir else None
    if lp_node is not None and PRUNE_LAUNCH_DAEMONS:
        pl = plistlib.loads(Path(lp_node.source).read_bytes())
        ld = pl.get('LaunchDaemons')
        if isinstance(ld, dict):
            removed = [k for k in PRUNE_LAUNCH_DAEMONS if ld.pop(k, None) is not None]
            if removed:
                staged_lp = scratch / 'launchd.plist'
                staged_lp.write_bytes(plistlib.dumps(pl, fmt=plistlib.FMT_BINARY))
                lp_node.source = staged_lp


def rebuild(base, firmware, output, *, apfs_tools=None, input26_artifacts=None):
    v = volume(base, apfs_tools=apfs_tools)
    import mkapfs

    if output.exists():
        raise FileExistsError(output)
    if firmware is not None and (not firmware.is_dir() or firmware.is_symlink()):
        raise ValueError(f"expected a firmware directory: {firmware}")
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp, tempfile.TemporaryFile() as spool:
        def clone(name, oid):
            inode = v.inode(oid)
            node = mkapfs.Node(name, inode.mode)
            node.uid, node.gid = inode.owner, inode.group
            if inode.is_dir:
                node.children = {n: clone(n, i) for n, i, _ in v.dir_entries(oid)}
            elif inode.is_link:
                node.target = inode.contents()
            elif inode.is_reg:
                node.source = Path(tmp) / f'inode-{oid}'
                node.source.write_bytes(inode.contents())
            else:
                raise ValueError(name)
            return node

        root = clone('', 2)
        fw_dir = root.children.get('fw')
        if fw_dir is None or not stat.S_ISDIR(fw_dir.mode):
            raise ValueError('base ramdisk has no /fw directory')
        fw = fw_dir.children
        def normalize(node):
            if stat.S_ISDIR(node.mode):
                node.mode = stat.S_IFDIR | 0o755
                for child in node.children.values():
                    normalize(child)
            elif stat.S_ISREG(node.mode):
                node.mode = stat.S_IFREG | 0o644
            else:
                raise ValueError(f"unsupported firmware entry: {node.name}")
        if firmware is not None:
            overlay = mkapfs.read_tree(firmware)
            normalize(overlay)
            fw.update(overlay.children)
        if input26_artifacts is not None:
            install_input26(root, input26_artifacts, Path(tmp))
        # Drop foreign board and GPU blobs only with complete Waffle replacements.
        if all(n in fw for n in ('bdwlan.b0c', 'gen70900_sqe.fw', 'gen70900_aqe.fw', 'gmu_gen70900.bin')):
            for old in ('bdwlan.e0c', 'gen80000_aqe.fw', 'gen80000_sqe.fw', 'gen80000_gmu.bin'):
                fw.pop(old, None)
        for tab, profile, sensor in [('imx615.tab', FRONT, 2), ('lyt808.tab', BACK, 1)]:
            if tab in fw:
                if not stat.S_ISREG(fw[tab].mode):
                    raise ValueError(f"expected regular camera table: {tab}")
                src = Path(tmp) / profile
                src.write_bytes(descriptor(Path(fw[tab].source).read_bytes(), sensor))
                fw[profile] = mkapfs.Node(profile, stat.S_IFREG | 0o644, source=src)
        vol = mkapfs.Volume(0, v.volname, root, True, v.last_mod_time, spool, ['fw'])
        vol.role = v.role
        container = mkapfs.Container([vol], 128, output.name)
        container.layout()
        staged = Path(tmp) / 'root.apfs'
        container.write(str(staged))
        inspect_root(staged, apfs_tools=apfs_tools)
        os.link(staged, output)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog='To update userland only, pass ROOT NEW_ROOT --input26-artifacts DIRECTORY.',
    )
    parser.add_argument('root', type=Path)
    parser.add_argument('firmware', nargs='?', type=Path)
    parser.add_argument('output', nargs='?', type=Path)
    parser.add_argument('--apfs-tools', type=Path)
    parser.add_argument('--input26-artifacts', type=Path,
                        help='Update userland binaries from an extracted waffle-input26 Actions artifact')
    args = parser.parse_args()
    if args.firmware is None and args.input26_artifacts is None:
        inspect_root(args.root, apfs_tools=args.apfs_tools)
    elif args.input26_artifacts is not None and args.output is None and args.firmware is not None:
        # With no firmware overlay, the second positional argument is the new ramdisk.
        rebuild(args.root, None, args.firmware, apfs_tools=args.apfs_tools,
                input26_artifacts=args.input26_artifacts)
    elif args.output is None:
        parser.error('a firmware directory and output path are both required for a rebuild')
    else:
        rebuild(args.root, args.firmware, args.output, apfs_tools=args.apfs_tools,
                input26_artifacts=args.input26_artifacts)


if __name__ == '__main__':
    main()
