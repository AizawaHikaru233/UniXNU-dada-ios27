#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build build/dada-baseband/libDadaBaseband.a for Xiaomi 15 (dada, SM8750) on V57AP iOS 27 (24A446).

Compiles UniXNU/drivers/QcomSdx70Baseband parameterized with verified SM8750 (dada)
hardware addresses from drivers/DadaBaseband/DadaBasebandMap.h plus
DadaBasebandStorage.cpp and DadaBasebandBoard.cpp.
"""
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path.cwd().resolve()
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1]).resolve()
sys.path.insert(0, str(ROOT / 'scripts'))

from kernel_target import ARCH, IOS_VERSION, TRIPLE

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24A446':
    raise SystemExit(f'dada baseband builder supports arm64e iOS 27 (24A446), got {ARCH} {IOS_VERSION} {BUILD}')

OUT = ROOT / 'build/dada-baseband'
OUT.mkdir(parents=True, exist_ok=True)
SDX = ROOT / 'drivers/QcomSdx70Baseband'
DADA_BB = DEVICE / 'drivers/DadaBaseband'
PKG = DEVICE / 'package'

SM8750_DEFINES = [
    '-DCBS_CHIP_ID=0x001F30E1u',
    '-DFUXI_MODEM_DSM_BASE=0x84A00000ull',
    '-DFUXI_MODEM_DSM_SIZE=0x04900000ull',
    '-DFUXI_MODEM_DSM2_BASE=0x89300000ull',
    '-DFUXI_MODEM_DSM2_SIZE=0x00A80000ull',
    '-DFUXI_MODEM_LOW_META_BASE=0x81480000ull',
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
]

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
    SDX / 'transport/QcomRpmh.c',
    SDX / 'transport/QcomSmem.c',
    SDX / 'transport/QcomTftp.c',
]

CPP_SRCS = [
    SDX / 'transport/QcomSdx70Mpss.cpp',
    DADA_BB / 'DadaBasebandStorage.cpp',
    DADA_BB / 'DadaBasebandBoard.cpp',
]

INCLUDES = [
    f'-I{SDX / "include"}',
    f'-I{SDX / "ipa"}',
    f'-I{SDX / "transport"}',
    f'-I{SDX / "ims"}',
    f'-I{SDX / "commcenter"}',
    f'-I{DADA_BB}',
    f'-I{PKG}',
    f'-I{ROOT / "xnu/osfmk"}',
    f'-I{ROOT / "xnu/bsd"}',
    f'-I{ROOT / "xnu/iokit"}',
    f'-I{ROOT / "xnu/libkern"}',
    f'-I{ROOT / "xnu/EXTERNAL_HEADERS"}',
]


def main():
    objs = []
    common = [
        'xcrun', 'clang', '-target', TRIPLE, '-DKERNEL', '-DKERNEL_PRIVATE',
        '-DXNU_KERNEL_PRIVATE', '-O2', '-fno-common', '-ffreestanding',
        *SM8750_DEFINES, *INCLUDES,
    ]
    for src in C_SRCS:
        obj = OUT / f'{src.stem}.o'
        subprocess.run([*common, '-std=c11', '-c', str(src), '-o', str(obj)], check=True)
        objs.append(obj)
    for src in CPP_SRCS:
        obj = OUT / f'{src.stem}.o'
        subprocess.run([*common, '-std=c++17', '-fno-exceptions', '-fno-rtti',
                        '-c', str(src), '-o', str(obj)], check=True)
        objs.append(obj)
    archive = OUT / 'libDadaBaseband.a'
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *[str(o) for o in objs]], check=True)
    print(f'Built {archive} ({archive.stat().st_size} bytes, {len(objs)} objects)')


if __name__ == '__main__':
    main()
