#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build build/dada-touch-hid/libDadaTouchHid.a for Xiaomi 15 (dada, SM8750) on V57AP iOS 27 (24A446).

Pure-kernel input archive:
  - ShengHidInput (NativeHidInput IOHIDDevice 10-finger digitizer, tuned for 1200x2670 @3x portrait)
  - DadaHidButtons (IOHIDEventService Consumer Control 0x0c/0x01: Power / VolUp / VolDown)
  - DadaHidInputProbe (loads IOHIDFamily + IOHIDEventDriver, registers buttons + digitizer + edge guard)
  - DadaButtonProbe (SM8750 SPMI v7 PMIC PON 0x013 + PM8550 GPIO6 0x18d, PDC pin 1 -> SPI 746)
  - DadaSynapticsTouch (SM8750 Synaptics S3910P TCM SPI over QUP1 SE2 / GPIO bitbang fallback)
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

ROOT = Path.cwd().resolve()
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1]).resolve()
sys.path.insert(0, str(ROOT / 'scripts'))

from kernel_target import ARCH, IOS_VERSION, TRIPLE

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24A446':
    raise SystemExit(f'dada touch+HID builder supports arm64e iOS 27 (24A446), got {ARCH} {IOS_VERSION} {BUILD}')

OUT = ROOT / 'build/dada-touch-hid'
OUT.mkdir(parents=True, exist_ok=True)
OBJ = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'

HID_ABI_PATH = Path(__file__).resolve().with_name('hid-device-24A446-v57ap.json')
HID_EVENT_ABI_PATH = Path(__file__).resolve().with_name('hid-event-service-24A446-v57ap.json')
LD_ABI_PATH = Path(__file__).resolve().with_name('legacy-display-24A446-v57ap.json')
hid_abi = json.loads(HID_ABI_PATH.read_text())
hid_event_abi = json.loads(HID_EVENT_ABI_PATH.read_text())
ld_abi = json.loads(LD_ABI_PATH.read_text())

PURE_TARGET = int(ld_abi['pure_target'], 16)


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=600, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with fixed key, modulo 0xffff, plus one."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


def macho(data):
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64e Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def object_symbols(data):
    commands = macho(data)['commands']
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (
                            found[bits & 0xffffff][0],
                            struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0],
                        )
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def compile_from_record(rec, src, dst, extra=(), is_cpp=True):
    cmd, args, i = [], rec['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rec['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Oz', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only']
    if is_cpp:
        cmd += ['-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier']
    cmd += ['-I', str(ROOT / '.cache/xnu-work/osfmk'), *[str(x) for x in extra]]
    run(cmd, cwd=rec['directory'])


def strip_mod_init(llvm, src_obj, dst_obj, stem_file):
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         f'--globalize-symbol=__GLOBAL__sub_I_{stem_file}', src_obj, dst_obj])


def bind_hid_abi_multi(obj_vtable_pairs, abi, base_token, data_syms, stem_prefix, ios_sdk, skip_syms=()):
    slide = int(abi['collection_slide'], 16)
    slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
    pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
    bindings = {n: int(v, 16) + slide for n, v in abi['bindings'].items()}
    by_diversity = {}
    for i, (_, d) in enumerate(slots):
        by_diversity.setdefault(d, []).append(i)

    slot_of = {}
    parsed = []
    for obj_path, expected_vt in obj_vtable_pairs:
        raw = obj_path.read_bytes()
        found = object_symbols(raw)
        vtables = [n for n, _, k in found if n.startswith('__ZTV') and k != 1 and '9MetaClassE' not in n]
        require(expected_vt in vtables, f'expected {expected_vt} in {obj_path.name}, found {vtables}')
        for i, entry in enumerate(object_vtable(raw, found, expected_vt, len(slots))):
            if entry and base_token in entry[0]:
                require(slot_of.setdefault(entry[0], i) == i, f'{entry[0]}: consistent slot across vtables')
        parsed.append((obj_path, expected_vt, raw, found))

    for obj_path, expected_vt, raw, found in parsed:
        for name in sorted({n for n, _, k in found if k == 1 and base_token in n} - set(bindings)):
            if name in slot_of:
                slot = slot_of[name]
            else:
                matches = by_diversity.get(discriminator(name[1:]), [])
                require(len(matches) == 1, f'{name}: one original {base_token} slot with its discriminator')
                slot = matches[0]
            require(slot not in pure, f'{name}: not an abstract original slot')
            bindings[name] = slots[slot][0] + slide

    for obj_path, expected_vt, raw, found in parsed:
        entries = object_vtable(raw, found, expected_vt, len(slots))
        require(all(entries), f'{expected_vt}: at least {len(slots)} {base_token} entries')
        for i, (name, word) in enumerate(entries):
            require(
                word >> 63 and (word >> 48) & 1 and ((word >> 49) & 3) == 0 and ((word >> 32) & 0xffff) == slots[i][1],
                f'{expected_vt} slot {i} ({name}) signed with original diversity {slots[i][1]:#x}',
            )
            if base_token in name:
                require(bindings.get(name) == slots[i][0] + slide,
                        f'{expected_vt} slot {i} ({name}) matches original entry')

    asm_text, asm_addresses = '.text\n.p2align 2\n', ''
    skip_set = set(skip_syms)
    for name, va in sorted(bindings.items()):
        if name in skip_set:
            continue
        if name in data_syms:
            asm_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            asm_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            asm_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (OUT / f'{stem_prefix}-bindings.S').write_text(asm_text)
    (OUT / f'{stem_prefix}-addresses.S').write_text(asm_addresses)
    objs = []
    for suffix in ('bindings', 'addresses'):
        stem = f'{stem_prefix}-{suffix}'
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', ios_sdk, '-c', OUT / (stem + '.S'), '-o', OUT / (stem + '.o')])
        objs.append(OUT / (stem + '.o'))
    return bindings, slots, objs


def main():
    cxx_rec = json.loads((OBJ / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    pkg = DEVICE / 'package'
    hid_refer = (ROOT / 'refer/IOHIDFamily').resolve()
    sheng_hid_src = DEVICE / 'drivers/ShengHidInput/NativeHidInput.cpp'
    if not sheng_hid_src.is_file():
        sheng_hid_src = ROOT / 'drivers/ShengHidInput/NativeHidInput.cpp'
    require(hid_refer.joinpath('IOHIDFamily/IOHIDDevice.h').is_file(), f'missing {hid_refer}/IOHIDFamily/IOHIDDevice.h')
    require(sheng_hid_src.is_file(), f'missing {sheng_hid_src}')

    macos_sdk = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip())
    ios_sdk = Path(run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip())
    which_objcopy = shutil.which('llvm-objcopy')
    llvm = Path(which_objcopy).parent if which_objcopy else Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'

    # 1. Stage public IOHIDFamily headers + TargetConditionals + IOHIDEventTypes.h
    include = OUT / 'headers/include'
    if include.exists():
        shutil.rmtree(include)
    for src_dir, rel in (
        (hid_refer / 'IOHIDFamily', 'IOKit/hid'),
        (hid_refer / 'IOHIDSystem/IOKit/hidsystem', 'IOKit/hidsystem'),
    ):
        dst_dir = include / rel
        dst_dir.mkdir(parents=True, exist_ok=True)
        for h in sorted(src_dir.glob('*.h')):
            shutil.copyfile(h, dst_dir / h.name)
    shutil.copyfile(macos_sdk / 'usr/include/TargetConditionals.h', include / 'TargetConditionals.h')
    (include / 'IOKit/hid/IOHIDEventTypes.h').write_text(
        '#ifndef _IOKIT_HID_IOHIDEVENTTYPES_H\n'
        '#define _IOKIT_HID_IOHIDEVENTTYPES_H\n'
        '#include <stdint.h>\n'
        'typedef uint32_t IOHIDEventType;\n'
        'typedef uint32_t IOHIDEventField;\n'
        'typedef uint32_t IOHIDEventOptionBits;\n'
        'typedef uint8_t IOHIDEventPhaseBits;\n'
        'typedef uint32_t IOHIDEventTimestampType;\n'
        'typedef uint32_t IOHIDBiometricEventType;\n'
        'typedef uint32_t IOHIDDigitizerTransducerType;\n'
        'typedef uint32_t IOHIDUnicodeEncodingType;\n'
        'typedef uint32_t IOHIDGenericGestureType;\n'
        'typedef uint32_t IOHIDMotionType;\n'
        'typedef uint32_t IOHIDMotionPath;\n'
        'typedef uint32_t IOHIDPowerType;\n'
        'typedef uint32_t IOHIDPowerSubType;\n'
        'typedef uint32_t IOHIDProximityDetectionMask;\n'
        'typedef double IOHIDDouble;\n'
        'typedef double IOHIDFloat;\n'
        'enum { kIOHIDEventTypeNULL = 0 };\n'
        'enum { kIOHIDEventOptionNone = 0 };\n'
        '#endif\n'
    )
    sdk_kernel = macos_sdk / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'

    # 2. Tune NativeHidInput edge gesture geometry for Xiaomi 15 (1200x2670 @3x portrait)
    nhi_src_text = sheng_hid_src.read_text()
    old_edge = 'static const int32_t kEdgeX=48*65536/3048,kEdgeY=48*65536/2032;'
    new_edge = 'static const int32_t kEdgeX=72*65536/1200,kEdgeY=96*65536/2670;'
    require(old_edge in nhi_src_text, 'NativeHidInput.cpp missing expected kEdgeX/kEdgeY line')
    staged_nhi = OUT / 'NativeHidInput.cpp'
    staged_nhi.write_text(nhi_src_text.replace(old_edge, new_edge, 1))

    hid_inc = ['-DNATIVE_HID_SOURCE_API=1', '-Wno-deprecated-declarations', '-I', include, '-idirafter', sdk_kernel]
    nhi_obj = OUT / 'NativeHidInput.o'
    compile_from_record(cxx_rec, staged_nhi, nhi_obj, extra=hid_inc, is_cpp=True)

    btn_obj = OUT / 'DadaHidButtons.o'
    compile_from_record(cxx_rec, pkg / 'DadaHidButtons.cpp', btn_obj, extra=hid_inc, is_cpp=True)

    hid_bindings, hid_slots, hid_bind_objs = bind_hid_abi_multi(
        [(nhi_obj, '__ZTV14NativeHidInput')],
        hid_abi,
        '11IOHIDDevice',
        {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'},
        'hid',
        ios_sdk,
    )
    hid_event_bindings, hid_event_slots, hid_event_bind_objs = bind_hid_abi_multi(
        [(btn_obj, '__ZTV14FuxiHidButtons')],
        hid_event_abi,
        '17IOHIDEventService',
        {'__ZN17IOHIDEventService10gMetaClassE', '__ZTV17IOHIDEventService'},
        'hid-event',
        ios_sdk,
        skip_syms=set(hid_bindings),
    )

    hid_late = OUT / 'NativeHidInput.late.o'
    btn_late = OUT / 'DadaHidButtons.late.o'
    strip_mod_init(llvm, nhi_obj, hid_late, 'NativeHidInput.cpp')
    strip_mod_init(llvm, btn_obj, btn_late, 'DadaHidButtons.cpp')

    # 3. Compile board probes: DadaHidInputProbe, DadaButtonProbe, DadaSynapticsTouch
    probe_objs = []
    for name in ('DadaHidInputProbe.cpp', 'DadaButtonProbe.cpp', 'DadaSynapticsTouch.cpp'):
        dst = OUT / name.replace('.cpp', '.o')
        compile_from_record(cxx_rec, pkg / name, dst, extra=['-I', pkg], is_cpp=True)
        probe_objs.append(dst)

    all_objs = [hid_late, *hid_bind_objs, btn_late, *hid_event_bind_objs, *probe_objs]
    archive = OUT / 'libDadaTouchHid.a'
    if archive.exists():
        archive.unlink()
    run(['ar', 'rcs', archive, *all_objs])
    run(['ranlib', archive])

    report = {
        'board': 'dada-ios27',
        'build': BUILD,
        'archive': str(archive),
        'archive_sha256': sha(archive),
        'hid_device_slots': len(hid_slots),
        'hid_event_service_slots': len(hid_event_slots),
        'objects': [o.name for o in all_objs],
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'Built {archive} ({archive.stat().st_size} bytes, {len(all_objs)} objects, '
          f'IOHIDDevice={len(hid_slots)} slots, IOHIDEventService={len(hid_event_slots)} slots)')


if __name__ == '__main__':
    main()
