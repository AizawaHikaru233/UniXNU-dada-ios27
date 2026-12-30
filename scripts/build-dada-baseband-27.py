#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build build/dada-baseband/libDadaBaseband.a for Xiaomi 15 (dada, SM8750) on V57AP iOS 27 (24A446).

Compiles UniXNU/drivers/QcomSdx70Baseband parameterized with verified SM8750 (dada)
hardware addresses from drivers/DadaBaseband/DadaBasebandMap.h plus
DadaBasebandStorage.cpp and DadaBasebandBoard.cpp using the exact XNU kernel
compile flags from IOPlatformExpert.cpo.json / arm_init.o.json.
"""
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
    raise SystemExit(f'dada baseband builder supports arm64e iOS 27 (24A446), got {ARCH} {IOS_VERSION} {BUILD}')

OUT = ROOT / 'build/dada-baseband'
OUT.mkdir(parents=True, exist_ok=True)
OBJ = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
SDX = ROOT / 'drivers/QcomSdx70Baseband'
if not SDX.is_dir():
    SDX = DEVICE.parent / 'UniXNU/drivers/QcomSdx70Baseband'
DADA_BB = DEVICE / 'drivers/DadaBaseband'
PKG = DEVICE / 'package'

SM8750_DEFINES = [
    '-DCBS_CHIP_ID=0x001F30E1u',
    '-DFUXI_MODEM_DSM_BASE=0x84A00000ull',
    '-DFUXI_MODEM_DSM_SIZE=0x04900000ull',
    '-DFUXI_MODEM_DSM2_BASE=0x89300000ull',
    '-DFUXI_MODEM_DSM2_SIZE=0x00A80000ull',
    '-DFUXI_MODEM_LOW_META_BASE=0xD0000000ull',
    '-DFUXI_MODEM_LOW_META_SPAN=0x00007000ull',
    '-DFUXI_MODEM_LOW_META_DTB_OFFSET=0x0000ull',
    '-DFUXI_MODEM_LOW_META_DTB_SPAN=0x2000ull',
    '-DFUXI_MODEM_LOW_META_IMAGE_OFFSET=0x2000ull',
    '-DFUXI_MODEM_LOW_META_IMAGE_SPAN=0x3000ull',
    '-DFUXI_MODEM_LOW_META_IPA_OFFSET=0x5000ull',
    '-DFUXI_MODEM_LOW_META_IPA_SPAN=0x2000ull',
    '-DQCOM_SDX70_RSC_DRV2_BASE=0x16520000ull',
    '-DQCOM_SDX70_IPCC_APPS_BASE=0x00406000ull',
    '-DQCOM_SDX70_MPSS_IMAGE_BASE=0x8BA00000ull',
    '-DQCOM_SDX70_MPSS_IMAGE_SIZE=0x0F600000ull',
    '-DQCOM_IPA_V55_IMEM_ADDR=0x14683000u',
    '-DQCOM_IPA_V55_SMEM_SIZE=0x0000D800u',
    '-DQCOM_IPA_V55_SPI_IPA=655u',
    # Namespace the 3 ArmSmmu4K helpers already exported by libAdreno830.a
    '-DArmSmmu4KEncodeContext=Sdx70ArmSmmu4KEncodeContext',
    '-DArmSmmu4KSyncContextTlb=Sdx70ArmSmmu4KSyncContextTlb',
    '-DArmSmmu4KSyncContextTlbPages=Sdx70ArmSmmu4KSyncContextTlbPages',
]

# QcomRpmh.c is omitted because libDadaUsb.a already links package/QcomRpmh.c.
C_SRCS = [
    SDX / 'ipa/QcomIpaSmmu.c',
    SDX / 'ipa/ArmSmmu4K.c',
    SDX / 'ipa/ArmSmmu4KContext.c',
    SDX / 'ipa/ArmSmmu4KProgram.c',
    SDX / 'ipa/ArmSmmu4KAudit.c',
    SDX / 'ipa/ArmSmmu4KMmio.c',
    SDX / 'ipa/ArmSmmu4KTableMemory.c',
    SDX / 'transport/QcomGlink.c',
    SDX / 'transport/QcomMdt.c',
    SDX / 'transport/QcomQmp.c',
    SDX / 'transport/QcomQrtr.c',
    SDX / 'transport/QcomRmtfs.c',
    SDX / 'transport/QcomSmem.c',
    SDX / 'transport/QcomSmp2p.c',
    SDX / 'transport/QcomTftp.c',
]

CPP_SRCS = [
    SDX / 'transport/QcomSdx70Mpss.cpp',
    SDX / 'commcenter/coachz_baseband.cpp',
    DADA_BB / 'DadaBasebandStorage.cpp',
    DADA_BB / 'DadaBasebandBoard.cpp',
    DADA_BB / 'DadaQtee.cpp',
    DADA_BB / 'DadaQteels.cpp',
    DADA_BB / 'DadaAdspCharger.cpp',
]

EXTRA_INCLUDES = [
    f'-I{SDX / "include"}',
    f'-I{SDX / "ipa"}',
    f'-I{SDX / "transport"}',
    f'-I{SDX / "ims"}',
    f'-I{SDX / "commcenter"}',
    f'-I{DADA_BB}',
    f'-I{PKG}',
    f'-I{DEVICE / "drivers/TurnipAdreno830/adreno830/platform/sm8750"}',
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
        if a in ('-MD', '-MMD', '-MP', '-Werror') or a.startswith('-Werror='):
            continue
        if a == src_file or a.endswith('.c') or a.endswith('.cpp'):
            continue
        out.append(a)
    return out


def main():
    cxx_rec = json.loads((OBJ / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    c_rec = json.loads((OBJ / 'osfmk/DEVELOPMENT/arm_init.o.json').read_text().strip().rstrip(','))
    cxx_base = strip_flags(cxx_rec)
    c_base = strip_flags(c_rec)

    which_objcopy = shutil.which('llvm-objcopy')
    llvm_objcopy = Path(which_objcopy) if which_objcopy else Path(
        subprocess.check_output(['brew', '--prefix', 'llvm'], text=True).strip()
    ) / 'bin/llvm-objcopy'

    objs = []
    for src in C_SRCS:
        obj = OUT / f'{src.stem}.o'
        cmd = [*c_base, *SM8750_DEFINES, *EXTRA_INCLUDES, '-Wno-unused-function', '-Wno-unused-parameter',
               '-c', str(src), '-o', str(obj)]
        subprocess.run(cmd, cwd=c_rec['directory'], check=True)
        objs.append(obj)

    for src in CPP_SRCS:
        obj = OUT / f'{src.stem}.o'
        cmd = [*cxx_base, *SM8750_DEFINES, *EXTRA_INCLUDES, '-Wno-unused-function', '-Wno-unused-parameter',
               '-Wno-sign-compare', '-c', str(src), '-o', str(obj)]
        subprocess.run(cmd, cwd=cxx_rec['directory'], check=True)
        if src.name == 'coachz_baseband.cpp':
            subprocess.run([
                str(llvm_objcopy),
                '--remove-section=__DATA,__mod_init_func',
                '--globalize-symbol=__GLOBAL__sub_I_coachz_baseband.cpp',
                str(obj),
            ], check=True)
        objs.append(obj)

    archive = OUT / 'libDadaBaseband.a'
    if archive.exists():
        archive.unlink()
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *[str(o) for o in objs]], check=True)
    print(f'Built {archive} ({archive.stat().st_size} bytes, {len(objs)} objects)')


if __name__ == '__main__':
    main()
