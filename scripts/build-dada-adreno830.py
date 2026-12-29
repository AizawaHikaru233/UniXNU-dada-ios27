#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build build/adreno830/libAdreno830.a for Xiaomi 15 (dada, SM8750) on iOS 27.0.1 (24A446) arm64e.

Combines:
1. Shad0w23333/Adreno830 kernel driver (generation-independent core + Gen8 + SM8750 platform)
   plus UniXNU kits AdrenoPM4 and ArmSmmu4K.
2. Staged AGXAccelerator (NativeAdrenoAccelerator.cpp) bound to V57AP 24A446 IOAcceleratorES
   with collection_slide + arm64e BTI stubs (matching build-fuxi-adreno740-accelerator.py).
3. Xiaomi 15 board glue (package/PaganiGpuBoard.cpp) and the four stock SM8750 firmware images
   pinned by scripts/data/dada-gpu-firmware.json.
"""
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path.cwd().resolve()
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1]).resolve()
sys.path.insert(0, str(ROOT / 'scripts'))
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))

from kernel_target import ARCH, IOS_VERSION, TRIPLE
from native_prelink import macho as ordinary_macho

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24A446':
    raise SystemExit(f'dada Adreno 830 builder supports arm64e iOS 27 (24A446), got {ARCH} {IOS_VERSION} {BUILD}')

RECORD_DIR = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
CXX_RECORD = RECORD_DIR / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
C_RECORD = RECORD_DIR / 'bsd/DEVELOPMENT/bsd_init.o.json'

INHERITED = [
    'NativeAdrenoPublish.cpp', 'NativeAdrenoUserClient.cpp', 'NativeAdrenoSubmit.cpp', 'NativeAdrenoRing.cpp',
    'NativeAdrenoVm.cpp', 'NativeAdrenoMemory.cpp', 'NativeAdrenoCpu.cpp', 'NativeAdrenoSmmuMemory.cpp',
    'NativeAdrenoSmmuContext.cpp', 'NativeAdrenoGmuContext.cpp', 'NativeAdrenoGpuContext.cpp', 'NativeAdrenoGmuMemory.cpp',
    'NativeAdrenoTimer.cpp', 'NativeAdrenoPwrup.cpp', 'NativeAdrenoFirmware.cpp', 'NativeAdrenoFirmwareDefaults.cpp',
    'NativeAdrenoSha256.cpp', 'NativeAdrenoKernelTime.cpp',
]
ACCELERATOR = 'NativeAdrenoAccelerator.cpp'
GEN8 = [
    'Adreno830Status.cpp', 'Adreno830Start.cpp', 'A830Smmu.cpp', 'A830GmuFirmware.cpp', 'A830Gmu.cpp', 'A830Votes.cpp',
    'A830Hfi.cpp', 'A830Cp.cpp', 'A830Zap.cpp', 'A830Irq.cpp', 'A830Fence.cpp', 'A830SelfTest.cpp',
    'A830PowerState.cpp', 'A830Recovery.cpp', 'A830Dcvs.cpp',
]
PLATFORM = [
    'platform/sm8750/Sm8750GpuPower.c', 'platform/sm8750/Sm8750Rpmh.c', 'platform/sm8750/Sm8750Scm.c',
    'platform/sm8750/Sm8750SocInfo.c', 'platform/sm8750/Sm8750AossQmp.c', 'platform/sm8750/Sm8750Llcc.c',
    'platform/sm8750/Sm8750Tsens.c',
]
WARNINGS = [
    '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
    '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier', '-Wno-sign-conversion',
    '-Wno-shorten-64-to-32',
]
HEADER_NAMES = {
    'native_adreno_firmware_image': 'GMU',
    'native_adreno_sqe_firmware_image': 'SQE',
    'native_adreno_aqe_firmware_image': 'AQE',
    'native_adreno_zap_image': 'ZAP',
}
REQUIRED = [
    '_adreno830_start', '_adreno830_status', '_pagani_gpu_start', '_native_adreno_publish',
    '_native_adreno_new_user_client', '__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp',
    '_native_adreno_accelerator_allocate', '_native_adreno_accelerator_instance_size',
    '_native_adreno_accelerator_set_coherent_imports', '_Sm8750GpuPowerOn', '_Sm8750GpuPowerOff',
    '_armcpu_spi_disable', '_armcpu_spi_enable', '_boot_progress_trace', '_boot_progress_trace_enabled',
    '_boot_progress_gpu_rows', '_boot_progress_display_status',
]
FORBIDDEN = re.compile(
    r'ShengGmu|NativeAdrenoGpuService|NativeAdrenoGmuService|NativeAdrenoSmmuService|NativeAdrenoCpInit'
    r'|NativeAdrenoGmuPlatform|NativeAdrenoGmuConfig'
)


def fail(msg):
    raise SystemExit('build-dada-adreno830: ' + msg)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def sha_file(path):
    return sha(Path(path).read_bytes())


def macho(data):
    if len(data) >= 12 and struct.unpack_from('<I', data, 8)[0] & 0xff == 2:
        data = data[:8] + bytes(4) + data[12:]
    return ordinary_macho(data)


def tool(name):
    found = shutil.which(name)
    if found:
        return found
    prefix = subprocess.run(['brew', '--prefix', 'llvm'], capture_output=True, text=True).stdout.strip()
    candidate = Path(prefix) / 'bin' / name
    if prefix and candidate.is_file():
        return str(candidate)
    fail(f'{name} not found')


def load_record(path):
    if not path.is_file():
        fail(f'{path} missing; run XNU bootstrap first')
    return json.loads(path.read_text().strip().rstrip(','))


def build_command(record, source, obj, extra):
    arguments, result, i = record['arguments'], [], 0
    while i < len(arguments):
        value = arguments[i]
        if value == record['file']:
            result.append(str(source))
        elif value == '-o':
            result += ['-o', str(obj)]
            i += 1
        elif value in ('-MF', '-MJ', '-MT', '-MQ'):
            i += 1
        elif value == '-Xclang' and i + 1 < len(arguments) and arguments[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP', '-MMD'):
            result.append(value)
        i += 1
    return result + extra


def audit_obj(obj):
    data = obj.read_bytes()
    magic, cpu, _, kind = struct.unpack_from('<4I', data)
    if (magic, cpu, kind) != (0xfeedfacf, 0x100000c, 1):
        fail(f'{obj}: not an ARM64/ARM64E MH_OBJECT ({magic:#x}, {cpu:#x}, {kind})')


def compile_one(job):
    record, source, obj, extra = job
    obj.parent.mkdir(parents=True, exist_ok=True)
    obj.unlink(missing_ok=True)
    result = subprocess.run(build_command(record, source, obj, extra), cwd=record['directory'], capture_output=True, text=True)
    output = (result.stdout + result.stderr).strip()
    if result.returncode:
        fail(f'{source}:\n{output[-4000:]}')
    if 'warning:' in output:
        fail(f'{source} compiled with warnings:\n{output[-4000:]}')
    audit_obj(obj)
    return obj


def symbols(paths):
    output = subprocess.run(['xcrun', 'nm', '-m', *map(str, paths)], check=True, capture_output=True, text=True).stdout
    defined, undefined = {}, set()
    for line in output.splitlines():
        match = re.search(r'\(undefined\) (?:weak )?external (?:\[[^\]]*\] )*(\S+)', line)
        if match:
            undefined.add(match.group(1))
            continue
        match = re.search(
            r'\((?:__\w+,[^)]+|absolute)\) (weak )?(?:private )?external (?:\[[^\]]*\] )*(?:automatically hidden )?(\S+)',
            line,
        )
        if match:
            name = match.group(2)
            kind = 'weak' if match.group(1) else 'strong'
            defined[name] = 'strong' if defined.get(name) == 'strong' else kind
    return defined, undefined - set(defined)


def text_section(path):
    raw = path.read_bytes()
    section = next(s for g in macho(raw)['segments'] for s in g['sections'] if s['name'] == '__text')
    return raw[section['fileoff']:section['fileoff'] + section['size']]


def pins_header(pins):
    lines = ['// Generated by scripts/build-dada-adreno830.py from scripts/data/dada-gpu-firmware.json.', '#pragma once', '#include <stdint.h>']
    for name, entry in pins['files'].items():
        digest = bytes.fromhex(entry['sha256'])
        lines.append(
            f'inline constexpr uint8_t PAGANI_GPU_FW_{HEADER_NAMES[entry["symbol"]]}_SHA256[32]={{'
            + ','.join(f'{b:#04x}' for b in digest)
            + f'}}; // {name}, {entry["bytes"]} bytes'
        )
    return '\n'.join(lines) + '\n'


def firmware_assembly(pins, directory):
    lines = ['// Generated by scripts/build-dada-adreno830.py: pinned Xiaomi 15 gen80000 firmware.', '.section __DATA_CONST,__const']
    embedded = {}
    for name, entry in pins['files'].items():
        path = directory / name
        data = path.read_bytes() if path.is_file() else b''
        if len(data) != entry['bytes'] or sha(data) != entry['sha256']:
            fail(f'{path} missing or mismatch (expected {entry["bytes"]} B, sha256 {entry["sha256"]})')
        label = '_' + entry['symbol']
        lines += [
            '.p2align 12', f'.globl {label}', f'{label}:', f'.incbin {json.dumps(str(path.resolve()))}',
            f'{label}_end:', '.p2align 3', f'.globl {label}_size', f'{label}_size:', f'.quad {label}_end-{label}',
        ]
        embedded[name] = {'bytes': len(data), 'sha256': entry['sha256'], 'symbol': entry['symbol']}
    return '\n'.join(lines) + '\n', embedded


def stage_accelerator(source, out, cxx_record, extra, sdk):
    plan_path = DEVICE / 'scripts/data/ioaccelerator-base-abi-24A446-v57ap.json'
    plan = json.loads(plan_path.read_text())
    if plan['operational_overrides'] or plan['instance_bytes'] != 136 or plan['virtual_entries'] != 168:
        fail('audited V57AP IOAcceleratorES base is not 136-byte / 168-entry without overrides')
    obj = compile_one((cxx_record, source / ACCELERATOR, out / 'obj/NativeAdrenoAccelerator.o', extra + ['-Wno-overloaded-virtual']))
    bindings = {
        '__ZN15IOAcceleratorESC2EPK11OSMetaClass': int(plan['protected_compatible_constructor_aliases'][0], 16),
        '__ZN15IOAcceleratorESD2Ev': int(plan['nondeleting_destructor'], 16),
        '__ZN15IOAcceleratorES10gMetaClassE': int(plan['metaclass'], 16),
    }
    _, undefined = symbols([obj])
    imports = {n for n in undefined if 'IOAcceleratorES' in n}
    if imports - set(bindings) or not imports:
        fail(f'unexpected IOAcceleratorES imports: {sorted(imports - set(bindings))}')
    slide = int(plan['collection_slide'], 16)
    text, addresses = '.text\n.p2align 2\n', ''
    for name, addr in sorted(bindings.items()):
        if name not in imports:
            continue
        if name.endswith('gMetaClassE'):
            addresses += f'.globl {name}\n.set {name}, {addr + slide:#x}\n'
        else:
            addresses += f'.globl {name}.original\n.set {name}.original, {addr + slide:#x}\n'
            text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    bind_s = out / 'obj/original-bindings.S'
    addr_s = out / 'obj/original-addresses.S'
    bind_s.write_text(text)
    addr_s.write_text(addresses)
    bind_o = out / 'obj/original-bindings.o'
    addr_o = out / 'obj/original-addresses.o'
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', str(bind_s), '-o', str(bind_o)], check=True)
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', str(addr_s), '-o', str(addr_o)], check=True)
    late = out / 'obj/NativeAdrenoAccelerator.late.o'
    late.unlink(missing_ok=True)
    subprocess.run([
        tool('llvm-objcopy'), '--remove-section=__DATA,__mod_init_func',
        '--globalize-symbol=__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp', str(obj), str(late),
    ], check=True)
    if text_section(obj) != text_section(late):
        fail('staging NativeAdrenoAccelerator changed __text')
    return [late, bind_o, addr_o], {k: hex(v + slide) for k, v in bindings.items()}, plan_path


def main():
    source = DEVICE / 'drivers/Adreno830'
    out = ROOT / 'build/adreno830'
    shutil.rmtree(out / 'obj', ignore_errors=True)
    out.mkdir(parents=True, exist_ok=True)

    cxx_record, c_record = load_record(CXX_RECORD), load_record(C_RECORD)
    sdk = subprocess.run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], check=True, capture_output=True, text=True).stdout.strip()

    kits = {
        'ArmSmmu4K': DEVICE / 'kits/ArmSmmu4K',
        'AdrenoPM4': ROOT / 'kits/AdrenoPM4',
    }
    for name, path in kits.items():
        if not path.is_dir():
            fail(f'{path} missing')

    metal_dir = DEVICE / 'drivers/AdrenoMetal'
    if not (metal_dir / 'OriginalAcceleratorABI.h').is_file():
        metal_dir = ROOT / 'drivers/AdrenoMetal'
    if not (metal_dir / 'OriginalAcceleratorABI.h').is_file():
        fail('OriginalAcceleratorABI.h missing')
    shim = out / 'include/shim'
    shim.mkdir(parents=True, exist_ok=True)
    for alias in ('NativeMetal', 'AdrenoMetal'):
        link = out / 'include' / alias
        if link.is_symlink() or link.exists():
            link.unlink()
        link.symlink_to(metal_dir.resolve())

    pins_path = DEVICE / 'scripts/data/dada-gpu-firmware.json'
    pins = json.loads(pins_path.read_text())['firmware']
    (out / 'PaganiGpuFirmwarePins.h').write_text(pins_header(pins))

    includes = [
        '-I', str(source), '-I', str(source / 'platform/sm8750'),
        '-I', str(kits['ArmSmmu4K']), '-I', str(kits['AdrenoPM4']),
        '-I', str(metal_dir), '-I', str(shim),
        '-I', str(DEVICE / 'package'), '-I', str(out),
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
    ]
    extra = ['-Oz'] + includes + WARNINGS

    drivers = [source / name for name in INHERITED + GEN8]
    platform = [source / name for name in PLATFORM]
    kit_sources = [kits['AdrenoPM4'] / 'AdrenoPM4.c'] + sorted(kits['ArmSmmu4K'].glob('ArmSmmu4K*.c'))
    board_src = DEVICE / 'package/PaganiGpuBoard.cpp'

    jobs = [(cxx_record, p, out / 'obj' / (p.stem + '.o'), extra) for p in drivers]
    jobs += [(c_record, p, out / 'obj' / (p.stem + '.platform.o'), extra) for p in platform]
    jobs += [(c_record, p, out / 'obj' / (p.stem + '.kit.o'), extra) for p in kit_sources]
    jobs += [(cxx_record, board_src, out / 'obj/PaganiGpuBoard.o', extra)]

    with concurrent.futures.ThreadPoolExecutor(max(1, os.cpu_count() or 4)) as pool:
        objects = list(pool.map(compile_one, jobs))

    staged, accel_bindings, plan_path = stage_accelerator(source, out, cxx_record, extra, sdk)
    objects += staged

    fw_dir = Path(os.environ['UNIXNU_FIRMWARE_DIR']).resolve() if os.environ.get('UNIXNU_FIRMWARE_DIR') else (DEVICE / pins['directory'])
    fw_asm, embedded_fw = firmware_assembly(pins, fw_dir)
    fw_s = out / 'obj/firmware.S'
    fw_o = out / 'obj/firmware.o'
    fw_s.write_text(fw_asm)
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', str(fw_s), '-o', str(fw_o)], check=True)
    audit_obj(fw_o)
    objects.append(fw_o)

    archive = out / 'libAdreno830.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)], check=True)

    defined, undefined = symbols([archive])
    problems = [f'{name} not defined' for name in REQUIRED if name not in defined]
    for entry in pins['files'].values():
        for name in ('_' + entry['symbol'], '_' + entry['symbol'] + '_size'):
            if defined.get(name) != 'strong':
                problems.append(f'{name} is {defined.get(name, "undefined")}, expected strong')
    problems += [f'forbidden symbol {name}' for name in sorted(set(defined) | undefined) if FORBIDDEN.search(name)]
    if problems:
        fail('archive symbol check failed:\n  ' + '\n  '.join(problems))

    report = {
        'archive': str(archive.relative_to(ROOT)),
        'archive_sha256': sha_file(archive),
        'objects': [o.name for o in objects],
        'accelerator_bindings': accel_bindings,
        'accelerator_abi_sha256': sha_file(plan_path),
        'firmware': embedded_fw,
        'undefined': sorted(undefined),
    }
    (out / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: {len(objects)} objects in {archive.relative_to(ROOT)} (dada SM8750 A830 + V57AP iOS 27 staged AGXAccelerator + {len(embedded_fw)} pinned firmwares)')


if __name__ == '__main__':
    main()
