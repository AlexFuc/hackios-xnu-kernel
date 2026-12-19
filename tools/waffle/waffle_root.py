"""Inspect and rebuild mkapfs Waffle ramdisks, preserving modes and ownership."""
import argparse
import os
import stat
import sys
import tempfile
from pathlib import Path

from camera_profiles import descriptor, FRONT, BACK

TOOLS_ROOT = Path(__file__).resolve()
DEFAULT_APFS = TOOLS_ROOT.parents[4] / "ref/k90-userland-src/userland/tools/apfs"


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


def rebuild(base, firmware, output, *, apfs_tools=None):
    v = volume(base, apfs_tools=apfs_tools)
    import mkapfs

    if output.exists():
        raise FileExistsError(output)
    if not firmware.is_dir() or firmware.is_symlink():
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
        overlay = mkapfs.read_tree(firmware)
        normalize(overlay)
        fw.update(overlay.children)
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
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path)
    parser.add_argument('firmware', nargs='?', type=Path)
    parser.add_argument('output', nargs='?', type=Path)
    parser.add_argument('--apfs-tools', type=Path)
    args = parser.parse_args()
    if args.firmware is None:
        inspect_root(args.root, apfs_tools=args.apfs_tools)
    elif args.output is None:
        parser.error('a firmware directory and output path are both required for a rebuild')
    else:
        rebuild(args.root, args.firmware, args.output, apfs_tools=args.apfs_tools)


if __name__ == '__main__':
    main()
