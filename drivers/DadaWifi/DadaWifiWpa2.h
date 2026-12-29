// SPDX-License-Identifier: BSD-2-Clause-Patent
// Self-contained in-kernel IEEE 802.11i WPA2-PSK (CCMP-128, AKM 2) 4-Way Handshake & Group Rekey
// for Xiaomi 15 (dada) Sm8750Wifi Level 8.
// Hooks into Sm8750Wifi's internal 802.1X port contract (Sm8750WifiNet.h) so no userspace
// supplicant daemon is required: Settings -> Wi-Fi -> wifid -> SIOCSA80211 -> Sm8750Wifi -> here.
#pragma once

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <stdint.h>
#include <string.h>
#include <sys/random.h>

#include "Sm8750WifiNet.h"

extern "C" int sm8750_wifi_port_inject(const uint8_t *message, uint32_t length);

namespace dada_wpa2 {

// ----------------------------------------------------------------------------- SHA-1 & HMAC-SHA1
struct Sha1Ctx {
    uint32_t h[5];
    uint64_t total;
    uint8_t buf[64];
    uint32_t fill;
};

static inline uint32_t rol32(uint32_t v, unsigned n) { return (v << n) | (v >> (32u - n)); }

static void sha1Block(Sha1Ctx *c, const uint8_t b[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
        w[i] = (uint32_t(b[4 * i]) << 24) | (uint32_t(b[4 * i + 1]) << 16) |
               (uint32_t(b[4 * i + 2]) << 8) | uint32_t(b[4 * i + 3]);
    }
    for (int i = 16; i < 80; ++i) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = c->h[0], bb = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20)      { f = (bb & cc) | ((~bb) & d); k = 0x5A827999u; }
        else if (i < 40) { f = bb ^ cc ^ d;             k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (bb & cc) | (bb & d) | (cc & d); k = 0x8F1BBCDCu; }
        else             { f = bb ^ cc ^ d;             k = 0xCA62C1D6u; }
        uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = rol32(bb, 30); bb = a; a = t;
    }
    c->h[0] += a; c->h[1] += bb; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}

static void sha1Init(Sha1Ctx *c) {
    c->h[0] = 0x67452301u; c->h[1] = 0xEFCDAB89u; c->h[2] = 0x98BADCFEu;
    c->h[3] = 0x10325476u; c->h[4] = 0xC3D2E1F0u;
    c->total = 0; c->fill = 0;
}

static void sha1Update(Sha1Ctx *c, const uint8_t *data, size_t len) {
    c->total += len;
    while (len > 0) {
        size_t take = 64u - c->fill;
        if (take > len) take = len;
        memcpy(c->buf + c->fill, data, take);
        c->fill += uint32_t(take);
        data += take; len -= take;
        if (c->fill == 64u) { sha1Block(c, c->buf); c->fill = 0; }
    }
}

static void sha1Final(Sha1Ctx *c, uint8_t out[20]) {
    uint64_t bits = c->total * 8ULL;
    uint8_t pad = 0x80u;
    sha1Update(c, &pad, 1);
    pad = 0;
    while (c->fill != 56u) sha1Update(c, &pad, 1);
    uint8_t lenBe[8];
    for (int i = 0; i < 8; ++i) lenBe[i] = uint8_t(bits >> (56 - 8 * i));
    sha1Update(c, lenBe, 8);
    for (int i = 0; i < 5; ++i) {
        out[4 * i]     = uint8_t(c->h[i] >> 24);
        out[4 * i + 1] = uint8_t(c->h[i] >> 16);
        out[4 * i + 2] = uint8_t(c->h[i] >> 8);
        out[4 * i + 3] = uint8_t(c->h[i]);
    }
}

static void hmacSha1(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen, uint8_t out[20]) {
    uint8_t kblk[64] = {};
    if (klen > 64u) {
        Sha1Ctx sc; sha1Init(&sc); sha1Update(&sc, key, klen); sha1Final(&sc, kblk);
    } else {
        memcpy(kblk, key, klen);
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) { ipad[i] = kblk[i] ^ 0x36u; opad[i] = kblk[i] ^ 0x5cu; }
    uint8_t inner[20];
    Sha1Ctx sc;
    sha1Init(&sc); sha1Update(&sc, ipad, 64); sha1Update(&sc, msg, mlen); sha1Final(&sc, inner);
    sha1Init(&sc); sha1Update(&sc, opad, 64); sha1Update(&sc, inner, 20); sha1Final(&sc, out);
}

static void pbkdf2Sha1(const uint8_t *pass, size_t plen, const uint8_t *salt, size_t slen, uint8_t pmk[32]) {
    uint8_t saltBlk[40];
    if (slen > 32u) slen = 32u;
    memcpy(saltBlk, salt, slen);
    for (uint32_t blk = 1; blk <= 2; ++blk) {
        saltBlk[slen] = 0; saltBlk[slen + 1] = 0; saltBlk[slen + 2] = 0; saltBlk[slen + 3] = uint8_t(blk);
        uint8_t u[20], t[20];
        hmacSha1(pass, plen, saltBlk, slen + 4u, u);
        memcpy(t, u, 20);
        for (int iter = 1; iter < 4096; ++iter) {
            hmacSha1(pass, plen, u, 20, u);
            for (int j = 0; j < 20; ++j) t[j] ^= u[j];
        }
        const size_t off = (blk - 1u) * 20u;
        const size_t take = (blk == 1u) ? 20u : 12u;
        memcpy(pmk + off, t, take);
    }
}

static void prf384(const uint8_t pmk[32], const char *label, const uint8_t *data, size_t dlen, uint8_t out[48]) {
    uint8_t buf[128];
    const size_t llen = strlen(label);
    memcpy(buf, label, llen);
    buf[llen] = 0;
    memcpy(buf + llen + 1, data, dlen);
    for (uint8_t i = 0; i < 3; ++i) {
        buf[llen + 1 + dlen] = i;
        uint8_t dig[20];
        hmacSha1(pmk, 32, buf, llen + 1 + dlen + 1, dig);
        const size_t off = size_t(i) * 20u;
        const size_t take = (48u - off < 20u) ? (48u - off) : 20u;
        memcpy(out + off, dig, take);
    }
}

// ----------------------------------------------------------------------------- AES-128 Decrypt + RFC 3394 Unwrap
static const uint8_t kSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};
static const uint8_t kInvSbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

static inline uint8_t gfMul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1u) p ^= a;
        const bool hi = (a & 0x80u) != 0;
        a <<= 1;
        if (hi) a ^= 0x1bu;
        b >>= 1;
    }
    return p;
}

static void aes128KeyExpand(const uint8_t key[16], uint8_t rk[176]) {
    static const uint8_t rcon[10] = {0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
    memcpy(rk, key, 16);
    for (int i = 4; i < 44; ++i) {
        uint8_t t[4];
        memcpy(t, rk + (i - 1) * 4, 4);
        if ((i % 4) == 0) {
            uint8_t tmp = t[0];
            t[0] = kSbox[t[1]] ^ rcon[i / 4 - 1];
            t[1] = kSbox[t[2]];
            t[2] = kSbox[t[3]];
            t[3] = kSbox[tmp];
        }
        for (int j = 0; j < 4; ++j) rk[i * 4 + j] = rk[(i - 4) * 4 + j] ^ t[j];
    }
}

static void aes128DecryptBlock(const uint8_t rk[176], uint8_t s[16]) {
    auto addRk = [&](int r) { for (int i = 0; i < 16; ++i) s[i] ^= rk[r * 16 + i]; };
    addRk(10);
    for (int r = 9; r >= 0; --r) {
        uint8_t t;
        t = s[13]; s[13] = s[9];  s[9]  = s[5];  s[5]  = s[1];  s[1]  = t;
        t = s[2];  s[2]  = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[3];  s[3]  = s[7];  s[7]  = s[11]; s[11] = s[15]; s[15] = t;
        for (int i = 0; i < 16; ++i) s[i] = kInvSbox[s[i]];
        addRk(r);
        if (r > 0) {
            for (int c = 0; c < 4; ++c) {
                uint8_t a0 = s[4*c], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
                s[4*c]   = gfMul(a0,14)^gfMul(a1,11)^gfMul(a2,13)^gfMul(a3,9);
                s[4*c+1] = gfMul(a0,9) ^gfMul(a1,14)^gfMul(a2,11)^gfMul(a3,13);
                s[4*c+2] = gfMul(a0,13)^gfMul(a1,9) ^gfMul(a2,14)^gfMul(a3,11);
                s[4*c+3] = gfMul(a0,11)^gfMul(a1,13)^gfMul(a2,9) ^gfMul(a3,14);
            }
        }
    }
}

static bool aesKeyUnwrap(const uint8_t kek[16], const uint8_t *in, size_t inLen, uint8_t *out, size_t *outLen) {
    if (inLen < 24u || (inLen % 8u) != 0u || inLen - 8u > *outLen) return false;
    const size_t n = (inLen / 8u) - 1u;
    uint8_t rk[176];
    aes128KeyExpand(kek, rk);
    uint8_t a[8];
    memcpy(a, in, 8);
    memcpy(out, in + 8, n * 8u);
    for (int j = 5; j >= 0; --j) {
        for (size_t i = n; i >= 1; --i) {
            const uint64_t t = uint64_t(n) * uint64_t(j) + uint64_t(i);
            uint8_t b[16];
            memcpy(b, a, 8);
            for (int k = 0; k < 8; ++k) b[7 - k] ^= uint8_t(t >> (8 * k));
            memcpy(b + 8, out + (i - 1u) * 8u, 8);
            aes128DecryptBlock(rk, b);
            memcpy(a, b, 8);
            memcpy(out + (i - 1u) * 8u, b + 8, 8);
        }
    }
    for (int i = 0; i < 8; ++i) if (a[i] != 0xA6u) return false;
    *outLen = n * 8u;
    return true;
}

// ----------------------------------------------------------------------------- Handshake State
struct Wpa2State {
    IOLock *lock = nullptr;
    thread_call_t workCall = nullptr;
    uint8_t ssid[32] = {};
    uint8_t ssidLen = 0;
    uint8_t psk[64] = {};
    uint8_t pskLen = 0;
    uint8_t pmk[32] = {};
    bool pmkReady = false;

    uint32_t generation = 0;
    uint8_t groupCipher = 4; // 4 = CCMP-128, 2 = TKIP
    uint8_t own[6] = {};
    uint8_t bssid[6] = {};
    uint8_t staRsne[64] = {};
    uint8_t staRsneLen = 0;
    uint8_t snonce[32] = {};
    uint8_t anonce[32] = {};
    uint8_t ptk[48] = {};
    bool ptkValid = false;
    uint32_t seq = 1;

    // Pending EAPOL RX queued from Sm8750Wifi thread for worker thread processing
    uint32_t pendingGen = 0;
    uint8_t pendingPdu[1024] = {};
    uint16_t pendingLen = 0;
    bool pendingEapol = false;
};

static Wpa2State gWpa2;

static inline uint16_t getBe16(const uint8_t *p) { return uint16_t((uint16_t(p[0]) << 8) | p[1]); }
static inline void putBe16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
static inline void putLe16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
static inline void putLe32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}

static bool hexDecode32(const uint8_t *s, uint8_t out[32]) {
    auto nib = [](uint8_t c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (int i = 0; i < 32; ++i) {
        int hi = nib(s[2 * i]), lo = nib(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = uint8_t((hi << 4) | lo);
    }
    return true;
}

static void sendEapolTx(uint32_t gen, uint32_t seq, const uint8_t *pdu, uint16_t pduLen) {
    uint8_t msg[sizeof(sm8750_wifi_8021x_hdr) + sizeof(sm8750_wifi_8021x_eapol) + 512];
    if (pduLen > 512u) return;
    const uint16_t total = uint16_t(sizeof(sm8750_wifi_8021x_hdr) + sizeof(sm8750_wifi_8021x_eapol) + pduLen);
    memset(msg, 0, sizeof(sm8750_wifi_8021x_hdr) + sizeof(sm8750_wifi_8021x_eapol));
    putLe16(msg + 0, SM8750_WIFI_8021X_EAPOL_TX);
    putLe16(msg + 2, total);
    putLe32(msg + 4, seq);
    uint8_t *e = msg + sizeof(sm8750_wifi_8021x_hdr);
    putLe32(e + 0, gen);
    putLe16(e + 10, pduLen);
    memcpy(e + sizeof(sm8750_wifi_8021x_eapol), pdu, pduLen);
    (void)sm8750_wifi_port_inject(msg, total);
}

static void sendKey(uint32_t gen, uint32_t seq, uint8_t pairwise, uint8_t index,
                    uint8_t cipher, const uint8_t *key, uint8_t keyLen, const uint8_t *rsc) {
    uint8_t msg[sizeof(sm8750_wifi_8021x_hdr) + sizeof(sm8750_wifi_8021x_key)] = {};
    const uint16_t total = sizeof(msg);
    putLe16(msg + 0, SM8750_WIFI_8021X_KEY);
    putLe16(msg + 2, total);
    putLe32(msg + 4, seq);
    auto *k = reinterpret_cast<sm8750_wifi_8021x_key *>(msg + sizeof(sm8750_wifi_8021x_hdr));
    k->generation = gen;
    k->group = pairwise ? 0u : 1u;
    k->index = index;
    k->cipher = cipher;
    k->key_len = keyLen;
    memcpy(k->key, key, keyLen);
    if (rsc) {
        uint64_t rscVal = 0;
        memcpy(&rscVal, rsc, 8);
        k->rsc = rscVal;
    }
    (void)sm8750_wifi_port_inject(msg, total);
}

static void sendAuthorize(uint32_t gen, uint32_t seq) {
    uint8_t msg[sizeof(sm8750_wifi_8021x_hdr) + sizeof(sm8750_wifi_8021x_request)] = {};
    const uint16_t total = sizeof(msg);
    putLe16(msg + 0, SM8750_WIFI_8021X_AUTHORIZE);
    putLe16(msg + 2, total);
    putLe32(msg + 4, seq);
    auto *r = reinterpret_cast<sm8750_wifi_8021x_request *>(msg + sizeof(sm8750_wifi_8021x_hdr));
    r->generation = gen;
    (void)sm8750_wifi_port_inject(msg, total);
}

static void wpa2Worker(thread_call_param_t, thread_call_param_t) {
    if (!gWpa2.lock) return;
    IOLockLock(gWpa2.lock);
    if (!gWpa2.pmkReady && gWpa2.ssidLen > 0 && gWpa2.pskLen > 0) {
        uint8_t pass[64], ssid[32];
        const uint8_t plen = gWpa2.pskLen, slen = gWpa2.ssidLen;
        memcpy(pass, gWpa2.psk, plen);
        memcpy(ssid, gWpa2.ssid, slen);
        IOLockUnlock(gWpa2.lock);
        uint8_t pmk[32];
        if (plen == 64u && hexDecode32(pass, pmk)) {
            // raw 64-hex PMK
        } else {
            pbkdf2Sha1(pass, plen, ssid, slen, pmk);
        }
        IOLockLock(gWpa2.lock);
        memcpy(gWpa2.pmk, pmk, 32);
        gWpa2.pmkReady = true;
    }

    if (!gWpa2.pendingEapol) {
        IOLockUnlock(gWpa2.lock);
        return;
    }
    uint8_t pdu[1024];
    const uint16_t pduLen = gWpa2.pendingLen;
    const uint32_t gen = gWpa2.pendingGen;
    memcpy(pdu, gWpa2.pendingPdu, pduLen);
    gWpa2.pendingEapol = false;

    if (!gWpa2.pmkReady || gen != gWpa2.generation || pduLen < 99u || pdu[1] != 3u || pdu[4] != 2u) {
        IOLockUnlock(gWpa2.lock);
        return;
    }

    const uint16_t keyInfo = getBe16(pdu + 5);
    const bool pairwise = (keyInfo & (1u << 3)) != 0;
    const bool install  = (keyInfo & (1u << 6)) != 0;
    const bool ack      = (keyInfo & (1u << 7)) != 0;
    const bool micSet   = (keyInfo & (1u << 8)) != 0;
    const bool secure   = (keyInfo & (1u << 9)) != 0;
    const uint16_t keyDataLen = getBe16(pdu + 97);
    if (99u + keyDataLen > pduLen) {
        IOLockUnlock(gWpa2.lock);
        return;
    }

    if (pairwise && ack && !micSet) {
        // ---- Message 1 of 4 ----
        memcpy(gWpa2.anonce, pdu + 17, 32);
        read_random(gWpa2.snonce, 32);
        uint8_t seed[76];
        const bool ownFirst = memcmp(gWpa2.own, gWpa2.bssid, 6) < 0;
        memcpy(seed + 0,  ownFirst ? gWpa2.own : gWpa2.bssid, 6);
        memcpy(seed + 6,  ownFirst ? gWpa2.bssid : gWpa2.own, 6);
        const bool snFirst = memcmp(gWpa2.snonce, gWpa2.anonce, 32) < 0;
        memcpy(seed + 12, snFirst ? gWpa2.snonce : gWpa2.anonce, 32);
        memcpy(seed + 44, snFirst ? gWpa2.anonce : gWpa2.snonce, 32);
        prf384(gWpa2.pmk, "Pairwise key expansion", seed, 76, gWpa2.ptk);
        gWpa2.ptkValid = true;

        uint8_t m2[256] = {};
        const uint16_t rsneLen = gWpa2.staRsneLen;
        const uint16_t m2Len = uint16_t(99u + rsneLen);
        m2[0] = 1u; m2[1] = 3u; putBe16(m2 + 2, uint16_t(m2Len - 4u));
        m2[4] = 2u; putBe16(m2 + 5, 0x010au); putBe16(m2 + 7, 0u);
        memcpy(m2 + 9, pdu + 9, 8);       // replay counter
        memcpy(m2 + 17, gWpa2.snonce, 32);
        putBe16(m2 + 97, rsneLen);
        if (rsneLen) memcpy(m2 + 99, gWpa2.staRsne, rsneLen);
        uint8_t mic[20];
        hmacSha1(gWpa2.ptk, 16, m2, m2Len, mic);
        memcpy(m2 + 81, mic, 16);
        const uint32_t seq = gWpa2.seq++;
        IOLockUnlock(gWpa2.lock);
        printf("[dada-wpa2] M1 -> sending M2 (gen=%u len=%u)\n", gen, m2Len);
        sendEapolTx(gen, seq, m2, m2Len);
        return;
    }

    if (pairwise && ack && micSet && install && secure && gWpa2.ptkValid) {
        // ---- Message 3 of 4 ----
        uint8_t check[1024];
        memcpy(check, pdu, pduLen);
        memset(check + 81, 0, 16);
        uint8_t expectMic[20];
        hmacSha1(gWpa2.ptk, 16, check, pduLen, expectMic);
        if (memcmp(expectMic, pdu + 81, 16) != 0) {
            IOLockUnlock(gWpa2.lock);
            printf("[dada-wpa2] M3 MIC mismatch (gen=%u)\n", gen);
            return;
        }
        uint8_t unwrapped[512];
        size_t ulen = sizeof(unwrapped);
        bool haveGtk = false;
        uint8_t gtk[32] = {};
        uint8_t gtkLen = 16;
        uint8_t gtkCipher = (gWpa2.groupCipher == 2u) ? 2u : 4u;
        uint8_t gtkIdx = 1;
        if (keyDataLen >= 24u && aesKeyUnwrap(gWpa2.ptk + 16, pdu + 99, keyDataLen, unwrapped, &ulen)) {
            for (size_t i = 0; i + 2 <= ulen; ) {
                const uint8_t id = unwrapped[i], l = unwrapped[i + 1];
                if (id == 0xdd && l >= 22u && i + 2u + l <= ulen &&
                    unwrapped[i + 2] == 0x00 && unwrapped[i + 3] == 0x0f &&
                    unwrapped[i + 4] == 0xac && unwrapped[i + 5] == 0x01) {
                    gtkIdx = unwrapped[i + 6] & 0x03u;
                    const uint8_t kbytes = uint8_t(l - 6u);
                    if (kbytes >= 32u && gtkCipher == 2u) {
                        gtkLen = 32u;
                    } else if (kbytes >= 32u) {
                        gtkCipher = 2u;
                        gtkLen = 32u;
                    } else {
                        gtkCipher = 4u;
                        gtkLen = 16u;
                    }
                    memcpy(gtk, unwrapped + i + 8, gtkLen);
                    haveGtk = true;
                    break;
                }
                if (id == 0xdd && l == 0) break;
                i += 2u + l;
            }
        }
        uint8_t m4[99] = {};
        m4[0] = 1u; m4[1] = 3u; putBe16(m4 + 2, 95u);
        m4[4] = 2u; putBe16(m4 + 5, 0x030au); putBe16(m4 + 7, 0u);
        memcpy(m4 + 9, pdu + 9, 8);
        uint8_t mic[20];
        hmacSha1(gWpa2.ptk, 16, m4, 99, mic);
        memcpy(m4 + 81, mic, 16);

        uint8_t tk[16], rsc[8];
        memcpy(tk, gWpa2.ptk + 32, 16);
        memcpy(rsc, pdu + 65, 8);
        const uint32_t s1 = gWpa2.seq++, s2 = gWpa2.seq++, s3 = gWpa2.seq++, s4 = gWpa2.seq++;
        IOLockUnlock(gWpa2.lock);
        printf("[dada-wpa2] M3 OK -> M4 + PTK + GTK(have=%u idx=%u cip=%u len=%u) + AUTHORIZE (gen=%u)\n",
               haveGtk ? 1u : 0u, gtkIdx, gtkCipher, gtkLen, gen);
        sendEapolTx(gen, s1, m4, 99);
        sendKey(gen, s2, 1u, 0u, 4u, tk, 16u, nullptr);
        if (haveGtk) sendKey(gen, s3, 0u, gtkIdx, gtkCipher, gtk, gtkLen, rsc);
        sendAuthorize(gen, s4);
        return;
    }

    if (!pairwise && ack && micSet && secure && gWpa2.ptkValid) {
        // ---- Group Key Rekey M1 -> M2 ----
        uint8_t check[1024];
        memcpy(check, pdu, pduLen);
        memset(check + 81, 0, 16);
        uint8_t expectMic[20];
        hmacSha1(gWpa2.ptk, 16, check, pduLen, expectMic);
        if (memcmp(expectMic, pdu + 81, 16) != 0) {
            IOLockUnlock(gWpa2.lock);
            return;
        }
        uint8_t unwrapped[512];
        size_t ulen = sizeof(unwrapped);
        bool haveGtk = false;
        uint8_t gtk[32] = {};
        uint8_t gtkLen = 16;
        uint8_t gtkCipher = (gWpa2.groupCipher == 2u) ? 2u : 4u;
        uint8_t gtkIdx = 1;
        if (keyDataLen >= 24u && aesKeyUnwrap(gWpa2.ptk + 16, pdu + 99, keyDataLen, unwrapped, &ulen)) {
            for (size_t i = 0; i + 2 <= ulen; ) {
                const uint8_t id = unwrapped[i], l = unwrapped[i + 1];
                if (id == 0xdd && l >= 22u && i + 2u + l <= ulen &&
                    unwrapped[i + 2] == 0x00 && unwrapped[i + 3] == 0x0f &&
                    unwrapped[i + 4] == 0xac && unwrapped[i + 5] == 0x01) {
                    gtkIdx = unwrapped[i + 6] & 0x03u;
                    const uint8_t kbytes = uint8_t(l - 6u);
                    if (kbytes >= 32u) {
                        gtkCipher = 2u;
                        gtkLen = 32u;
                    } else {
                        gtkCipher = 4u;
                        gtkLen = 16u;
                    }
                    memcpy(gtk, unwrapped + i + 8, gtkLen);
                    haveGtk = true;
                    break;
                }
                i += 2u + l;
            }
        }
        uint8_t gm2[99] = {};
        gm2[0] = 1u; gm2[1] = 3u; putBe16(gm2 + 2, 95u);
        gm2[4] = 2u; putBe16(gm2 + 5, 0x0302u); putBe16(gm2 + 7, 0u);
        memcpy(gm2 + 9, pdu + 9, 8);
        uint8_t mic[20];
        hmacSha1(gWpa2.ptk, 16, gm2, 99, mic);
        memcpy(gm2 + 81, mic, 16);
        uint8_t rsc[8];
        memcpy(rsc, pdu + 65, 8);
        const uint32_t s1 = gWpa2.seq++, s2 = gWpa2.seq++;
        IOLockUnlock(gWpa2.lock);
        sendEapolTx(gen, s1, gm2, 99);
        if (haveGtk) sendKey(gen, s2, 0u, gtkIdx, gtkCipher, gtk, gtkLen, rsc);
        return;
    }

    IOLockUnlock(gWpa2.lock);
}

static inline void ensureInit() {
    if (!gWpa2.lock) gWpa2.lock = IOLockAlloc();
    if (!gWpa2.workCall) gWpa2.workCall = thread_call_allocate(wpa2Worker, nullptr);
}

static inline bool onPortMessage(const uint8_t *msg, uint32_t len) {
    if (!msg || len < sizeof(sm8750_wifi_8021x_hdr)) return false;
    ensureInit();
    if (!gWpa2.lock || !gWpa2.workCall) return false;
    const auto *hdr = reinterpret_cast<const sm8750_wifi_8021x_hdr *>(msg);
    const uint8_t *body = msg + sizeof(sm8750_wifi_8021x_hdr);
    const uint32_t blen = len - sizeof(sm8750_wifi_8021x_hdr);

    IOLockLock(gWpa2.lock);
    bool kick = false;
    if (hdr->type == SM8750_WIFI_8021X_PROFILE && blen >= sizeof(sm8750_wifi_8021x_profile)) {
        const auto *p = reinterpret_cast<const sm8750_wifi_8021x_profile *>(body);
        gWpa2.ssidLen = (p->ssid_len <= 32u) ? p->ssid_len : 32u;
        memcpy(gWpa2.ssid, p->ssid, gWpa2.ssidLen);
        gWpa2.pskLen = (p->psk_len <= 64u) ? p->psk_len : 64u;
        memcpy(gWpa2.psk, p->psk, gWpa2.pskLen);
        gWpa2.pmkReady = false;
        kick = (gWpa2.ssidLen > 0 && gWpa2.pskLen > 0);
    } else if (hdr->type == SM8750_WIFI_8021X_LINK && blen >= sizeof(sm8750_wifi_8021x_link)) {
        const auto *l = reinterpret_cast<const sm8750_wifi_8021x_link *>(body);
        gWpa2.generation = l->generation;
        gWpa2.groupCipher = (l->group == 2u) ? 2u : 4u;
        memcpy(gWpa2.own, l->own, 6);
        memcpy(gWpa2.bssid, l->bssid, 6);
        gWpa2.staRsneLen = (l->own_rsn_len <= 64u) ? l->own_rsn_len : 64u;
        memcpy(gWpa2.staRsne, l->own_rsn, gWpa2.staRsneLen);
        if (l->state != SM8750_WIFI_8021X_STATE_AUTHORIZED) gWpa2.ptkValid = false;
    } else if (hdr->type == SM8750_WIFI_8021X_EAPOL_RX && blen > sizeof(sm8750_wifi_8021x_eapol)) {
        const auto *e = reinterpret_cast<const sm8750_wifi_8021x_eapol *>(body);
        const uint16_t plen = e->pdu_len;
        if (plen <= sizeof(gWpa2.pendingPdu) && sizeof(sm8750_wifi_8021x_eapol) + plen <= blen) {
            gWpa2.pendingGen = e->generation;
            gWpa2.pendingLen = plen;
            memcpy(gWpa2.pendingPdu, body + sizeof(sm8750_wifi_8021x_eapol), plen);
            gWpa2.pendingEapol = true;
            kick = true;
        }
    }
    IOLockUnlock(gWpa2.lock);
    if (kick) thread_call_enter(gWpa2.workCall);
    return true;
}

} // namespace dada_wpa2
