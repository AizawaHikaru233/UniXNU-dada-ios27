#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build build/dada-video/libDadaVideo.a (SM8750 Iris VPU 3.5 + VideoToolbox paravirt) for Xiaomi 15 iOS 27."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path.cwd().resolve()
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1]).resolve()
sys.path.insert(0, str(ROOT / 'scripts'))

from kernel_target import ARCH, IOS_VERSION

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24A446':
    raise SystemExit(f'dada video builder supports arm64e iOS 27 (24A446), got {ARCH} {IOS_VERSION} {BUILD}')

OUT = ROOT / 'build/dada-video'
OUT.mkdir(parents=True, exist_ok=True)
OBJ = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
VID = DEVICE / 'drivers/DadaVideo'
COMMON = VID / 'common'

LLVM = Path('/usr/local/opt/llvm/bin')
OBJCOPY = shutil.which('llvm-objcopy') or str(LLVM / 'llvm-objcopy')

C_SRCS = []

CPP_SRCS = [
    VID / 'Sm8750Video.cpp',
    VID / 'vt/Sm8750VideoVTHost.cpp',
    VID / 'vt/Sm8750VideoVTEncHost.cpp',
    VID / 'vt/Sm8750VideoVTParavirt.cpp',
    VID / 'DadaVideoGlue.cpp',
]

LATE_INIT_STEMS = {
    'Sm8750Video': '__GLOBAL__sub_I_Sm8750Video.cpp',
    'Sm8750VideoVTParavirt': '__GLOBAL__sub_I_Sm8750VideoVTParavirt.cpp',
}

EXTRA_INCLUDES = [
    f'-I{VID}',
    f'-I{VID / "vt"}',
    f'-I{COMMON}',
]


def strip_flags(rec):
    args = rec['arguments']
    src_file = rec.get('file', '')
    out = []
    skip = False
    for a in args:
        if skip:
            skip = False
            continue
        if a in ('-c', '-o', '-MF', '-MT', '-MQ', '-MJ'):
            skip = True
            continue
        if a in ('-MD', '-MMD', '-MP', '-Werror', '-O2') or a.startswith('-Werror='):
            continue
        if a == src_file or a.endswith('.c') or a.endswith('.cpp'):
            continue
        out.append(a)
    return out


def run(cmd, cwd=None):
    subprocess.run([str(c) for c in cmd], cwd=cwd, check=True)


def load_cdb(path: Path):
    return json.loads(path.read_text().strip().rstrip(','))

c_db = load_cdb(OBJ / 'osfmk/DEVELOPMENT/arm_init.o.json')
cpp_db = load_cdb(OBJ / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')

c_flags = strip_flags(c_db) + EXTRA_INCLUDES + [
    '-Wno-unused-function', '-Wno-unused-variable', '-Wno-sign-compare',
    '-Wno-missing-prototypes', '-Wno-missing-field-initializers',
]
cpp_flags = strip_flags(cpp_db) + ['-Os'] + EXTRA_INCLUDES + [
    '-Wno-unused-function', '-Wno-unused-variable', '-Wno-sign-compare',
    '-Wno-missing-field-initializers', '-Wno-shadow', '-Wno-conversion',
    '-Wno-sign-conversion', '-Wno-old-style-cast', '-Wno-suggest-override',
    '-Wno-zero-as-null-pointer-constant', '-Wno-switch-enum',
]

objs = []
for src in C_SRCS:
    o = OUT / f'{src.stem}.o'
    run(c_flags + ['-c', src, '-o', o], cwd=c_db['directory'])
    objs.append(o)

for src in CPP_SRCS:
    o = OUT / f'{src.stem}.o'
    run(cpp_flags + ['-c', src, '-o', o], cwd=cpp_db['directory'])
    if src.stem in LATE_INIT_STEMS:
        late = OUT / f'{src.stem}.late.o'
        run([OBJCOPY, '--remove-section=__DATA,__mod_init_func',
             f'--globalize-symbol={LATE_INIT_STEMS[src.stem]}', o, late])
        objs.append(late)
    else:
        objs.append(o)

archive = OUT / 'libDadaVideo.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, *objs])
print(f'Built {archive} ({len(objs)} objects)')
