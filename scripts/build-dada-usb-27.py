#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build build/dada-usb/libDadaUsb.a for Xiaomi 15 (dada, SM8750) on V57AP iOS 27 (24A446).

Pure-kernel USB 2.0 High-Speed Device Mode archive:
  - Generates OriginalUsbXdciABI.h from scripts/usb-xdci-24A446-v57ap.json
  - Compiles DadaUsbDwc3.cpp (DadaDwc3Nub + DadaDwc3Xdci : AppleUSBXDCI), DadaUsbProbe.cpp, QcomRpmh.c
  - Verifies all 280 PAC vtable entries on __ZTV12DadaDwc3Xdci against V57AP AppleUSBXDCI
  - Emits usb-xdci-bindings.o + usb-xdci-addresses.o for AppleUSBXDCI symbols
  - Strips __DATA,__mod_init_func from DadaUsbDwc3.o and globalizes __GLOBAL__sub_I_DadaUsbDwc3.cpp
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
    raise SystemExit(f'dada USB builder supports arm64e iOS 27 (24A446), got {ARCH} {IOS_VERSION} {BUILD}')

OUT = ROOT / 'build/dada-usb'
OUT.mkdir(parents=True, exist_ok=True)
OBJ = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'

USB_ABI_PATH = Path(__file__).resolve().with_name('usb-xdci-24A446-v57ap.json')
usb_abi = json.loads(USB_ABI_PATH.read_text())
PURE_TARGET = int(usb_abi['pure_target'], 16)


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=600, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def discriminator(name):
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


def bind_xdci_abi(obj_path, expected_vt, abi, ios_sdk):
    slide = int(abi['collection_slide'], 16)
    slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
    pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
    bindings = {n: int(v, 16) + slide for n, v in abi['bindings'].items()}
    by_diversity = {}
    for i, (_, d) in enumerate(slots):
        by_diversity.setdefault(d, []).append(i)

    raw = obj_path.read_bytes()
    found = object_symbols(raw)
    vtables = [n for n, _, k in found if n.startswith('__ZTV') and k != 1 and '9MetaClassE' not in n]
    require(expected_vt in vtables, f'expected {expected_vt} in {obj_path.name}, found {vtables}')

    base_token = '12AppleUSBXDCI'
    slot_of = {}
    entries = object_vtable(raw, found, expected_vt, len(slots))
    require(all(entries), f'{expected_vt}: at least {len(slots)} AppleUSBXDCI entries')
    for i, entry in enumerate(entries):
        if entry and base_token in entry[0]:
            require(slot_of.setdefault(entry[0], i) == i, f'{entry[0]}: consistent slot')

    for name in sorted({n for n, _, k in found if k == 1 and base_token in n} - set(bindings)):
        if name in slot_of:
            slot = slot_of[name]
        else:
            matches = by_diversity.get(discriminator(name[1:]), [])
            require(len(matches) == 1, f'{name}: expected 1 original AppleUSBXDCI slot for discriminator, got {matches}')
            slot = matches[0]
        require(slot not in pure, f'{name}: references abstract original slot {slot}')
        bindings[name] = slots[slot][0] + slide

    for i, (name, word) in enumerate(entries):
        require(
            word >> 63 and (word >> 48) & 1 and ((word >> 49) & 3) == 0 and ((word >> 32) & 0xffff) == slots[i][1],
            f'{expected_vt} slot {i} ({name}) signed with original diversity {slots[i][1]:#x}',
        )
        if base_token in name:
            require(bindings.get(name) == slots[i][0] + slide,
                    f'{expected_vt} slot {i} ({name}) matches original entry')

    data_syms = {'__ZN12AppleUSBXDCI10gMetaClassE', '__ZTV12AppleUSBXDCI'}
    asm_text, asm_addresses = '.text\n.p2align 2\n', ''
    for name, va in sorted(bindings.items()):
        if name in data_syms:
            asm_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            asm_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            asm_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'

    (OUT / 'usb-xdci-bindings.S').write_text(asm_text)
    (OUT / 'usb-xdci-addresses.S').write_text(asm_addresses)
    objs = []
    for suffix in ('bindings', 'addresses'):
        stem = f'usb-xdci-{suffix}'
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', ios_sdk, '-c',
             OUT / (stem + '.S'), '-o', OUT / (stem + '.o')])
        objs.append(OUT / (stem + '.o'))
    return bindings, slots, objs


def main():
    cxx_rec = json.loads((OBJ / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    c_rec = json.loads((OBJ / 'osfmk/DEVELOPMENT/arm_init.o.json').read_text().strip().rstrip(','))
    pkg = DEVICE / 'package'
    rpmh_dir = pkg
    require((rpmh_dir / 'QcomRpmh.c').is_file(), f'missing {rpmh_dir}/QcomRpmh.c')

    ios_sdk = Path(run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip())
    which_objcopy = shutil.which('llvm-objcopy')
    llvm = Path(which_objcopy).parent if which_objcopy else Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'

    # 1. Generate OriginalUsbXdciABI.h from usb-xdci-24A446-v57ap.json
    usb_slots = [(int(t, 16), int(d, 16)) for t, d in usb_abi['slots']]
    usb_methods = {int(k): v for k, v in usb_abi['methods'].items()}
    usb_pure = {i for i, (t, _) in enumerate(usb_slots) if t == PURE_TARGET}
    usb_names = {int(k): v for k, v in usb_abi['macros'].items()}

    usb_header = '// Generated from usb-xdci-24A446-v57ap.json; opaque private storage only.\n#pragma once\n#include <IOKit/IOService.h>\n'
    for slot, macro in sorted(usb_names.items()):
        usb_header += f'#define {macro} {usb_methods[slot]["name"]}\n'
    usb_header += f'''class AppleUSBXDCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXDCI)
 unsigned char originalPrivate[{usb_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool terminate(IOOptionBits options=0) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn callPlatformFunction(const OSSymbol *,bool,void *,void *,void *,void *) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
'''
    for i in range(usb_abi.get('base_slots', 168), len(usb_slots)):
        m = usb_methods[i]
        suffix = '=0' if i in usb_pure else ''
        usb_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]}){suffix};\n'
    usb_header += f'}};\nstatic_assert(sizeof(AppleUSBXDCI)=={usb_abi["instance_size"]},"Original controller instance size");\n'
    (OUT / 'OriginalUsbXdciABI.h').write_text(usb_header)

    # 2. Compile DadaUsbDwc3.cpp, DadaUsbProbe.cpp, QcomRpmh.c
    dwc3_obj = OUT / 'DadaUsbDwc3.o'
    compile_from_record(cxx_rec, pkg / 'DadaUsbDwc3.cpp', dwc3_obj,
                        extra=['-I', OUT, '-I', pkg, '-I', rpmh_dir], is_cpp=True)

    probe_obj = OUT / 'DadaUsbProbe.o'
    compile_from_record(cxx_rec, pkg / 'DadaUsbProbe.cpp', probe_obj,
                        extra=['-I', pkg], is_cpp=True)

    rpmh_obj = OUT / 'QcomRpmh.o'
    compile_from_record(c_rec, rpmh_dir / 'QcomRpmh.c', rpmh_obj,
                        extra=['-I', rpmh_dir], is_cpp=False)

    # 3. Verify all 280 PAC vtable entries and emit AppleUSBXDCI bindings/addresses
    bindings, slots, bind_objs = bind_xdci_abi(dwc3_obj, '__ZTV12DadaDwc3Xdci', usb_abi, ios_sdk)

    # 4. Strip __DATA,__mod_init_func so metaclasses register ONLY after AppleUSBXDCI kext loads
    dwc3_late = OUT / 'DadaUsbDwc3.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_DadaUsbDwc3.cpp', dwc3_obj, dwc3_late])

    all_objs = [dwc3_late, *bind_objs, probe_obj, rpmh_obj]
    archive = OUT / 'libDadaUsb.a'
    if archive.exists():
        archive.unlink()
    run(['ar', 'rcs', archive, *all_objs])
    run(['ranlib', archive])

    report = {
        'board': 'dada-ios27',
        'build': BUILD,
        'archive': str(archive),
        'archive_sha256': sha(archive),
        'xdci_slots': len(slots),
        'xdci_bindings': len(bindings),
        'objects': [o.name for o in all_objs],
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'Built {archive} ({archive.stat().st_size} bytes, {len(all_objs)} objects, '
          f'AppleUSBXDCI={len(slots)} slots, {len(bindings)} bindings)')


if __name__ == '__main__':
    main()
