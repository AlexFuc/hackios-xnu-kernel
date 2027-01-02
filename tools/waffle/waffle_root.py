"""Inspect and rebuild mkapfs Waffle ramdisks, preserving modes and ownership."""
import argparse
import hashlib
import os
import plistlib
import stat
import sys
import tempfile
from pathlib import Path

from camera_profiles import descriptor, FRONT, BACK, UW, TELE

TOOLS_ROOT = Path(__file__).resolve()
DEFAULT_APFS = TOOLS_ROOT.parents[4] / "ref/k90-userland-src/userland/tools/apfs"
INPUT26_TARGETS = (
    "bin/input26-service",
    "lib/AnnibaleMetal.bundle/AnnibaleMetal",
    "lib/libannibalemetal.dylib",
    "lib/libannibale-sbmetal-experiment.dylib",
    "lib/libannibale-statusbar.dylib",
)
# Exact three-file set from the successful Wave61 RAM-only observation.
# This is an explicitly selected, reproducible artifact profile, not a
# relaxation of the default 384-byte ABI check or a claim of permanent GPU
# correctness. Native Metal provenance is Wave29 (1ee4053); AIR is R27.
WAVE61_GRAPHICS_PROFILE = "wave61-golden"
WAVE61_GRAPHICS_SHA256 = {
    "AnnibaleMetal": "247b404ef41025d5960eb10864ea045b8e35e1ff7b4d7078f1bf6dc24dfe1acb",
    "libannibalemetal.dylib": "5d0b7cd3012cda712c2cfc7dd3af213dd7eecd56c1a1c3071cee1c8c15f43426",
    "libannibaleair.dylib": "4f518e4ab6fc3d9ebe81cab665f45d73a8318d5052bc65f2428c8d6b532b0c18",
}
INPUT26_MEDIA_TARGET = "lib/libannibale-media.dylib"
INPUT26_AUDIO_TARGET = "lib/AnnibaleAudio.driver/AnnibaleAudio"
INPUT26_OPTIONAL_DYLIBS = (
    ("lib/libannibale-audiomxd26.dylib", "/annibale/lib/libannibale-audiomxd26.dylib audiomxd VoiceMemos"),
    ("lib/libannibale-compass26.dylib", "/annibale/lib/libannibale-compass26.dylib locationd geod Compass Maps Weather Measure"),
    ("lib/libannibale-store26.dylib", "/annibale/lib/libannibale-store26.dylib appstored AppStore Games Music Podcasts Books AppleTV Stocks StocksWidget itunesstored amsengagementd amsaccountsd accountsd akd Preferences BatterySettingsExtension BatteryUIExtension appleaccountd jetpackassetd storekitd itunescloudd absd cdpd ind familycircled cloudd apsd com.apple.sbd ProtectedCloudKeySyncing dataaccessd calaccessd cloudphotod photolibraryd bookdatastored findmydeviced AccountAuthenticationDialog AuthKitUIService AuthenticationServicesAgent WebSheet com.apple.WebKit.Networking"),
    ("lib/libannibale-authcompat.dylib", "/annibale/lib/libannibale-authcompat.dylib akd accountsd appleaccountd cdpd mobileactivationd Preferences Setup PurpleBuddy cloudd apsd ind identityservicesd familycircled AuthKitUIService AuthenticationServicesUI AuthorizationPromptService AppStore appstored amsaccountsd itunesstored amsengagementd storekitd jetpackassetd MobileStore Weather weatherd WeatherWidget Stocks Music installd"),
    ("lib/libannibale-face-sb.dylib", "/annibale/lib/libannibale-face-sb.dylib SpringBoard"),
    ("lib/libannibale-waffle-bb26.dylib", "/annibale/lib/libannibale-waffle-bb26.dylib CommCenter"),
    ("lib/libannibale-oslog.dylib", "/annibale/lib/libannibale-oslog.dylib CommCenter"),
)
STATUSBAR_EXTRA_PROCS = ("Games", "AppleTV")
APP_EXTRA_PROCS = ("WebSheet", "com.apple.WebKit.WebContent.EnhancedSecurity")
INPUT26_OPTIONAL_BINS = (
    "waffle_probe",
    "waffle_anisetted",
    "waffle_nacd",
    "waffle_fairplayd",
    "waffle_faced",
    "waffle_jpegd",
)
PRUNE_LAUNCH_DAEMONS = (
    "/System/Library/LaunchDaemons/com.apple.mobile.lockdown.plist",
    "/System/Library/LaunchDaemons/com.apple.powerlogHelperd.plist",
    "/System/Library/LaunchDaemons/com.apple.PerfPowerServicesExtended.plist",
)
JETSAM_DAEMON_LIMITS = {
    "/System/Library/LaunchDaemons/com.apple.apsd.plist": {
        "ActiveSoftMemoryLimit": 48,
        "InactiveHardMemoryLimit": 32,
    },
    "/System/Library/LaunchDaemons/com.apple.SecureBackupDaemon.plist": {
        "ActiveSoftMemoryLimit": 48,
        "InactiveHardMemoryLimit": 32,
    },
    "/System/Library/LaunchDaemons/com.apple.ckdiscretionaryd.plist": {
        "ActiveSoftMemoryLimit": 48,
        "InactiveHardMemoryLimit": 32,
    },
}
ANISETTED_LAUNCH_DAEMON_KEY = "/System/Library/LaunchDaemons/com.annibale.waffle-anisetted.plist"
ANISETTED_LAUNCH_DAEMON = {
    "Label": "com.annibale.waffle-anisetted",
    "ProgramArguments": ["/annibale/bin/waffle_anisetted"],
    "RunAtLoad": True,
    "KeepAlive": True,
    "EnablePressuredExit": False,
    "ExitTimeOut": 3,
    "ThrottleInterval": 2,
    "ProcessType": "Interactive",
    "UserName": "root",
    "JetsamProperties": {
        "ActiveSoftMemoryLimit": 48,
        "InactiveHardMemoryLimit": 32,
        "JetsamMemoryLimit": 48,
        "JetsamPriority": 100,
    },
    "StandardOutPath": "/private/var/tmp/waffle_anisetted.log",
    "StandardErrorPath": "/private/var/tmp/waffle_anisetted.log",
}

NACD_LAUNCH_DAEMON_KEY = "/System/Library/LaunchDaemons/com.annibale.waffle-nacd.plist"
NACD_LAUNCH_DAEMON = {
    "Label": "com.annibale.waffle-nacd",
    "ProgramArguments": ["/annibale/bin/waffle_nacd", "--port", "19836"],
    "RunAtLoad": True,
    "KeepAlive": True,
    "EnablePressuredExit": False,
    "ExitTimeOut": 3,
    "ThrottleInterval": 2,
    "ProcessType": "Interactive",
    "UserName": "root",
    "JetsamProperties": {
        "ActiveSoftMemoryLimit": 96,
        "InactiveHardMemoryLimit": 64,
        "JetsamMemoryLimit": 96,
        "JetsamPriority": 100,
    },
    "StandardOutPath": "/private/var/tmp/waffle_nacd.log",
    "StandardErrorPath": "/private/var/tmp/waffle_nacd.log",
}

FAIRPLAYD_LAUNCH_DAEMON_KEY = "/System/Library/LaunchDaemons/com.annibale.waffle-fairplayd.plist"
FAIRPLAYD_LAUNCH_DAEMON = {
    "Label": "com.annibale.waffle-fairplayd",
    "ProgramArguments": ["/annibale/bin/waffle_fairplayd", "--port", "6968"],
    "RunAtLoad": True,
    "KeepAlive": True,
    "EnablePressuredExit": False,
    "ExitTimeOut": 3,
    "ThrottleInterval": 2,
    "ProcessType": "Interactive",
    "UserName": "root",
    "JetsamProperties": {
        "ActiveSoftMemoryLimit": 64,
        "InactiveHardMemoryLimit": 48,
        "JetsamMemoryLimit": 64,
        "JetsamPriority": 100,
    },
    "StandardOutPath": "/private/var/tmp/waffle_fairplayd.log",
    "StandardErrorPath": "/private/var/tmp/waffle_fairplayd.log",
}

# Persistent /private/var/waffle_auth/ runtime-staged LaunchDaemons driven by
# init's --exec-prefer / --exec-if-present helpers (zero RAM-disk bloat;
# SuccessfulExit=False exits cleanly with zero respawn loop when absent).
WAFFLE_AUTH_ANISETTED_DAEMON = {
    **ANISETTED_LAUNCH_DAEMON,
    "ProgramArguments": [
        "/annibale/sbin/init", "--exec-prefer",
        "/private/var/waffle_auth/bin/waffle_anisetted",
        "/annibale/bin/waffle_anisetted",
    ],
}
WAFFLE_AUTH_NACD_DAEMON = {
    **NACD_LAUNCH_DAEMON,
    "ProgramArguments": [
        "/annibale/sbin/init", "--exec-if-present",
        "/private/var/waffle_auth/bin/waffle_nacd", "--port", "19836",
    ],
    "KeepAlive": {"SuccessfulExit": False},
}
WAFFLE_AUTH_FAIRPLAYD_DAEMON = {
    **FAIRPLAYD_LAUNCH_DAEMON,
    "ProgramArguments": [
        "/annibale/sbin/init", "--exec-if-present",
        "/private/var/waffle_auth/bin/waffle_fairplayd", "--port", "6968",
    ],
    "KeepAlive": {"SuccessfulExit": False},
}


FACED_LAUNCH_DAEMON_KEY = "/System/Library/LaunchDaemons/com.annibale.waffle-faced.plist"
FACED_LAUNCH_DAEMON = {
    "Label": "com.annibale.waffle-faced",
    "ProgramArguments": ["/annibale/bin/waffle_faced", "daemon", "-u", "501"],
    "RunAtLoad": True,
    "KeepAlive": True,
    "EnablePressuredExit": False,
    "ExitTimeOut": 3,
    "ThrottleInterval": 2,
    "ProcessType": "Interactive",
    "UserName": "root",
    "Umask": 0o077,
    "JetsamProperties": {
        "ActiveSoftMemoryLimit": 64,
        "InactiveHardMemoryLimit": 48,
        "JetsamMemoryLimit": 64,
        "JetsamPriority": 100,
    },
    "StandardOutPath": "/private/var/tmp/waffle_faced.log",
    "StandardErrorPath": "/private/var/tmp/waffle_faced.log",
}

JPEGD_LAUNCH_DAEMON_KEY = "/System/Library/LaunchDaemons/com.annibale.waffle-jpegd.plist"
JPEGD_LAUNCH_DAEMON = {
    "Label": "com.annibale.waffle-jpegd",
    "ProgramArguments": ["/annibale/bin/waffle_jpegd", "--daemon"],
    "RunAtLoad": True,
    "KeepAlive": False,
    "ProcessType": "Background",
    "UserName": "root",
    "StandardOutPath": "/private/var/tmp/waffle_jpegd.log",
    "StandardErrorPath": "/private/var/tmp/waffle_jpegd.log",
}


# Stock 23G90 on-demand keybagd LaunchDaemon (matching keybagd-enable.patch /
# mkjobs.py --rest output) so MobileKeyBag + MiniAKS v2 can create, persist,
# and unlock the system passcode keybag without hanging Settings passcode setup.
KEYBAGD_LAUNCH_DAEMON_KEY = "/System/Library/LaunchDaemons/com.apple.mobile.keybagd.plist"
KEYBAGD_LAUNCH_DAEMON = {
    "EnablePressuredExit": True,
    "EnvironmentVariables": {
        "__CFPREFERENCES_AVOID_DAEMON": "1",
        "__CF_USER_TEXT_ENCODING": "0x0:0:0",
    },
    "Label": "com.apple.mobile.keybagd",
    "MachServices": {
        "com.apple.mobile.keybagd.mach": True,
        "com.apple.mobile.keybagd.xpc": True,
    },
    "OnDemand": True,
    "POSIXSpawnType": "Interactive",
    "ProgramArguments": ["/usr/libexec/keybagd", "-t", "15"],
    "StandardOutPath": "/dev/console",
    "StandardErrorPath": "/dev/console",
}


# Face ID (Pearl) bootstrap: standalone clean-room /annibale/bin/waffle_pearld
# hosts BiometricKitXPCServer directly on com.apple.pearld + com.apple.biometrickitd
# without extracting Apple's /usr/libexec/biometrickitd or patching /sbin/init.
# Optional libBKDM1.dylib + rebuilt init are still supported for legacy plugin mode.
PEARL_DAEMON_ARTIFACT = "waffle_pearld"
BKDM_PLUGIN_ARTIFACT = "libBKDM1.dylib"
INIT_ARTIFACT = "init"
PEARL_LAUNCH_DAEMON_KEY = "/System/Library/LaunchDaemons/com.apple.biometrickitd.pearl.plist"
PEARL_LAUNCH_DAEMON = {
    "Label": "com.apple.biometrickitd.pearl",
    "Program": "/annibale/bin/waffle_pearld",
    "MachServices": {
        "com.apple.pearld": True,
        "com.apple.biometrickitd": True,
    },
    "LaunchEvents": {
        "com.apple.notifyd.matching": {
            "com.apple.managedconfiguration.passcodechanged": {
                "Notification": "com.apple.managedconfiguration.passcodechanged",
            },
            "com.apple.mobile.keybagd.lock_status": {
                "Notification": "com.apple.mobile.keybagd.lock_status",
            },
        },
    },
    "EnablePressuredExit": False,
    "EnableTransactions": True,
    "POSIXSpawnType": "Interactive",
    "RunAtLoad": True,
    "StandardOutPath": "/dev/console",
    "StandardErrorPath": "/dev/console",
}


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
    for name, profile, sensor in [('imx615.tab', FRONT, 2), ('lyt808.tab', BACK, 1),
                                  ('imx581.tab', UW, 3), ('ov64b40.tab', TELE, 4)]:
        table = read(name)
        if not table:
            print('WARNING: no ' + name + ' - rear camera unavailable', file=sys.stderr)
            continue
        cameras.append(name)
        expected = descriptor(table, sensor)
        if read(profile) != expected:
            raise ValueError('missing or mismatched camera descriptor: ' + profile)
    print(f'{path}: verified board, WLAN, {len(seeds)} sensor entries and {cameras}')


def verify_wave61_graphics(artifacts):
    """Return the *actual validated bytes* of all three pinned 344-ABI binaries."""
    validated = {}
    for name, expected in WAVE61_GRAPHICS_SHA256.items():
        artifact = artifacts / name
        sidecar = artifacts / (name + '.sha256')
        if not artifact.is_file() or not sidecar.is_file():
            raise ValueError(f"Wave61 graphics set missing artifact or digest: {name}")
        data = artifact.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        fields = sidecar.read_text(encoding='ascii').split()
        if not fields or fields[0].lower() != digest or digest != expected:
            raise ValueError(f"Wave61 graphics pin mismatch: {name}")
        if b'waffle-rwa-draw-384-v1' in data:
            raise ValueError(f"Wave61 graphics ABI mismatch: {name}")
        validated[name] = data
    return validated


def install_input26(root, artifacts, scratch, *, graphics_profile=None):
    media = artifacts / Path(INPUT26_MEDIA_TARGET).name
    audio = artifacts / Path(INPUT26_AUDIO_TARGET).name
    # Earlier workflow artifacts did not include the camera or audio HAL binaries.
    paths = INPUT26_TARGETS
    # Both Metal entry points and AIR must agree on the draw structure.
    tag = b'waffle-rwa-draw-384-v1'
    pair = ('AnnibaleMetal', 'libannibalemetal.dylib')
    air = artifacts / 'libannibaleair.dylib'
    if graphics_profile not in (None, WAVE61_GRAPHICS_PROFILE):
        raise ValueError(f"unknown graphics profile: {graphics_profile}")
    golden = (verify_wave61_graphics(artifacts)
              if graphics_profile == WAVE61_GRAPHICS_PROFILE else {})
    tagged = [tag in (golden[name] if golden else (artifacts / name).read_bytes())
              for name in pair]
    # A legacy Metal-only update inherits AIR from the base APFS. Refuse
    # the reverse mismatch too, especially when rebuilding a Wave 30 root.
    if not golden and not any(tagged) and not air.exists():
        lib = root.children.get('lib')
        inherited = lib.children.get(air.name) if lib is not None else None
        if inherited is not None and tag in Path(inherited.source).read_bytes():
            raise ValueError("incompatible Metal/AIR: legacy driver with draw-384 base")
    if golden:
        paths += ('lib/libannibaleair.dylib',)
    elif any(tagged) or air.exists() or (artifacts / (air.name + '.sha256')).exists():
        if not all(tagged) or not air.is_file() or tag not in air.read_bytes():
            raise ValueError("incompatible Metal/AIR artifacts, require all three draw-384 binaries")
        paths += ('lib/libannibaleair.dylib',)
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
        if node.name in golden:
            data = golden[node.name]  # copy the bytes checked against independent pins
        else:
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

    # Optional standalone Face ID (Pearl) daemon waffle_pearld -> /bin/waffle_pearld
    # (preferred: zero init patch, zero extracted stock binary, standard AVFoundation client)
    # and legacy BKDM plugin libBKDM1.dylib -> /lib/libBKDM1.dylib.
    pearl_installed = False
    bin_dir_pearl = root.children.get('bin')
    pearld_artifact = artifacts / PEARL_DAEMON_ARTIFACT
    if pearld_artifact.exists():
        data = pearld_artifact.read_bytes()
        side = pearld_artifact.with_name(pearld_artifact.name + '.sha256')
        fields = side.read_text(encoding='ascii').split() if side.is_file() else []
        if not data or not fields or hashlib.sha256(data).hexdigest() != fields[0].lower():
            raise ValueError(f"invalid input26 artifact digest: {pearld_artifact}")
        if bin_dir_pearl is None or not stat.S_ISDIR(bin_dir_pearl.mode):
            raise ValueError("base ramdisk is missing /bin")
        staged = scratch / ('input26-' + pearld_artifact.name)
        staged.write_bytes(data)
        bin_dir_pearl.children[pearld_artifact.name] = mkapfs.Node(
            pearld_artifact.name, stat.S_IFREG | 0o755, source=staged)
        pearl_installed = True

    bdm_artifact = artifacts / BKDM_PLUGIN_ARTIFACT
    if bdm_artifact.exists():
        data = bdm_artifact.read_bytes()
        side = bdm_artifact.with_name(bdm_artifact.name + '.sha256')
        fields = side.read_text(encoding='ascii').split() if side.is_file() else []
        if not data or not fields or hashlib.sha256(data).hexdigest() != fields[0].lower():
            raise ValueError(f"invalid input26 artifact digest: {bdm_artifact}")
        if lib_dir is None or not stat.S_ISDIR(lib_dir.mode):
            raise ValueError("base ramdisk is missing /lib")
        staged = scratch / ('input26-' + bdm_artifact.name)
        staged.write_bytes(data)
        lib_dir.children[bdm_artifact.name] = mkapfs.Node(
            bdm_artifact.name, stat.S_IFREG | 0o755, source=staged)
        pearl_installed = True

    # Optional rebuilt init with the /lib/libBKDM1.dylib -> /usr/lib/libBKDM1.dylib
    # graft in its flash_root bundle table and/or persistent /private/var/waffle_auth/ support.
    waffle_auth_init = False
    init_artifact = artifacts / INIT_ARTIFACT
    if init_artifact.exists():
        data = init_artifact.read_bytes()
        side = init_artifact.with_name(init_artifact.name + '.sha256')
        fields = side.read_text(encoding='ascii').split() if side.is_file() else []
        if not data or not fields or hashlib.sha256(data).hexdigest() != fields[0].lower():
            raise ValueError(f"invalid input26 init artifact digest: {init_artifact}")
        sbin_dir = root.children.get('sbin')
        init_node = sbin_dir.children.get('init') if sbin_dir is not None else None
        if init_node is None or not stat.S_ISREG(init_node.mode):
            raise ValueError("base ramdisk is missing /sbin/init")
        staged = scratch / 'input26-init'
        staged.write_bytes(data)
        init_node.source = staged
        waffle_auth_init = (b'--exec-if-present' in data and b'--exec-prefer' in data)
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
    if inject_node is not None:
        retired = ("libannibale-oslog-audio.dylib",)
        lines = inject_text.splitlines()
        kept = [
            ln for ln in lines
            if not any(ln.startswith(f"/annibale/lib/{r} ") or ln == f"/annibale/lib/{r}" for r in retired)
        ]
        if len(kept) != len(lines):
            inject_text = '\n'.join(kept) + ('\n' if kept else '')
            inject_changed = True
        if lib_dir is not None:
            for r in retired:
                lib_dir.children.pop(r, None)
        sb_prefix = "/annibale/lib/libannibale-statusbar.dylib "
        app_prefix = "/annibale/lib/libannibale-app.dylib "
        sb_lines = inject_text.splitlines()
        sb_updated = []
        for ln in sb_lines:
            if ln.startswith(sb_prefix):
                tokens = ln.split()
                missing = [p for p in STATUSBAR_EXTRA_PROCS if p not in tokens[1:]]
                if missing:
                    ln = ln + " " + " ".join(missing)
                    inject_changed = True
            elif ln.startswith(app_prefix):
                tokens = ln.split()
                missing = [p for p in APP_EXTRA_PROCS if p not in tokens[1:]]
                if missing:
                    ln = ln + " " + " ".join(missing)
                    inject_changed = True
            sb_updated.append(ln)
        if inject_changed:
            inject_text = '\n'.join(sb_updated) + ('\n' if sb_updated else '')
    if inject_changed and inject_node is not None:
        if len(inject_text.encode('utf-8')) >= 4095:
            raise ValueError(f"inject.conf exceeds kernel 4096-byte buffer ({len(inject_text.encode('utf-8'))} B)")
        staged_inj = scratch / 'inject.conf'
        staged_inj.write_text(inject_text, encoding='utf-8', newline='\n')
        inject_node.source = staged_inj

    bin_dir = root.children.get('bin')
    installed_bins = set()
    if bin_dir is not None:
        for bname in INPUT26_OPTIONAL_BINS:
            artifact = artifacts / bname
            if not artifact.exists():
                continue
            data = artifact.read_bytes()
            fields = artifact.with_name(bname + '.sha256').read_text(encoding='ascii').split()
            if not data or not fields or hashlib.sha256(data).hexdigest() != fields[0].lower():
                raise ValueError(f"invalid input26 artifact digest: {artifact}")
            staged = scratch / ('input26-' + bname)
            staged.write_bytes(data)
            bin_dir.children[bname] = mkapfs.Node(bname, stat.S_IFREG | 0o755, source=staged)
            installed_bins.add(bname)

    # Optional iOS -> ColorOS one-tap dual-boot switcher bundle staged at /annibale/apps/SwitchToColorOS.app
    switch_bin = artifacts / 'SwitchToColorOS'
    if switch_bin.exists():
        switch_files = (
            ('SwitchToColorOS', 'SwitchToColorOS', 0o755),
            ('SwitchToColorOS-Info.plist', 'Info.plist', 0o644),
            ('SwitchToColorOS-AppIcon60x60@2x.png', 'AppIcon60x60@2x.png', 0o644),
            ('SwitchToColorOS-AppIcon60x60@3x.png', 'AppIcon60x60@3x.png', 0o644),
        )
        apps_dir = root.children.get('apps')
        if apps_dir is None:
            apps_dir = mkapfs.Node('apps', stat.S_IFDIR | 0o755)
            root.children['apps'] = apps_dir
        app_dir = mkapfs.Node('SwitchToColorOS.app', stat.S_IFDIR | 0o755)
        for src_name, dst_name, mode in switch_files:
            art = artifacts / src_name
            if not art.exists():
                continue
            data = art.read_bytes()
            fields = art.with_name(src_name + '.sha256').read_text(encoding='ascii').split()
            if not data or not fields or hashlib.sha256(data).hexdigest() != fields[0].lower():
                raise ValueError(f"invalid input26 artifact digest: {art}")
            staged = scratch / ('input26-' + src_name)
            staged.write_bytes(data)
            app_dir.children[dst_name] = mkapfs.Node(dst_name, stat.S_IFREG | mode, source=staged)
        apps_dir.children['SwitchToColorOS.app'] = app_dir

    # Prune lockdownd + dangling powerlogHelperd/PerfPowerServicesExtended (NEVER add PerfPowerServices),
    # set Jetsam limits on sync/push daemons, and register waffle_anisetted LaunchDaemon when staged.
    ld_dir = root.children.get('LaunchDaemons')
    if ld_dir is not None and stat.S_ISDIR(ld_dir.mode):
        for k in PRUNE_LAUNCH_DAEMONS:
            ld_dir.children.pop(Path(k).name, None)
        if pearl_installed:
            plist_name = Path(PEARL_LAUNCH_DAEMON_KEY).name
            staged_plist = scratch / ('input26-' + plist_name)
            staged_plist.write_bytes(plistlib.dumps(PEARL_LAUNCH_DAEMON, fmt=plistlib.FMT_BINARY))
            ld_dir.children[plist_name] = mkapfs.Node(
                plist_name, stat.S_IFREG | 0o644, source=staged_plist)

    xpc_dir = root.children.get('xpc')
    lp_node = xpc_dir.children.get('launchd.plist') if xpc_dir else None
    if lp_node is not None:
        pl = plistlib.loads(Path(lp_node.source).read_bytes())
        ld = pl.get('LaunchDaemons')
        if isinstance(ld, dict):
            lp_changed = False
            for k in PRUNE_LAUNCH_DAEMONS:
                if ld.pop(k, None) is not None:
                    lp_changed = True
            for daemon_key, limits in JETSAM_DAEMON_LIMITS.items():
                entry = ld.get(daemon_key)
                if isinstance(entry, dict):
                    jp = entry.get('JetsamProperties')
                    if not isinstance(jp, dict):
                        jp = {}
                        entry['JetsamProperties'] = jp
                    for lk, lv in limits.items():
                        if jp.get(lk) != lv:
                            jp[lk] = lv
                            lp_changed = True
            if 'waffle_anisetted' in installed_bins:
                target_ani = WAFFLE_AUTH_ANISETTED_DAEMON if waffle_auth_init else ANISETTED_LAUNCH_DAEMON
                if ld.get(ANISETTED_LAUNCH_DAEMON_KEY) != target_ani:
                    ld[ANISETTED_LAUNCH_DAEMON_KEY] = dict(target_ani)
                    lp_changed = True
            elif waffle_auth_init and ANISETTED_LAUNCH_DAEMON_KEY in ld:
                if ld.get(ANISETTED_LAUNCH_DAEMON_KEY) != WAFFLE_AUTH_ANISETTED_DAEMON:
                    ld[ANISETTED_LAUNCH_DAEMON_KEY] = dict(WAFFLE_AUTH_ANISETTED_DAEMON)
                    lp_changed = True
            if 'waffle_nacd' in installed_bins:
                if ld.get(NACD_LAUNCH_DAEMON_KEY) != NACD_LAUNCH_DAEMON:
                    ld[NACD_LAUNCH_DAEMON_KEY] = dict(NACD_LAUNCH_DAEMON)
                    lp_changed = True
            elif waffle_auth_init:
                if ld.get(NACD_LAUNCH_DAEMON_KEY) != WAFFLE_AUTH_NACD_DAEMON:
                    ld[NACD_LAUNCH_DAEMON_KEY] = dict(WAFFLE_AUTH_NACD_DAEMON)
                    lp_changed = True
            if 'waffle_fairplayd' in installed_bins:
                if ld.get(FAIRPLAYD_LAUNCH_DAEMON_KEY) != FAIRPLAYD_LAUNCH_DAEMON:
                    ld[FAIRPLAYD_LAUNCH_DAEMON_KEY] = dict(FAIRPLAYD_LAUNCH_DAEMON)
                    lp_changed = True
            elif waffle_auth_init:
                if ld.get(FAIRPLAYD_LAUNCH_DAEMON_KEY) != WAFFLE_AUTH_FAIRPLAYD_DAEMON:
                    ld[FAIRPLAYD_LAUNCH_DAEMON_KEY] = dict(WAFFLE_AUTH_FAIRPLAYD_DAEMON)
                    lp_changed = True
            if 'waffle_faced' in installed_bins:
                if ld.get(FACED_LAUNCH_DAEMON_KEY) != FACED_LAUNCH_DAEMON:
                    ld[FACED_LAUNCH_DAEMON_KEY] = dict(FACED_LAUNCH_DAEMON)
                    lp_changed = True
            if 'waffle_jpegd' in installed_bins:
                if ld.get(JPEGD_LAUNCH_DAEMON_KEY) != JPEGD_LAUNCH_DAEMON:
                    ld[JPEGD_LAUNCH_DAEMON_KEY] = dict(JPEGD_LAUNCH_DAEMON)
                    lp_changed = True
            if pearl_installed:
                if ld.get(PEARL_LAUNCH_DAEMON_KEY) != PEARL_LAUNCH_DAEMON:
                    ld[PEARL_LAUNCH_DAEMON_KEY] = dict(PEARL_LAUNCH_DAEMON)
                    lp_changed = True
            if KEYBAGD_LAUNCH_DAEMON_KEY not in ld:
                ld[KEYBAGD_LAUNCH_DAEMON_KEY] = dict(KEYBAGD_LAUNCH_DAEMON)
                lp_changed = True
            if lp_changed:
                staged_lp = scratch / 'launchd.plist'
                staged_lp.write_bytes(plistlib.dumps(pl, fmt=plistlib.FMT_BINARY))
                lp_node.source = staged_lp


def rebuild(base, firmware, output, *, apfs_tools=None, input26_artifacts=None,
            graphics_profile=None):
    if graphics_profile is not None and input26_artifacts is None:
        raise ValueError("a graphics profile requires input26 artifacts")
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
            # Strip foreign K90 base-ramdisk camera ISP blobs BEFORE applying the Waffle firmware
            # overlay so genuine OnePlus 12 .isp files provided by the overlay are preserved.
            fw.pop('camera-ovx8000.isp', None)
            fw.pop('camera-ov20b40.isp', None)
            fw.pop('camera-ov20b.isp', None)
            fw.update(overlay.children)
        if input26_artifacts is not None:
            install_input26(root, input26_artifacts, Path(tmp), graphics_profile=graphics_profile)
        # When waffle_anisetted (~720 KB) is staged, prune unused K90 standalone micro-tests and
        # unreferenced legacy dylibs so kernel + ramdisk keeps comfortable headroom under RESIDENT_SAFE_MAX (0x4fc0000).
        # NEVER prune /bin/hello_dyn (init vm_shared_region pre-init), /bin/bluetool (com.apple.BlueTool),
        # /bin/bbfw_extract (init baseband_images), /bin/trollstorehelper (com.annibale.trollstore + rc.jobs),
        # /bin/child, /share/pattern.bin (init_selftest=1), or media/audio/haptic tests (record_test,
        # video_encode_test, video_decode_test, video_player_test, sound_test, haptic_test).
        bin_dir = root.children.get('bin')
        if bin_dir is not None and stat.S_ISDIR(bin_dir.mode) and 'waffle_anisetted' in bin_dir.children:
            for unused_bin in (
                'triangle_app', 'metal_reflection_test', 'metal_dev', 'metal_stubdev',
                'drawable_test', 'fhw_test', 'ubo_test', 'apfs_mmap_test', 'annsig',
                'metal_caps', 'framewatch', 'attn_test', 'surf_test', 'cow_test',
                'font_test', 'cg_test', 'shm_test', 'snap_test', 'metal_props', 'cpu_test',
                'metal_drv_test', 'video_combined_test', 'wifipw_test', 'svcprobe',
                'camera_test', 'net_test', 'metal_test', 'a80211_test', 'store_test',
                'battery_test', 'camera_avtest', 'svc_test', 'keychain_test',
                'torch_test', 'dpw_test', 'mg_test',
            ):
                bin_dir.children.pop(unused_bin, None)
            lib_dir = root.children.get('lib')
            if lib_dir is not None and stat.S_ISDIR(lib_dir.mode):
                for unused_lib in (
                    'libannibale-store.dylib',
                    'libannibale-fairplay.dylib',
                    'libannibale-tweaks.dylib',
                ):
                    lib_dir.children.pop(unused_lib, None)
        # Drop foreign K90 board and GPU tuning blobs when Waffle replacements exist.
        if all(n in fw for n in ('bdwlan.b0c', 'gen70900_sqe.fw', 'gen70900_aqe.fw', 'gmu_gen70900.bin')):
            for old in ('bdwlan.e0c', 'gen80000_aqe.fw', 'gen80000_sqe.fw', 'gen80000_gmu.bin'):
                fw.pop(old, None)
        for tab, profile, sensor in [('imx615.tab', FRONT, 2), ('lyt808.tab', BACK, 1),
                                     ('imx581.tab', UW, 3), ('ov64b40.tab', TELE, 4)]:
            if tab in fw:
                if not stat.S_ISREG(fw[tab].mode):
                    raise ValueError(f"expected regular camera table: {tab}")
                src = Path(tmp) / profile
                src.write_bytes(descriptor(Path(fw[tab].source).read_bytes(), sensor))
                fw[profile] = mkapfs.Node(profile, stat.S_IFREG | 0o644, source=src)
        vol = mkapfs.Volume(0, v.volname, root, True, v.last_mod_time, spool, ['fw'])
        vol.role = v.role
        container = mkapfs.Container([vol], 64, output.name)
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
    parser.add_argument('--graphics-profile', choices=(WAVE61_GRAPHICS_PROFILE,),
                        help='Require the exact three validated Wave61 Metal/AIR artifacts')
    args = parser.parse_args()
    if args.graphics_profile and args.input26_artifacts is None:
        parser.error('--graphics-profile requires --input26-artifacts')
    if args.firmware is None and args.input26_artifacts is None:
        inspect_root(args.root, apfs_tools=args.apfs_tools)
    elif args.input26_artifacts is not None and args.output is None and args.firmware is not None:
        # With no firmware overlay, the second positional argument is the new ramdisk.
        rebuild(args.root, None, args.firmware, apfs_tools=args.apfs_tools,
                input26_artifacts=args.input26_artifacts,
                graphics_profile=args.graphics_profile)
    elif args.output is None:
        parser.error('a firmware directory and output path are both required for a rebuild')
    else:
        rebuild(args.root, args.firmware, args.output, apfs_tools=args.apfs_tools,
                input26_artifacts=args.input26_artifacts,
                graphics_profile=args.graphics_profile)


if __name__ == '__main__':
    main()
