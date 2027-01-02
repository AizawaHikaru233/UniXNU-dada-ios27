#!/usr/bin/env python3
"""Build libDadaAudio.a (DadaAudio.cpp + Sm8750Gpr.c) for Xiaomi 15 iOS 27."""
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(os.getcwd())
DEVICE = Path(__file__).resolve().parents[1]
SRC_DIR = DEVICE / 'drivers/DadaAudio'
OUT_DIR = ROOT / 'build/dada-audio'
IOA2_INC = ROOT / 'drivers/NativeIOA2Audio/include'
CPP_RECIPE = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
C_RECIPE = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/arm_init.o.json'


def run(cmd, cwd):
    r = subprocess.run([str(x) for x in cmd], cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        raise SystemExit(f'Failed ({r.returncode}): {" ".join(str(x) for x in cmd)}\n{r.stdout[-3000:]}')


def rewrite(recipe_path: Path, src: Path, obj: Path, extra):
    rec = json.loads(recipe_path.read_text().strip().rstrip(','))
    args = rec['arguments']
    out = []
    i = 0
    while i < len(args):
        v = args[i]
        if v == rec['file']:
            out.append(str(src))
        elif v == '-o':
            out.extend(['-o', str(obj)])
            i += 1
        elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not v.startswith('-W'):
            out.append(v)
        i += 1
    out.extend(extra)
    return out, rec['directory']


def main():
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    inc = ['-I', str(SRC_DIR), '-I', str(IOA2_INC), '-I', str(ROOT / '.cache/xnu-work/osfmk')]

    gpr_obj = OUT_DIR / 'Sm8750Gpr.o'
    cmd, cwd = rewrite(C_RECIPE, SRC_DIR / 'Sm8750Gpr.c', gpr_obj, ['-Os', '-mgeneral-regs-only', *inc])
    run(cmd, cwd)

    audio_obj = OUT_DIR / 'DadaAudio.o'
    cmd, cwd = rewrite(
        CPP_RECIPE, SRC_DIR / 'DadaAudio.cpp', audio_obj,
        ['-Os', '-mgeneral-regs-only', '-Wall', '-Wextra', '-Werror',
         '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list', *inc],
    )
    run(cmd, cwd)

    archive = OUT_DIR / 'libDadaAudio.a'
    if archive.exists():
        archive.unlink()
    ar = os.environ.get('UNIXNU_KERNEL_TOOLS')
    ar_bin = str(Path(ar) / 'ar') if ar else 'ar'
    run([ar_bin, 'rcs', str(archive), str(gpr_obj), str(audio_obj)], ROOT)
    print(f'DadaAudio: built {archive}')


if __name__ == '__main__':
    main()
