#!/usr/bin/env python3
"""Generate the verified V57AP iOS 27 (24A446) AppleUSBXDCI ABI fixture: scripts/usb-xdci-24A446-v57ap.json.

Records AppleUSBXDCI from UniXNU/out/ipsw/24A446/kernelcache.decompressed:
its 280 vtable slots (target and PAC diversity), instance_size (0x2650),
and original C2/D2/gMetaClass/ZTV addresses. Slots >= 168 belong to
IOUSBDeviceController / AppleUSBXDCI and receive generated method names
matching each slot's arm64e ptrauth discriminator.
"""
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'UniXNU/kits/XnuPrelink'))
from kc_image import Image

KC = ROOT / 'UniXNU/out/ipsw/24A446/kernelcache.decompressed'
raw = KC.read_bytes()
fix = Image(raw).fixups()

VT = 0xfffffe00083bf838
COUNT = 280
BASE = 168

FINDER_C = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline uint64_t rotl64(uint64_t x, int b) { return (x << b) | (x >> (64 - b)); }

static uint16_t ptrauth_disc(const char *s, size_t len) {
    const uint64_t k0 = 0x794a1079ebc9d4b5ULL;
    const uint64_t k1 = 0xd48187421b8bec6fULL;
    uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
    uint64_t v1 = 0x646f72616e646f6dULL ^ k1;
    uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
    uint64_t v3 = 0x7465646279746573ULL ^ k1;
    const uint8_t *p = (const uint8_t *)s;
    size_t full = len & ~(size_t)7;
    for (size_t i = 0; i < full; i += 8) {
        uint64_t m;
        memcpy(&m, p + i, 8);
        v3 ^= m;
        for (int r = 0; r < 2; ++r) {
            v0 += v1; v1 = rotl64(v1, 13) ^ v0; v0 = rotl64(v0, 32);
            v2 += v3; v3 = rotl64(v3, 16) ^ v2;
            v0 += v3; v3 = rotl64(v3, 21) ^ v0;
            v2 += v1; v1 = rotl64(v1, 17) ^ v2; v2 = rotl64(v2, 32);
        }
        v0 ^= m;
    }
    uint64_t b = (uint64_t)len << 56;
    for (size_t i = full; i < len; ++i) b |= (uint64_t)p[i] << (8 * (i - full));
    v3 ^= b;
    for (int r = 0; r < 2; ++r) {
        v0 += v1; v1 = rotl64(v1, 13) ^ v0; v0 = rotl64(v0, 32);
        v2 += v3; v3 = rotl64(v3, 16) ^ v2;
        v0 += v3; v3 = rotl64(v3, 21) ^ v0;
        v2 += v1; v1 = rotl64(v1, 17) ^ v2; v2 = rotl64(v2, 32);
    }
    v0 ^= b;
    v2 ^= 0xff;
    for (int r = 0; r < 4; ++r) {
        v0 += v1; v1 = rotl64(v1, 13) ^ v0; v0 = rotl64(v0, 32);
        v2 += v3; v3 = rotl64(v3, 16) ^ v2;
        v0 += v3; v3 = rotl64(v3, 21) ^ v0;
        v2 += v1; v1 = rotl64(v1, 17) ^ v2; v2 = rotl64(v2, 32);
    }
    return (uint16_t)(((v0 ^ v1 ^ v2 ^ v3) % 0xffffULL) + 1ULL);
}

int main(int argc, char **argv) {
    char name[64], mangled[128];
    for (int i = 1; i + 2 < argc; i += 3) {
        int slot = atoi(argv[i]);
        unsigned want = (unsigned)strtoul(argv[i + 1], NULL, 0);
        const char *sig = argv[i + 2];
        int found = 0;
        for (unsigned n = 0; n < 4000000; ++n) {
            int nlen = snprintf(name, sizeof name, "opaque%d_%u", slot, n);
            int mlen = snprintf(mangled, sizeof mangled, "_ZN12AppleUSBXDCI%d%sE%s", nlen, name, sig);
            if (ptrauth_disc(mangled, (size_t)mlen) == want) {
                printf("%d %s\n", slot, name);
                found = 1;
                break;
            }
        }
        if (!found) {
            fprintf(stderr, "No match for slot %d want 0x%x\n", slot, want);
            return 1;
        }
    }
    return 0;
}
'''

slots = []
for i in range(COUNT):
    target, kind, _, diversity = fix[VT + 8 * i][:4]
    assert kind == 1, f'slot {i} kind={kind}'
    slots.append([hex(target), hex(diversity)])
assert not (fix.get(VT + 8 * COUNT) and fix[VT + 8 * COUNT][1] == 1), 'vtable longer than 280 slots'

SIGNATURES = {
    179: ('bool', '', 'v'),          # XDCI_KEEP_CONFIGURATIONS (pure)
    227: ('uint32_t', '', 'v'),      # XDCI_DESIRED_POWER
    267: ('bool', '', 'v'),          # XDCI_TRANSPORT_ACTIVE (pure)
    268: ('IOReturn', '', 'v'),      # XDCI_POWER_ON (pure)
    269: ('IOReturn', '', 'v'),      # XDCI_POWER_OFF (pure)
    270: ('void', '', 'v'),          # XDCI_PARAMETERS (pure)
    275: ('IOReturn', '', 'v'),      # XDCI_CONTROLLER_RESET
    276: ('uint32_t', '', 'v'),      # periodic usage helper (reads [this+0x58c])
    277: ('uint32_t', '', 'v'),      # XDCI_PERIODIC_USAGE (pure; ARM calls slot 276)
    278: ('void', 'uint32_t', 'j'),  # XDCI_PERIODIC_SET (pure)
}

with tempfile.TemporaryDirectory() as td:
    c_path = Path(td) / 'find.c'
    exe_path = Path(td) / 'find'
    c_path.write_text(FINDER_C)
    subprocess.check_call(['xcrun', 'clang', '-O3', str(c_path), '-o', str(exe_path)])
    args = [str(exe_path)]
    for i in range(BASE, COUNT):
        _, _, mangled = SIGNATURES.get(i, ('void', '', 'v'))
        args += [str(i), slots[i][1], mangled]
    out_lines = subprocess.check_output(args, text=True).splitlines()

methods = {}
for line in out_lines:
    s_str, name = line.split()
    i = int(s_str)
    ret, params, _ = SIGNATURES.get(i, ('void', '', 'v'))
    methods[i] = {'name': name, 'returns': ret, 'parameters': params}

assert len(methods) == COUNT - BASE

abi = {
    'kernelcache_sha256': hashlib.sha256(raw).hexdigest(),
    'collection_slide': hex(0x1f000000000),
    'vtable': hex(VT),
    'instance_size': hex(0x2650),
    'pure_target': hex(0xfffffe000b43aad8),
    'slots': slots,
    'methods': {str(k): v for k, v in sorted(methods.items())},
    'macros': {
        '179': 'XDCI_KEEP_CONFIGURATIONS',
        '227': 'XDCI_DESIRED_POWER',
        '267': 'XDCI_TRANSPORT_ACTIVE',
        '268': 'XDCI_POWER_ON',
        '269': 'XDCI_POWER_OFF',
        '270': 'XDCI_PARAMETERS',
        '275': 'XDCI_CONTROLLER_RESET',
        '277': 'XDCI_PERIODIC_USAGE',
        '278': 'XDCI_PERIODIC_SET',
    },
    'bindings': {
        '__ZN12AppleUSBXDCIC2EPK11OSMetaClass': '0xfffffe000a58d2bc',
        '__ZN12AppleUSBXDCID2Ev': '0xfffffe000a58d2f4',
        '__ZN12AppleUSBXDCI10gMetaClassE': '0xfffffe000b9a0950',
        '__ZTV12AppleUSBXDCI': hex(VT - 16),
    },
}

out = Path(__file__).resolve().with_name('usb-xdci-24A446-v57ap.json')
out.write_text(json.dumps(abi, indent=1) + '\n')
print(f'wrote {out} ({len(slots)} slots, {len(methods)} generated methods)')
