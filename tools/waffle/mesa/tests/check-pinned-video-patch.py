#!/usr/bin/env python3
"""Apply only upstream video compatibility patch to exact pinned AIR files in a temp tree."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile
import os
import sys

HERE=Path(__file__).resolve().parent
PIN="244fa89a4d30276fde0fdf285762d20eb5b4b221"
FILES=("air_cfg.inc","air_instruction.inc","air_metal_reflect_vertex.inc","air_ptr_phi.inc","air_to_nir.c")
def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("pinned_checkout",type=Path)
    a=p.parse_args()
    git=["git","-C",str(a.pinned_checkout)]
    if subprocess.check_output(git+["rev-parse",PIN],text=True).strip()!=PIN:
        raise SystemExit("exact pinned source unavailable")
    with tempfile.TemporaryDirectory(prefix="wave32-air-video-pinned-") as name:
        dest=Path(name)/"src/compiler/air";dest.mkdir(parents=True)
        for f in FILES:
            (dest/f).write_bytes(subprocess.check_output(git+["show",PIN+":tools/mesa/air/"+f]))
        patch=(HERE.parent/"video-compat.patch").read_bytes()
        subprocess.run(["patch","-N","--batch","--fuzz=0","-d",name,"-p1","--dry-run"],input=patch,check=True)
        subprocess.run(["patch","-N","--batch","--fuzz=0","-d",name,"-p1"],input=patch,check=True)
        for test in ("test-air-metal-primitive.py","test-air-sampler-phi.py"):
            subprocess.run([sys.executable,str(HERE/test)],check=True,env={**os.environ,"ANNIBALE_AIR_DIR":str(dest)})
        print("PASS: exact pinned AIR source, localized upstream video fixes, both host fixtures")
if __name__=="__main__":
    main()
