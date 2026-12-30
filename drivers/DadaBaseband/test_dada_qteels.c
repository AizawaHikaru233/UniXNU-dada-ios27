/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit test for DadaQteelsProto.h (ASan/UBSan). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "DadaQteelsProto.h"

int main(void) {
    /* 1. Build a valid qteels_v01 REQ (msg 0x0020) with TLVs 0x01, 0x02, 0x03, 0x04 */
    const uint8_t payload[6] = { 0xde, 0xad, 0xbe, 0xef, 0x11, 0x18 };
    uint8_t req[64] = {};
    req[0] = 0x00; /* QMI_REQUEST */
    dada_qteels_wr16(req + 1, 0x0042); /* qmi_txn */
    dada_qteels_wr16(req + 3, DADA_QTEELS_REQ_MSG_0);
    size_t p = 7;
    /* TLV 0x01: u32 param */
    req[p++] = 0x01; dada_qteels_wr16(req + p, 4); p += 2; dada_qteels_wr32(req + p, 1); p += 4;
    /* TLV 0x02: u16 transaction_id = 0x1234 */
    req[p++] = 0x02; dada_qteels_wr16(req + p, 2); p += 2; dada_qteels_wr16(req + p, 0x1234); p += 2;
    /* TLV 0x03: u8 is_secure = 1 */
    req[p++] = 0x03; dada_qteels_wr16(req + p, 1); p += 2; req[p++] = 1;
    /* TLV 0x04: [u16 len=6][payload] */
    req[p++] = 0x04; dada_qteels_wr16(req + p, 2 + sizeof(payload)); p += 2;
    dada_qteels_wr16(req + p, sizeof(payload)); p += 2;
    memcpy(req + p, payload, sizeof(payload)); p += sizeof(payload);
    dada_qteels_wr16(req + 5, (uint16_t)(p - 7));

    struct dada_qteels_req parsed = {};
    assert(dada_qteels_parse_req(req, p, &parsed));
    assert(parsed.qmi_txn == 0x0042);
    assert(parsed.msg_id == DADA_QTEELS_REQ_MSG_0);
    assert(parsed.transaction_id == 0x1234);
    assert(parsed.is_secure == 1);
    assert(parsed.data_len == sizeof(payload));
    assert(memcmp(parsed.data, payload, sizeof(payload)) == 0);

    /* Reject truncated / wrong flags / oversized */
    assert(!dada_qteels_parse_req(req, p - 1, &parsed));
    req[0] = 0x02;
    assert(!dada_qteels_parse_req(req, p, &parsed));

    /* 2. Encode RESP and verify TLVs */
    uint8_t rsp[32] = {};
    size_t rlen = dada_qteels_encode_resp(rsp, sizeof(rsp), 0x0042, DADA_QTEELS_REQ_MSG_0, 0);
    assert(rlen == 21);
    assert(rsp[0] == 0x02);
    assert(dada_qteels_rd16(rsp + 1) == 0x0042);
    assert(dada_qteels_rd16(rsp + 3) == DADA_QTEELS_REQ_MSG_0);
    assert(dada_qteels_rd16(rsp + 5) == 14);
    uint16_t tl = 0;
    const uint8_t *v2 = dada_qteels_find_tlv(rsp + 7, 14, 0x02, &tl);
    assert(v2 && tl == 4 && dada_qteels_rd16(v2) == 0 && dada_qteels_rd16(v2 + 2) == 0);
    const uint8_t *v10 = dada_qteels_find_tlv(rsp + 7, 14, 0x10, &tl);
    assert(v10 && tl == 4 && v10[0] == 0);

    /* 3. Encode IND and verify round-trip TLVs */
    const uint8_t ans[4] = { 0xaa, 0xbb, 0xcc, 0xdd };
    uint8_t ind[128] = {};
    size_t ilen = dada_qteels_encode_ind(ind, sizeof(ind), 7, 0, 0x1234, 1, ans, sizeof(ans));
    assert(ilen == 7 + 7 + 5 + 4 + (5 + sizeof(ans)));
    assert(ind[0] == 0x04);
    assert(dada_qteels_rd16(ind + 1) == 7);
    assert(dada_qteels_rd16(ind + 3) == DADA_QTEELS_IND_MSG);
    const uint8_t *it4 = dada_qteels_find_tlv(ind + 7, ilen - 7, 0x04, &tl);
    assert(it4 && tl == 2 + sizeof(ans));
    assert(dada_qteels_rd16(it4) == sizeof(ans));
    assert(memcmp(it4 + 2, ans, sizeof(ans)) == 0);

    printf("test_dada_qteels: PASS\n");
    return 0;
}
