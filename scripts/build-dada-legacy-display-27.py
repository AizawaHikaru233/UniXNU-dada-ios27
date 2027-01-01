#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bind the owned GOP framebuffer, AppleKeyStore, SoftwareAES, RTC, Thermal, CPUFreq, and GPU probes
to the V57AP iOS 27 (24A446) fileset.

The IOMobileFramebufferLegacy and IOSurface ABI (vtable targets and PAC diversities, instance size,
field offsets, original bindings) comes from the verified V57AP fixture legacy-display-24A446-v57ap.json.
Original code is bound at its fixed collection address plus the collection slide; no original
instruction or vtable is modified. DPU 9.0 locked-120Hz scanout and UBWC 4.0 register through
upstream GopFramebuffer's NativeDpuBackendOps hook (drivers/QcomDsiDcsDisplay).
"""
import argparse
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
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))

from kernel_target import ARCH, IOS_VERSION, TRIPLE

_parser = argparse.ArgumentParser(add_help=False)
_parser.add_argument('--pagesize', default=os.environ.get('UNIXNU_PAGE_SIZE') or '4096')
_cli_args, _ = _parser.parse_known_args()
PAGE_SIZE = int(_cli_args.pagesize)
if PAGE_SIZE not in (4096, 16384):
    raise SystemExit(f'Unsupported --pagesize {PAGE_SIZE} (expected 4096 or 16384)')

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24A446':
    raise SystemExit(f'dada legacy display builder supports arm64e iOS 27 (24A446), got {ARCH} {IOS_VERSION} {BUILD}')

OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
ABI_PATH = Path(__file__).resolve().with_name('legacy-display-24A446-v57ap.json')
abi = json.loads(ABI_PATH.read_text())
BASE = abi.get('base_slots', 168)
slide = int(abi['collection_slide'], 16)
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
D, R = abi['display'], abi['request']


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with the fixed key, modulo 0xffff, plus one."""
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


PROTOTYPES = {
    'isMainDisplay': 'bool isMainDisplay()',
    'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
    'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
    'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)',
    'startHardware': 'bool startHardware()',
    'kickSwapQueue': 'void kickSwapQueue()',
    'completeCurrentSwap': 'void completeCurrentSwap()',
    'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
    'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
    'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
    'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
    'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
    'create_default_fb_surface': 'void create_default_fb_surface()',
    'protectionBits': 'uint64_t protectionBits()',
}

by_slot = {slot: name for name, slot in abi['methods'].items()}
PURE_TARGET = int(abi['pure_target'], 16)
pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
renames = []
for base, (name, suffix) in abi['names'].items():
    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
PROTECTION_DEFINE = '#define NATIVE_LEGACY_PROTECTION_BITS 1\n' if 'protectionBits' in abi['methods'] else ''

header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original V57AP iOS 27 (24A446) class, generated from {ABI_PATH.name}.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
{PROTECTION_DEFINE}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(BASE, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'

(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)

# Patch assembled tree's NativeLegacyDisplay.cpp in place (idempotent) for SM8750 60 FPS:
# 1) 64 KiB branchless half LUT + 4-pixel unrolled 64-bit WC burst convertHalfRows (13.7 ms -> ~2 ms)
# 2) Skip redundant 25.6 MB flush_dcache64 when Adreno 830 proves full hardware coherence (coh >= 2)
#    and record flush timing in native_legacy_flush_last_ticks for telemetry.
_nld_path = ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp'
_nld_src = _nld_path.read_text()
if '/* DADA_FAST_HALF_COPY */' not in _nld_src:
    _old_half = '''static uint8_t *halfTable() {
    static uint8_t *table;
    if(table)return table;
    uint8_t *made=static_cast<uint8_t *>(IOMalloc(32768));
    if(!made)return nullptr;
    unsigned mode=1;PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
    const uint16_t *thresholds=mode==2?native_half::kEncoded:native_half::kLinear;
    unsigned code=0;
    for(unsigned bits=0;bits<32768;++bits) {
        while(code<255 && bits>=thresholds[code])++code;
        made[bits]=(bits>=0x7c00)?(bits==0x7c00?255:0):uint8_t(code);
    }
    if(!__sync_bool_compare_and_swap(&table,(uint8_t *)nullptr,made))IOFree(made,32768);
    return table;
}
// Rows of RGBA half floats to the scanout's BGRA rows (alpha opaque). Returns false when the table cannot be made or a row runs past either end.
static bool convertHalfRows(volatile void *dst,uint64_t dstLength,uint64_t dstStride,const void *src,uint64_t srcLength,uint64_t srcStride,
                            uint32_t width,uint32_t height) {
    const uint8_t *table=halfTable();
    if(!table || dstStride<uint64_t(width)*4 || srcStride<uint64_t(width)*8 || !height ||
       dstStride*(height-1)+uint64_t(width)*4>dstLength || srcStride*(height-1)+uint64_t(width)*8>srcLength)return false;
    for(uint32_t y=0;y<height;++y) {
        const uint64_t *in=reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src)+srcStride*y);
        volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(dst)+dstStride*y);
        for(uint32_t x=0;x<width;++x) {
            const uint64_t p=in[x];
            const uint32_t r=uint32_t(p)&0xffff,g=uint32_t(p>>16)&0xffff,b=uint32_t(p>>32)&0xffff;
            const uint32_t rv=(r&0x8000)?0:table[r],gv=(g&0x8000)?0:table[g],bv=(b&0x8000)?0:table[b];
            out[x]=0xff000000u|(rv<<16)|(gv<<8)|bv;
        }
    }
    return true;
}'''
    _new_half = '''/* DADA_FAST_HALF_COPY */
extern "C" volatile uint32_t native_adreno_io_coherent __attribute__((weak_import));
extern "C" void native_adreno_wait_display_idle(uint32_t timeout_us) __attribute__((weak_import));
extern "C" volatile uint64_t native_legacy_flush_last_ticks;
static uint8_t *halfTable() {
    static uint8_t *table;
    if(table)return table;
    uint8_t *made=static_cast<uint8_t *>(IOMalloc(65536));
    if(!made)return nullptr;
    unsigned mode=1;PE_parse_boot_argn("fb-half",&mode,sizeof(mode));
    const uint16_t *thresholds=mode==2?native_half::kEncoded:native_half::kLinear;
    unsigned code=0;
    for(unsigned bits=0;bits<32768;++bits) {
        while(code<255 && bits>=thresholds[code])++code;
        made[bits]=(bits>=0x7c00)?(bits==0x7c00?255:0):uint8_t(code);
    }
    bzero(made+32768,32768);
    if(!__sync_bool_compare_and_swap(&table,(uint8_t *)nullptr,made))IOFree(made,65536);
    return table;
}
// Fast branchless 64 KiB LUT + 4-pixel unrolled 64-bit WC burst conversion (RGBA16F -> BGRA8).
static bool convertHalfRows(volatile void *dst,uint64_t dstLength,uint64_t dstStride,const void *src,uint64_t srcLength,uint64_t srcStride,
                            uint32_t width,uint32_t height) {
    const uint8_t *table=halfTable();
    if(!table || dstStride<uint64_t(width)*4 || srcStride<uint64_t(width)*8 || !height ||
       dstStride*(height-1)+uint64_t(width)*4>dstLength || srcStride*(height-1)+uint64_t(width)*8>srcLength)return false;
    const uintptr_t dstBase=reinterpret_cast<uintptr_t>(dst);
    const bool aligned8=((dstBase&7u)==0u && (dstStride&7u)==0u);
    for(uint32_t y=0;y<height;++y) {
        const uint64_t *in=reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(src)+srcStride*y);
        uint32_t *out32=const_cast<uint32_t *>(reinterpret_cast<volatile uint32_t *>(static_cast<volatile uint8_t *>(dst)+dstStride*y));
        uint32_t x=0;
        if(aligned8) {
            uint64_t *out64=reinterpret_cast<uint64_t *>(out32);
            const uint32_t limit=width&~3u;
            for(;x<limit;x+=4) {
                __builtin_prefetch(in+x+16,0,0);
                const uint64_t p0=in[x],p1=in[x+1],p2=in[x+2],p3=in[x+3];
                const uint32_t c0=0xff000000u|(uint32_t(table[p0&0xffffu])<<16)|(uint32_t(table[(p0>>16)&0xffffu])<<8)|uint32_t(table[(p0>>32)&0xffffu]);
                const uint32_t c1=0xff000000u|(uint32_t(table[p1&0xffffu])<<16)|(uint32_t(table[(p1>>16)&0xffffu])<<8)|uint32_t(table[(p1>>32)&0xffffu]);
                const uint32_t c2=0xff000000u|(uint32_t(table[p2&0xffffu])<<16)|(uint32_t(table[(p2>>16)&0xffffu])<<8)|uint32_t(table[(p2>>32)&0xffffu]);
                const uint32_t c3=0xff000000u|(uint32_t(table[p3&0xffffu])<<16)|(uint32_t(table[(p3>>16)&0xffffu])<<8)|uint32_t(table[(p3>>32)&0xffffu]);
                out64[x>>1]=uint64_t(c0)|(uint64_t(c1)<<32);
                out64[(x>>1)+1]=uint64_t(c2)|(uint64_t(c3)<<32);
            }
        }
        for(;x<width;++x) {
            const uint64_t p=in[x];
            out32[x]=0xff000000u|(uint32_t(table[p&0xffffu])<<16)|(uint32_t(table[(p>>16)&0xffffu])<<8)|uint32_t(table[(p>>32)&0xffffu]);
        }
    }
    return true;
}'''
    _old_flush = '        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);'
    _new_flush = '''        {
            static int waitGpu=-1;
            if(waitGpu<0){unsigned v=1;PE_parse_boot_argn("fb-gpu-wait",&v,sizeof v);waitGpu=(v!=0)?1:0;}
            if(waitGpu==1 && &native_adreno_wait_display_idle) {
                native_adreno_wait_display_idle(15000u);
            }
            uint64_t flushStart=0;__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(flushStart));
            static int cohSkip=-1;
            if(cohSkip<0){unsigned v=0;PE_parse_boot_argn("fb-coh-skip",&v,sizeof v);cohSkip=(v!=0)?1:0;}
            const uint32_t coh=(&native_adreno_io_coherent)?__atomic_load_n(&native_adreno_io_coherent,__ATOMIC_ACQUIRE):0u;
            if(!(cohSkip==1 && coh>=2u)) {
                flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);
            }
            uint64_t flushEnd=0;__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(flushEnd));
            native_legacy_flush_last_ticks=flushEnd-flushStart;
        }'''
    require(_old_half in _nld_src, 'NativeLegacyDisplay.cpp convertHalfRows anchor found')
    require(_old_flush in _nld_src, 'NativeLegacyDisplay.cpp flush_dcache64 anchor found')
    _nld_src = _nld_src.replace(_old_half, _new_half, 1).replace(_old_flush, _new_flush, 1)
    if _nld_path.is_symlink():
        _nld_path.unlink()
    _nld_path.write_text(_nld_src)
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')


def macho(data):
    """Load commands, segments and sections of an arm64e relocatable object."""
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
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0],
                                                       struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)]


obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
symbols = object_symbols(raw)
compiled = object_vtable(raw, symbols, '__ZTV19NativeLegacyDisplay', len(slots) + 1)
require(all(compiled[:len(slots)]) and not compiled[len(slots)], f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled[:len(slots)]):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')

family = range(*(int(x, 16) for x in abi['family_text']))
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled[:len(slots)]):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < BASE and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

asm = OUT / 'original-bindings.S'
DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    if name in DATA:
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
asm.write_text(text)
(OUT / 'original-addresses.S').write_text(addresses)
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-addresses.S', '-o', OUT / 'original-addresses.o'])
_which_objcopy = shutil.which('llvm-objcopy')
llvm = Path(_which_objcopy).parent if _which_objcopy else Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
late = OUT / 'NativeLegacyDisplay.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))


def compile_cpp(src, dst, extra=()):
    cmd, args, i = [], r['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == r['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Oz', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
            '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
            '-I', str(ROOT / '.cache/xnu-work/osfmk'), *extra]
    run(cmd, cwd=r['directory'])


def compile_c(src, dst, extra=()):
    cmd, args, i = [], r['arguments'], 0
    while i < len(args):
        value = args[i]
        if i == 0 and value.endswith('clang++'):
            cmd.append(value[:-2])
        elif value == r['file']:
            cmd += ['-x', 'c', '-std=gnu11', str(src)]
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ', '-x'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif (value.startswith('-W') or value.startswith('-std=') or value.startswith('-stdlib=')
              or value in ('-fno-rtti', '-fno-exceptions', '-fapple-kext', '-fno-use-cxa-atexit')):
            pass
        else:
            cmd.append(value)
        i += 1
    cmd += ['-Oz', '-Wno-unused-parameter', '-Wno-unused-function',
            '-I', str(ROOT / '.cache/xnu-work/osfmk'), *extra]
    run(cmd, cwd=r['directory'])


pkg = DEVICE / 'package'
source = pkg / 'LegacyDisplayProbe.cpp'
keystore_source = pkg / 'KeyStoreProbe.cpp'

compile_cpp(source, OUT / 'LegacyDisplayProbe.o', extra=['-I', str(pkg)])

native_adreno = os.environ.get('XNU_NATIVE_ADRENO', '0') == '1'
adreno_stubs = '' if native_adreno else '''
// Strong stubs for optional GPU/trace weak imports referenced by NativeLegacyDisplay.cpp when
// CONFIG_XNU_NATIVE_ADRENO is disabled so the arm64e chained-fixup link emits zero unresolved weak imports.
// native_adreno_method_stats is defined by Adreno830 (NativeAdrenoUserClient.cpp).
extern "C" uint32_t native_adreno_submit_count(void) {return 0;}
extern "C" volatile uint64_t native_adreno_fence_wake[8] = {};
extern "C" bool native_adreno_fences(uint32_t *,uint32_t *) {return false;}
extern "C" bool native_adreno_fences_detail(uint32_t *,uint32_t *,uint32_t *) {return false;}
extern "C" bool native_adreno_surface_fence(uint64_t,uint64_t,uint64_t,void *) {return false;}
extern "C" void native_adreno_arm_display_watch(uint32_t,uint32_t,uint32_t,bool) {}
extern "C" void native_adreno_disarm_display_watch(void) {}
extern "C" int native_gpu_trace_enabled(void) {return 0;}
extern "C" void native_gpu_trace_record(uint32_t,uint32_t,const uint64_t *,uint32_t) {}
'''

dada_stubs = '''
// Strong no-op stubs for SM8550/optional board probes not yet ported to Xiaomi 15 (dada, SM8750).
extern "C" {
volatile uint32_t sheng_power_mode = 0;
void pagani_gpu_start(void);
void sheng_gpu_power_probe(void) { pagani_gpu_start(); }
void fuxi_gpu_display_power(bool) {}
void fuxi_wifi_display_power(bool) {}
volatile uint32_t native_gpu_power_stage = 0, native_gpu_metal_stage = 0, native_gpu_probe_done = 0;
int32_t native_gpu_zap[8] = {};
volatile uint32_t native_gpu_dcvs[15] = {};
volatile uint32_t native_gpu_dcvs_windows[8] = {};
volatile int native_appsync_lib_stage = 0, native_appsync_lib_status = 0;
volatile int native_appsync_sb_stage = 0, native_appsync_sb_status = 0;
volatile int32_t native_audio_stats[16] = {}, native_audio_service[10] = {};
volatile int32_t native_mic_stats[16] = {}, native_mic_capture[8] = {};
volatile uint32_t native_wifi_stats[29] = {}, native_wifi_ep[16] = {}, native_wifi_mhi[16] = {};
volatile int32_t native_haptics_stats[10] = {};
volatile uint32_t sheng_system_sleeping = 0;
bool sheng_sched_has_active_gpu_render(void) { return false; }
bool fuxi_board_clock_monotonic_active(void) { return false; }
int fuxi_board_clock_monotonic_usecs(uint64_t[2]) { return -1; }
int qcom_camera_dbg_cmd(const char *, char *, uint32_t) { return -1; }
}
'''

page_align_mask = PAGE_SIZE - 1
support = OUT / 'LegacyDisplaySupport27.cpp'
support.write_text(f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-fuxi-legacy-display-27.py (PAGE_SIZE={PAGE_SIZE}).
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void qcom_dsi_backlight_display_power(bool on) __attribute__((weak_import));
extern "C" int32_t qcom_dsi_backlight_set_level(int32_t level_q16);
extern "C" volatile uint32_t sheng_power_mode;
// Bridge GopFramebuffer IOMFBBrightnessLevel and QcomDsiBacklight LPM policy hooks (arm64e.kernel
// static link rejects undefined weak_import function pointers).
extern "C" IOReturn sheng_backlight_set_level(int32_t level_q16) {{
    return qcom_dsi_backlight_set_level(level_q16) == 0 ? kIOReturnSuccess : kIOReturnIOError;
}}
extern "C" uint32_t sheng_power_read_mode(void) {{
    return __atomic_load_n(&sheng_power_mode, __ATOMIC_ACQUIRE);
}}
extern "C" uint32_t sheng_backlight_lpm_scale(uint32_t level) {{
    if (level == 0u || sheng_power_read_mode() != 1u) return level;
    const uint32_t scaled = (level * 4u + 2u) / 5u;
    return scaled ? scaled : 1u;
}}
// Planar IOSurface getters (_native_legacy_surface_plane_*) are bound to real V57AP IOSurface
// symbols via legacy-display-24A446-v57ap.json for DPU 9.0 VIG0 + CSC10 YUV direct scanout.
// Keep native_legacy_surface_copy_value returning nullptr (matrixSeed==transferSeed==0, safe 601/709 default).
extern "C" OSObject *native_legacy_surface_copy_value(OSObject *, const char *, uint32_t *) {{return nullptr;}}
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {{
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+{page_align_mask}ULL)&~uint64_t({page_align_mask}ULL);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={{"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"}};
    const uint64_t values[]={{width,height,stride,4,0x42475241,bytes}};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {{
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }}
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){{printf("fuxi-fb: default surface factory failed\\n");return nullptr;}}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("fuxi-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){{surface->release();return nullptr;}}
    return surface;
}}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {{
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}}
extern "C" const unsigned native_legacy_request_layout[6]={{{R['rect0']},{R['rect1']},{R['masks']},{R['options']},{R['dims']},{R['surfaces']}}};
extern "C" {{
char boot_progress_ext[8][48];
char boot_progress_ext_wide[2][112];
volatile int32_t native_keyboard_hid_stats[6];
}}
static IOLock *fuxi_apps_smmu_lock;
extern "C" bool sm8550_apps_smmu_lock(void) {{
    IOLock *lock = __atomic_load_n(&fuxi_apps_smmu_lock, __ATOMIC_ACQUIRE);
    if (!lock) {{
        IOLock *candidate = IOLockAlloc();
        if (!candidate) return false;
        if (__atomic_compare_exchange_n(&fuxi_apps_smmu_lock, &lock, candidate, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            lock = candidate;
        else
            IOLockFree(candidate);
    }}
    IOLockLock(lock);
    return true;
}}
extern "C" void sm8550_apps_smmu_unlock(void) {{IOLockUnlock(fuxi_apps_smmu_lock);}}
extern "C" void sheng_display_standby_notify(bool off) {{
    if (&qcom_dsi_backlight_display_power) qcom_dsi_backlight_display_power(!off);
}}
extern "C" bool sheng_display_standby_mmio_ready(void) {{return true;}}
extern "C" bool sheng_display_standby_wait_awake(void) {{return true;}}
extern "C" int boot_progress_prepare_scanout(void) {{return 1;}}
extern "C" void boot_progress_cancel_scanout(void) {{}}
extern "C" void boot_progress_stage(const char *) {{}}
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {{return 0;}}
extern "C" int boot_log_export_put(uint32_t,uint32_t,uint32_t,const void *,uint32_t) {{return -1;}}
extern "C" kern_return_t iokit_physical_descriptor_close_notify(IOMemoryDescriptor *,void (*)(void *),void *) {{return KERN_NOT_SUPPORTED;}}
{adreno_stubs}
{dada_stubs}''')
compile_cpp(support, OUT / 'LegacyDisplaySupport27.o')

# Generate hidden weak defaults for optional weak_import hooks in LegacyDisplayProbe.cpp
# and NativeLegacyDisplay.cpp so ld64 -static -fixup_chains never emits DYLD_CHAINED_IMPORT
# or undefined-symbol failures when SM8550/optional drivers are not linked.
import re as _re
_strong_in_support = {
    'qcom_dsi_backlight_set_level', 'sheng_backlight_set_level', 'sheng_power_mode',
    'sheng_power_read_mode', 'sheng_backlight_lpm_scale', 'native_legacy_surface_copy_value',
    'sheng_display_standby_notify', 'sheng_display_standby_mmio_ready', 'sheng_display_standby_wait_awake',
    'native_adreno_method_stats', 'native_adreno_submit_count', 'native_adreno_fence_wake',
    'native_adreno_fences', 'native_adreno_fences_detail', 'native_adreno_surface_fence',
    'native_adreno_register_display_wake', 'native_adreno_arm_display_watch',
    'native_adreno_disarm_display_watch', 'native_gpu_trace_enabled', 'native_gpu_trace_record',
    'native_legacy_panel_off', 'native_external_display_active', 'sheng_system_sleeping',
    'sheng_sched_has_active_gpu_render', 'native_gpu_power_stage', 'native_gpu_metal_stage',
    'native_gpu_probe_done', 'native_gpu_zap', 'native_gpu_dcvs', 'native_gpu_dcvs_windows',
    'native_audio_stats', 'native_audio_service', 'native_mic_stats', 'native_mic_capture',
    'native_wifi_stats', 'native_wifi_ep', 'native_wifi_mhi',
    'native_haptics_stats', 'fuxi_cpufreq_snap_line',
    'qcom_dpu9_fuxi_backend_probe', 'native_dpu9_stats', 'native_dpu9_ubwc_diag',
    'native_dpu_ubwc_companion_matches',
    'sheng_dpu_vblank_register', 'sheng_dpu_vblank_arm', 'sheng_dpu_vblank_last_abs',
    'dada_turnip_query_surface_fence', 'dada_turnip_wait_surface_phys', 'dada_turnip_take_frame_prof',
    'qcom_dsi_backlight_display_power', 'native_backlight_stats',
    'sheng_thermal_row', 'sheng_thermal_pressure_level', 'native_charger_stats',
    'dada_tsens_c0_dc', 'dada_tsens_c1_dc', 'dada_batt_temp_cc',
}
_seen_weak = set(_strong_in_support)
_weak_lines = [
    '// Auto-generated hidden weak defaults for optional board/GPU/DPU/modem hooks.',
    '#include <IOKit/IOMemoryDescriptor.h>',
    '#include <stdint.h>',
    '#include <stddef.h>',
    'struct NativeAdrenoSurfaceFenceInfo;',
    'struct FuxiH16DiagEntryMirror;',
    'extern "C" {',
]
_gop_src = DEVICE / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp'
if not _gop_src.is_file():
    _gop_src = ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp'
for _wsrc in (source, _gop_src):
    _raw_text = _wsrc.read_text()
    # Join multi-line extern "C" ... __attribute__((weak_import)); statements
    for _m in _re.finditer(r'extern\s+"C"\s+([^;{}]+?__attribute__\(\(weak_import\)\))\s*;', _raw_text, _re.S):
        _decl = ' '.join(_m.group(1).split()).replace('__attribute__((weak_import))', '').strip()
        _call = _re.match(r'^(.*?[\s*])([A-Za-z_]\w*)\s*\((.*)\)$', _decl)
        if _call and '(*' not in _decl.split(_call.group(2))[0]:
            _ret, _sym = _call.group(1).strip(), _call.group(2)
            if _sym in _seen_weak:
                continue
            _seen_weak.add(_sym)
            _body = ('' if _ret == 'void' else ' return false;' if _ret == 'bool'
                     else ' return -1;' if _ret in ('int', 'int32_t', 'IOReturn')
                     else ' return nullptr;' if _ret.endswith('*') else ' return 0;')
            _weak_lines.append(f'__attribute__((weak, visibility("hidden"))) {_decl} {{{_body} }}')
        else:
            _vm = _re.search(r'([A-Za-z_]\w*)(?:\s*\[[^\]]*\])*$', _decl)
            if not _vm or _vm.group(1) in _seen_weak:
                continue
            _seen_weak.add(_vm.group(1))
            _weak_lines.append(f'__attribute__((weak, visibility("hidden"))) {_decl};')
_weak_lines.append('}')
weak_defaults_cpp = OUT / 'LegacyWeakDefaults.cpp'
weak_defaults_cpp.write_text('\n'.join(_weak_lines) + '\n')
compile_cpp(weak_defaults_cpp, OUT / 'LegacyWeakDefaults.o', extra=['-Wno-unused-parameter'])

compile_cpp(keystore_source, OUT / 'KeyStoreProbe.o',
            extra=['-I', str(pkg), '-I', str(ROOT / 'drivers/AppleKeyStoreState')])

print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeKeyStoreEvents'], text=True), end='')
keyevents = ROOT / 'build/apple-key-store-state'
keyevents_late = keyevents / 'NativeKeyStoreEvents.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
     keyevents / 'NativeKeyStoreEvents.o', keyevents_late])

print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop = ROOT / 'build/native-gop-presenter'
gop_late = gop / 'NativeGOPPresenter.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp',
     gop / 'NativeGOPPresenter.o', gop_late])

# Build NativeAES (UniXNU drivers/SoftwareAES) against V57AP 24A446 IOCryptoAcceleratorFamily ABI
# so AppleImage4 finishes matching /defaults and IOKit goes quiet for configd/InterfaceNamer/Preferences.
AES_OUT = OUT / 'software-aes'
AES_OUT.mkdir(parents=True, exist_ok=True)
AES_ABI_PATH = Path(__file__).resolve().with_name('software-aes-24A446-v57ap.json')
aes_abi = json.loads(AES_ABI_PATH.read_text())
require(aes_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'AES fixture of the same collection')
require(int(aes_abi['instance_size'], 16) == 0x120, 'IOAESAccelerator instance size of OriginalAESABI.h')
compile_cpp(ROOT / 'drivers/SoftwareAES/NativeAES.cpp', AES_OUT / 'NativeAES.o', extra=['-DNATIVE_AES_DARWIN26=1'])
aes_raw = (AES_OUT / 'NativeAES.o').read_bytes()
aes_found = object_symbols(aes_raw)
aes_slots = [(int(t, 16), int(d, 16)) for t, d in aes_abi['slots']]
aes_pure = int(aes_abi['pure_target'], 16)
aes_bindings = {n: int(v, 16) + slide for n, v in aes_abi['bindings'].items()}
aes_vt = '__ZTV9NativeAES'
aes_family = ('19IOCryptoAccelerator', '16IOAESAccelerator')
aes_entries = object_vtable(aes_raw, aes_found, aes_vt, len(aes_slots) + 1)
require(all(aes_entries[:len(aes_slots)]) and not aes_entries[len(aes_slots)],
        f'{aes_vt}: exactly the {len(aes_slots)} IOAESAccelerator entries')
aes_own = ('__ZN9NativeAES', '__ZNK9NativeAES')
for i, (name, word) in enumerate(aes_entries[:len(aes_slots)]):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == aes_slots[i][1],
            f'{aes_vt} slot {i} ({name}) signed with the original diversity {aes_slots[i][1]:#x}')
    if name.startswith(aes_own):
        continue
    if any(c in name for c in aes_family):
        require(aes_slots[i][0] != aes_pure, f'{aes_vt} slot {i}: the abstract original slot is implemented')
        require(aes_bindings.setdefault(name, aes_slots[i][0] + slide) == aes_slots[i][0] + slide,
                f'{aes_vt} slot {i} ({name}) is the original entry')
    else:
        require(i < BASE, f'{aes_vt} slot {i} ({name}) is a kernel method within the IOService slots')
aes_used = {n for n, _, k in aes_found if k == 1 and any(c in n for c in aes_family)}
require(not (aes_used - set(aes_bindings)), f'AES imports bound to the collection: {sorted(aes_used - set(aes_bindings))}')
aes_used |= {e[0] for e in aes_entries[:len(aes_slots)] if not e[0].startswith(aes_own) and any(c in e[0] for c in aes_family)}
aes_text, aes_addresses = '.text\n.p2align 2\n', ''
for name in sorted(aes_used):
    va = aes_bindings[name]
    if name.endswith('10gMetaClassE') or name.startswith('__ZTV'):
        aes_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        aes_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        aes_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(AES_OUT / 'aes-bindings.S').write_text(aes_text)
(AES_OUT / 'aes-addresses.S').write_text(aes_addresses)
for stem in ('aes-bindings', 'aes-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', AES_OUT / (stem + '.S'), '-o', AES_OUT / (stem + '.o')])
aes_late = AES_OUT / 'NativeAES.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeAES.cpp', AES_OUT / 'NativeAES.o', aes_late])
aes_probe_source = pkg / 'SoftwareAesProbe.cpp'
compile_cpp(aes_probe_source, AES_OUT / 'SoftwareAesProbe.o')
print(f'AES: {len(aes_used)} original bindings, {aes_vt} matches the original {len(aes_slots)} diversities')

netstack_source = pkg / 'NetworkStackProbe.cpp'
compile_cpp(netstack_source, OUT / 'NetworkStackProbe.o')
netstack_late = OUT / 'NetworkStackProbe.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NetworkStackProbe.cpp',
     OUT / 'NetworkStackProbe.o', netstack_late])

cpufreq_source = pkg / 'DadaCpuFreq.cpp'
compile_cpp(cpufreq_source, OUT / 'DadaCpuFreq.o')
dpu_survey_source = pkg / 'DadaDpuSurvey.cpp'
compile_cpp(dpu_survey_source, OUT / 'DadaDpuSurvey.o')
dpu12_source = pkg / 'DadaDpu12Backend.cpp'
compile_cpp(dpu12_source, OUT / 'DadaDpu12Backend.o', extra=['-I', str(ROOT / 'drivers/GopFramebuffer')])
batt_source = pkg / 'DadaBatteryThermal.cpp'
compile_cpp(batt_source, OUT / 'DadaBatteryThermal.o')
compile_cpp(pkg / 'DadaCameraShim.cpp', OUT / 'DadaCameraShim.o', extra=['-I', str(pkg)])
compile_c(pkg / 'DadaCamera.c', OUT / 'DadaCamera.o', extra=['-Wno-unused-function', '-Wno-unused-variable', '-Wno-sign-compare', '-Wno-missing-prototypes', '-Wno-format'])
compile_c(pkg / 'DadaCameraStream.c', OUT / 'DadaCameraStream.o', extra=['-I', str(pkg), '-Wno-unused-function', '-Wno-unused-variable', '-Wno-sign-compare', '-Wno-missing-prototypes'])
compile_c(pkg / 'DadaCameraIsp.c', OUT / 'DadaCameraIsp.o', extra=['-I', str(pkg), '-Wno-unused-function', '-Wno-unused-variable', '-Wno-sign-compare', '-Wno-missing-prototypes'])
h16_dir = pkg / 'h16'
compile_c(h16_dir / 'FuxiAppleH16Abi.c', OUT / 'FuxiAppleH16Abi.o', extra=['-I', str(h16_dir), '-Wno-error', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-sign-compare', '-Wno-missing-prototypes'])
compile_cpp(h16_dir / 'FuxiAppleH16CamIn.cpp', OUT / 'FuxiAppleH16CamIn.o', extra=['-I', str(h16_dir), '-Wno-error', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-sign-compare'])
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_FuxiAppleH16CamIn.cpp',
     OUT / 'FuxiAppleH16CamIn.o', OUT / 'FuxiAppleH16CamIn.late.o'])
compile_cpp(pkg / 'DadaCameraH16Backend.cpp', OUT / 'DadaCameraH16Backend.o', extra=['-I', str(pkg), '-I', str(h16_dir), '-Wno-error', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-sign-compare'])

wifi_dir = DEVICE / 'drivers/DadaWifi'
wifi_inc = ['-I', str(wifi_dir), '-Wno-error', '-Wno-unused-function', '-Wno-unused-variable',
            '-Wno-missing-field-initializers', '-Wno-sign-compare', '-Wno-implicit-fallthrough']
wifi_objs = []
for stem in ('Sm8750Wifi.cpp', 'DadaWifiProbe.cpp', 'DadaWifiNet.cpp'):
    obj_out = OUT / (stem.replace('.cpp', '.o'))
    compile_cpp(wifi_dir / stem, obj_out, extra=wifi_inc)
    wifi_objs.append(obj_out)
for stem in ('WifiFirmware.c', 'WifiQrtr.c', 'WifiProfileFile.c', 'FatVolume.c'):
    obj_out = OUT / (stem.replace('.c', '.o'))
    compile_c(wifi_dir / stem, obj_out, extra=['-I', str(wifi_dir)])
    wifi_objs.append(obj_out)

archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, late, OUT / 'original-bindings.o', OUT / 'original-addresses.o',
     OUT / 'LegacyDisplayProbe.o', OUT / 'LegacyDisplaySupport27.o', OUT / 'LegacyWeakDefaults.o',
     OUT / 'DadaCpuFreq.o', OUT / 'DadaDpuSurvey.o', OUT / 'DadaDpu12Backend.o', OUT / 'DadaBatteryThermal.o',
     OUT / 'DadaCameraShim.o', OUT / 'DadaCamera.o', OUT / 'DadaCameraStream.o',
     OUT / 'DadaCameraIsp.o', OUT / 'FuxiAppleH16Abi.o', OUT / 'FuxiAppleH16CamIn.late.o',
     OUT / 'DadaCameraH16Backend.o', *wifi_objs,
     gop_late, OUT / 'KeyStoreProbe.o', keyevents_late,
     aes_late, AES_OUT / 'aes-bindings.o', AES_OUT / 'aes-addresses.o', AES_OUT / 'SoftwareAesProbe.o',
     netstack_late])

gop_dir = DEVICE / 'drivers/GopFramebuffer'
if not (gop_dir / 'NativeLegacyDisplay.cpp').is_file():
    gop_dir = ROOT / 'drivers/GopFramebuffer'

sources = [
    gop_dir / 'NativeLegacyDisplay.cpp',
    gop_dir / 'NativeLegacyRequest.h',
    gop_dir / 'NativeDpuBackend.h',
    gop_dir / 'NativeLatchSchedule.h',
    gop_dir / 'NativeScanReturn.h',
    gop_dir / 'NativeSnapshotPin.h',
    gop_dir / 'NativeTimedPresent.h',
    gop_dir / 'NativeGOPPresenter.cpp',
    gop_dir / 'NativeGOPWire.h',
    gop_dir / 'NativeHalfCodes.h',
    gop_dir / 'NativeGpuTrace.h',
    ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
    ROOT / 'drivers/SoftwareAES/NativeAES.cpp',
    ROOT / 'drivers/SoftwareAES/OriginalAESABI.h',
    source,
    keystore_source,
    pkg / 'AksDiagExport.h',
    aes_probe_source,
    netstack_source,
    cpufreq_source,
    pkg / 'BootLatencyTrace.h',
    ABI_PATH,
    AES_ABI_PATH,
    Path(__file__).resolve(),
]


def source_name(path):
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


(OUT / 'build-report.json').write_text(json.dumps(dict(
    page_size=PAGE_SIZE,
    source_sha256={source_name(p): sha(p) for p in sources if p.is_file()},
    generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    kernelcache_sha256=abi['kernelcache_sha256'],
    compiled_object_sha256=sha(obj),
    archive_sha256=sha(archive),
    bindings={n: hex(v) for n, v in bindings.items()},
    virtual_entries=len(slots),
    owned_entries=owned,
    inherited_native_entries=native,
    original_bindings='fixed-collection-addresses',
    original_instructions_modified=False,
), indent=2) + '\n')
print(f'Built fuxi Legacy display + KeyStore archive on V57AP {BUILD} ({PAGE_SIZE}B pages): '
      f'{len(owned)} owned, {len(native)} native, {len(bindings)} original bindings')
