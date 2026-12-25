#!/usr/bin/env python3
"""Offline source/feature proof for the single-variable Wave40 cache diagnostic.

The Meson mini-project extracts the actual option declarations and macro
configuration block from the SHA-pinned Mesa 26.2.5 archive, and compiles
actual disabled disk-cache stubs. It is NOT a complete Mesa or device build.
No network, application data, phone, or hardware action.
"""
import argparse
import hashlib
import json
import re
import shlex
import subprocess
import tarfile
import tempfile
from pathlib import Path

TAR_SHA256 = "794b3d1729075dae7ebd47c7283b7ca0cdb5dec668f7f11cc0a5d82f6138a0a5"
BASE_BUILD_SHA256 = "0f218614fa9a49d59109cc5077056a7084000eabc115467d66c9bee2cf87ce80"
NIR_BLOB = "3488370c1651b2b42fd70404f83e7770f89a5275"
RECIPE_BLOB = "5b272b3451577314ed9d4a80ea8e5ed015394434"
R27_AIR_SHA256 = "4f518e4ab6fc3d9ebe81cab665f45d73a8318d5052bc65f2428c8d6b532b0c18"
W33_AIR_SHA256 = "b434992ee61444cb9c5563f86909ed3e2a0340d47d4372986312f17cb29ed679"

def require(test, msg):
    if not test:
        raise RuntimeError(msg)

def sha(b):
    return hashlib.sha256(b).hexdigest()

def exact_blob(b, git_hash):
    require(hashlib.sha1(b"blob " + str(len(b)).encode() + b"\x00" + b).hexdigest() == git_hash,
            "input is not exact upstream Git blob")

def function(text, name):
    m = re.search(r"^static inline [^\n]+\n" + name + r"\([^{}]+\)\n\{[^{}]+\}", text, re.M)
    require(m is not None, "disabled stub not found: " + name)
    return m.group()

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--mesa-tar",type=Path,required=True)
    p.add_argument("--meson",type=Path,required=True)
    p.add_argument("--pinned-nircache",type=Path,required=True)
    p.add_argument("--pinned-old-recipe",type=Path,required=True)
    p.add_argument("--r27-air",type=Path,required=True)
    p.add_argument("--w33-air",type=Path,required=True)
    a=p.parse_args()

    build=(Path(__file__).resolve().parent.parent/"build-air.sh").read_bytes()
    disabled=b"-Dshader-cache=disabled"; enabled=b"-Dshader-cache=enabled"
    require(build.count(disabled)==1 and enabled not in build and
            sha(build.replace(disabled,enabled))==BASE_BUILD_SHA256,"not exact one-option delta from W33")
    require(b"--buildtype=plain -Doptimization=2 -Db_ndebug=true" in build,"O2 changed")
    require(b"-arch', 'arm64e'" in build and b"-miphoneos-version-min=26.0" in build and
            b"sizeof(struct rwa_draw) == 344" in build,"SDK target/ABI changed")
    nir=a.pinned_nircache.read_bytes(); exact_blob(nir,NIR_BLOB)
    require(b"ENABLE_SHADER_CACHE" not in nir and b"disk_cache_create" not in nir and
            all(s in nir for s in (b"RWA_NIR_CACHE",b"RWA_NIR_CACHE_DIR",b"LC_UUID")),
            "RWA NIR cache source not independent")
    old_recipe=a.pinned_old_recipe.read_bytes(); exact_blob(old_recipe,RECIPE_BLOB)
    require(disabled in old_recipe and b"iPhoneOS16.5.sdk" in old_recipe,
            "old upstream recipe is not the verified legacy feature profile")
    old=a.r27_air.read_bytes(); new=a.w33_air.read_bytes()
    require(sha(old)==R27_AIR_SHA256 and sha(new)==W33_AIR_SHA256,"unexpected old/new AIR binary")
    markers=(b"MESA_DISK_CACHE_DATABASE",b"MESA_DISK_CACHE_SINGLE_FILE",
             b"MESA_SHADER_CACHE_MAX_SIZE",b"MESA_SHADER_CACHE_DISABLE")
    require(all(m+b"\x00" in new and m+b"\x00" not in old for m in markers),
            "actual R27/W33 feature evidence differs")
    require(all(b"RWA_NIR_CACHE"+b"\x00" in f and b"RWA_NIR_CACHE_DIR"+b"\x00" in f for f in (old,new)),
            "historical actual libraries do not both have the AIR NIR-cache strings")

    require(sha(a.mesa_tar.read_bytes())==TAR_SHA256,"unverified Mesa archive")
    with tarfile.open(a.mesa_tar) as t:
        get=lambda f: t.extractfile("mesa-26.2.5/"+f).read().decode()
        options=get("meson.options")
        meson=get("meson.build")
        disk=get("src/util/disk_cache.h")
    opt_text=[]
    for name in ("shader-cache","shader-cache-default","shader-cache-max-size"):
        pattern=r"^option\(\n\s*'"+name+r"',\n.*?^\)"
        hits=re.findall(pattern,options,re.M|re.S)
        require(len(hits)==1,"expected exact Mesa option block "+name)
        opt_text.append(hits[0])
    start=meson.index("with_shader_cache = get_option('shader-cache')")
    end=meson.index("\nendif\n",start)+len("\nendif\n")
    feature=meson[start:end]
    require("-DENABLE_SHADER_CACHE" in feature and ".allowed()" in feature,"feature block mismatch")
    stub=disk.split("#else\n",1)[1].split("#endif /* ENABLE_SHADER_CACHE */",1)[0]
    functions="\n\n".join(function(stub,n) for n in ("disk_cache_create","disk_cache_get","disk_cache_has_key"))
    c=r"""
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
struct disk_cache;
typedef uint8_t cache_key[20];
#ifndef ENABLE_SHADER_CACHE
__FUNCTIONS__
#endif
int main(void) {
#ifdef ENABLE_SHADER_CACHE
   puts("enabled: ENABLE_SHADER_CACHE present");
#else
   cache_key key={0};
   size_t sz=99;
   if(disk_cache_create("fixture","fixture",0)!=NULL ||
      disk_cache_get(NULL,key,&sz)!=NULL || disk_cache_has_key(NULL,key)) return 1;
   puts("disabled: exact Mesa create/get/has_key stubs bypass on-disk cache");
#endif
   return 0;
}
""".replace("__FUNCTIONS__",functions)
    with tempfile.TemporaryDirectory(prefix="wave40-mesa-profile-") as td:
        src=Path(td)/"src"; src.mkdir()
        (src/"meson.options").write_text("\n\n".join(opt_text)+"\n")
        (src/"meson.build").write_text("project('shader-cache-profile','c')\npre_args=[]\n"+
            feature+"\nadd_project_arguments(pre_args, language:'c')\nexecutable('profile_probe','probe.c')\n")
        (src/"probe.c").write_text(c)
        for mode in ("enabled","disabled"):
            bdir=Path(td)/mode
            subprocess.run([str(a.meson),"setup",str(bdir),str(src),"--buildtype=plain",
                            "-Doptimization=2","-Db_ndebug=true","-Dshader-cache="+mode],
                           check=True,stdout=subprocess.DEVNULL)
            intro=json.loads(subprocess.check_output([str(a.meson),"introspect","--buildoptions",str(bdir)]))
            values={x["name"]:x["value"] for x in intro}
            require([values[x] for x in ("shader-cache","buildtype","optimization","b_ndebug")]==[mode,"plain","2","true"],
                    "Meson profile differs: "+mode)
            commands=json.loads((bdir/"compile_commands.json").read_text())
            require(len(commands)==1,"unexpected probe compile commands")
            args=shlex.split(commands[0]["command"])
            require(("-DENABLE_SHADER_CACHE" in args)==(mode=="enabled") and
                    "-O2" in args and "-DNDEBUG" in args and "-O3" not in args,
                    "actual compiler flags mismatch")
            subprocess.run([str(a.meson),"compile","-C",str(bdir)],check=True,stdout=subprocess.DEVNULL)
            out=subprocess.check_output([str(bdir/"profile_probe")],text=True).strip()
            print(mode,":",out)
    print("PASS exact one-option source delta / R27-W33 binary feature evidence / independent AIR NIR cache / Mesa host feature and stubs (not device)")

if __name__=="__main__":
    main()
