/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C wire-protocol helpers for QRTR qteels_v01 (QMI service 0x0423 / 1059,
 * version 1, instance 0) used by SM8750 MPSS Smart Transmit (FID 1118).
 *
 * Host-testable with zero kernel dependencies.
 */
#ifndef DADA_QTEELS_PROTO_H
#define DADA_QTEELS_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define DADA_QMI_SVC_QTEELS       0x0423u /* 1059 */
#define DADA_QTEELS_REQ_MSG_0     0x0020u
#define DADA_QTEELS_REQ_MSG_1     0x0021u
#define DADA_QTEELS_IND_MSG       0x0020u
#define DADA_QTEELS_MAX_DATA      1024u

struct dada_qteels_req {
    uint16_t qmi_txn;
    uint16_t msg_id;
    uint16_t transaction_id;
    uint8_t is_secure;
    uint16_t data_len;
    const uint8_t *data;
};

static inline uint16_t dada_qteels_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline void dada_qteels_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)(v >> 8);
}

static inline void dada_qteels_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline const uint8_t *dada_qteels_find_tlv(const uint8_t *tlvs, size_t len,
                                                  uint8_t type, uint16_t *out_len) {
    size_t pos = 0;
    while (pos + 3u <= len) {
        const uint8_t t = tlvs[pos];
        const uint16_t l = dada_qteels_rd16(tlvs + pos + 1u);
        if (pos + 3u + l > len) return NULL;
        if (t == type) {
            if (out_len) *out_len = l;
            return tlvs + pos + 3u;
        }
        pos += 3u + l;
    }
    return NULL;
}

static inline bool dada_qteels_parse_req(const uint8_t *pkt, size_t len,
                                         struct dada_qteels_req *out) {
    if (!pkt || !out || len < 7u || pkt[0] != 0x00u) return false;
    const uint16_t txn = dada_qteels_rd16(pkt + 1u);
    const uint16_t msg = dada_qteels_rd16(pkt + 3u);
    const uint16_t tlv_len = dada_qteels_rd16(pkt + 5u);
    if (7u + tlv_len > len) return false;

    out->qmi_txn = txn;
    out->msg_id = msg;
    out->transaction_id = 0;
    out->is_secure = 0;
    out->data_len = 0;
    out->data = NULL;

    if (msg != DADA_QTEELS_REQ_MSG_0 && msg != DADA_QTEELS_REQ_MSG_1) return false;

    const uint8_t *tlvs = pkt + 7u;
    uint16_t l_tid = 0, l_sec = 0, l_dat = 0;
    const uint8_t *v_tid = dada_qteels_find_tlv(tlvs, tlv_len, 0x02u, &l_tid);
    const uint8_t *v_sec = dada_qteels_find_tlv(tlvs, tlv_len, 0x03u, &l_sec);
    const uint8_t *v_dat = dada_qteels_find_tlv(tlvs, tlv_len, 0x04u, &l_dat);
    if (!v_tid || l_tid < 2u || !v_sec || l_sec < 1u || !v_dat || l_dat < 2u) return false;

    const uint16_t dlen = dada_qteels_rd16(v_dat);
    if (dlen > DADA_QTEELS_MAX_DATA || (size_t)dlen + 2u > l_dat) return false;

    out->transaction_id = dada_qteels_rd16(v_tid);
    out->is_secure = v_sec[0];
    out->data_len = dlen;
    out->data = v_dat + 2u;
    return true;
}

/* Encode QMI RESP (flags=0x02): TLV 0x02 (result=0,error=0) + TLV 0x10 (u32 status). */
static inline size_t dada_qteels_encode_resp(uint8_t *out, size_t cap,
                                             uint16_t qmi_txn, uint16_t msg_id,
                                             uint32_t status) {
    /* 7-byte QMI header + 7-byte TLV 0x02 + 7-byte TLV 0x10 = 21 bytes */
    if (!out || cap < 21u) return 0;
    out[0] = 0x02u; /* QMI_RESPONSE */
    dada_qteels_wr16(out + 1u, qmi_txn);
    dada_qteels_wr16(out + 3u, msg_id);
    dada_qteels_wr16(out + 5u, 14u);
    /* TLV 0x02: qmi_response_type_v01 { u16 result=0, u16 error=0 } */
    out[7] = 0x02u;
    dada_qteels_wr16(out + 8u, 4u);
    dada_qteels_wr16(out + 10u, 0u);
    dada_qteels_wr16(out + 12u, 0u);
    /* TLV 0x10: u32 status */
    out[14] = 0x10u;
    dada_qteels_wr16(out + 15u, 4u);
    dada_qteels_wr32(out + 17u, status);
    return 21u;
}

/* Encode QMI IND (flags=0x04, msg=0x0020):
 *   TLV 0x01: u32 status
 *   TLV 0x02: u16 transaction_id
 *   TLV 0x03: u8  is_secure
 *   TLV 0x04: [u16 data_len LE][u8 data[data_len]] */
static inline size_t dada_qteels_encode_ind(uint8_t *out, size_t cap,
                                            uint16_t ind_txn, uint32_t status,
                                            uint16_t transaction_id, uint8_t is_secure,
                                            const uint8_t *data, size_t data_len) {
    if (!out || data_len > DADA_QTEELS_MAX_DATA) return 0;
    const size_t tlv_bytes = 7u + 5u + 4u + (5u + data_len);
    const size_t total = 7u + tlv_bytes;
    if (total > cap) return 0;

    out[0] = 0x04u; /* QMI_INDICATION */
    dada_qteels_wr16(out + 1u, ind_txn);
    dada_qteels_wr16(out + 3u, DADA_QTEELS_IND_MSG);
    dada_qteels_wr16(out + 5u, (uint16_t)tlv_bytes);

    size_t pos = 7u;
    out[pos] = 0x01u;
    dada_qteels_wr16(out + pos + 1u, 4u);
    dada_qteels_wr32(out + pos + 3u, status);
    pos += 7u;

    out[pos] = 0x02u;
    dada_qteels_wr16(out + pos + 1u, 2u);
    dada_qteels_wr16(out + pos + 3u, transaction_id);
    pos += 5u;

    out[pos] = 0x03u;
    dada_qteels_wr16(out + pos + 1u, 1u);
    out[pos + 3u] = is_secure;
    pos += 4u;

    out[pos] = 0x04u;
    dada_qteels_wr16(out + pos + 1u, (uint16_t)(2u + data_len));
    dada_qteels_wr16(out + pos + 3u, (uint16_t)data_len);
    if (data_len > 0u && data) {
        memcpy(out + pos + 5u, data, data_len);
    }
    return total;
}

#endif /* DADA_QTEELS_PROTO_H */
