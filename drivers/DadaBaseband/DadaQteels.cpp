/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi 15 (dada / SM8750) APPS-side QRTR QMI server for qteels_v01
 * (service 0x0423 / 1059, version 1, instance 0).
 *
 * Receives MPSS Smart Transmit (FID 1118) license verification requests on
 * the MPSS worker thread, replies synchronously with QMI RESP (0x02/0x10),
 * runs CPFM (UID 119) via DadaQtee on a dedicated kernel worker thread, and
 * queues async QMI IND (0x0020) back to the MPSS worker thread via TX ring.
 */
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <string.h>

#include "DadaQtee.h"
#include "DadaQteelsProto.h"

extern "C" {
void xigua_baseband_tx_kick(void) __attribute__((weak_import));
}

namespace {

constexpr uint32_t kReqQueueDepth = 8u;
constexpr uint32_t kTxQueueDepth  = 8u;
constexpr size_t   kMaxIndPkt     = 1280u;

struct ReqItem {
    bool used;
    uint32_t from_node;
    uint32_t from_port;
    uint16_t transaction_id;
    uint8_t is_secure;
    uint16_t req_len;
    uint8_t req_data[DADA_QTEELS_MAX_DATA];
};

struct TxItem {
    bool used;
    uint32_t to_node;
    uint32_t to_port;
    uint16_t len;
    uint8_t pkt[kMaxIndPkt];
};

IOLock *gLock = nullptr;
bool gWorkerStarted = false;

ReqItem gReqQ[kReqQueueDepth] = {};
uint32_t gReqHead = 0, gReqTail = 0, gReqCount = 0;

TxItem gTxQ[kTxQueueDepth] = {};
uint32_t gTxHead = 0, gTxTail = 0, gTxCount = 0;
uint16_t gIndTxn = 1u;

void enqueueInd(uint32_t to_node, uint32_t to_port, uint32_t status,
                uint16_t transaction_id, uint8_t is_secure,
                const uint8_t *data, size_t data_len) {
    IOLockLock(gLock);
    uint16_t txn = gIndTxn++;
    if (gIndTxn == 0) gIndTxn = 1u;
    if (gTxCount < kTxQueueDepth) {
        TxItem *t = &gTxQ[gTxTail];
        const size_t n = dada_qteels_encode_ind(t->pkt, sizeof(t->pkt), txn, status,
                                                transaction_id, is_secure, data, data_len);
        if (n > 0) {
            t->used = true;
            t->to_node = to_node;
            t->to_port = to_port;
            t->len = (uint16_t)n;
            gTxTail = (gTxTail + 1u) % kTxQueueDepth;
            gTxCount++;
        }
    }
    IOLockUnlock(gLock);
    if (xigua_baseband_tx_kick) xigua_baseband_tx_kick();
}

void qteelsWorker(void *, wait_result_t) {
    /* Proactively initialize QTEE ShmBridge, RPMB/FS/TIME listeners, and CPFM (UID 119). */
    const int init_rc = dada_qtee_init();
    IOLog("DadaQteels: worker started (qtee_init rc=%d ready=%u)\n",
          init_rc, dada_qtee_ready() ? 1u : 0u);

    auto *resp_buf = static_cast<uint8_t *>(IOMallocData(DADA_QTEELS_MAX_DATA));
    if (!resp_buf) {
        IOLog("DadaQteels: worker OOM\n");
        return;
    }

    for (;;) {
        ReqItem item = {};
        bool have = false;

        IOLockLock(gLock);
        while (gReqCount == 0) {
            IOLockSleep(gLock, &gReqCount, THREAD_UNINT);
        }
        item = gReqQ[gReqHead];
        gReqQ[gReqHead].used = false;
        gReqHead = (gReqHead + 1u) % kReqQueueDepth;
        gReqCount--;
        have = item.used;
        IOLockUnlock(gLock);

        if (!have) continue;

        size_t resp_len = 0;
        bzero(resp_buf, DADA_QTEELS_MAX_DATA);
        const int rc = dada_qtee_pfm_check(item.is_secure != 0, item.req_data, item.req_len,
                                           resp_buf, DADA_QTEELS_MAX_DATA, &resp_len);

        uint32_t ind_status = 6u;
        if (rc == 0) ind_status = 0u;
        else if (!dada_qtee_ready()) ind_status = 5u;

        enqueueInd(item.from_node, item.from_port, ind_status,
                   item.transaction_id, item.is_secure, resp_buf, resp_len);
        IOLog("DadaQteels: txn=%u sec=%u req=%uB -> rc=%d status=%u resp=%zuB\n",
              item.transaction_id, item.is_secure, item.req_len, rc, ind_status, resp_len);
    }
}

} /* namespace */

extern "C" __attribute__((visibility("default"))) void dada_qteels_link_anchor(void) {}

extern "C" __attribute__((visibility("default"))) void dada_qteels_start(void) {
    if (!gLock) gLock = IOLockAlloc();
    if (!gLock) return;
    IOLockLock(gLock);
    const bool need = !gWorkerStarted;
    if (need) gWorkerStarted = true;
    IOLockUnlock(gLock);
    if (need) {
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(qteelsWorker, nullptr, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
        } else {
            IOLockLock(gLock);
            gWorkerStarted = false;
            IOLockUnlock(gLock);
        }
    }
}

extern "C" __attribute__((visibility("default"))) size_t dada_qteels_rx(
    uint32_t from_node, uint32_t from_port,
    const uint8_t *body, size_t len,
    uint8_t *rsp_out, size_t rsp_cap) {
    if (!body || len < 7u || body[0] != 0x00u) return 0;
    if (!gLock) dada_qteels_start();

    dada_qteels_req req = {};
    uint32_t q_status = 3u;
    if (dada_qteels_parse_req(body, len, &req)) {
        IOLockLock(gLock);
        if (gReqCount < kReqQueueDepth) {
            ReqItem *it = &gReqQ[gReqTail];
            it->used = true;
            it->from_node = from_node;
            it->from_port = from_port;
            it->transaction_id = req.transaction_id;
            it->is_secure = req.is_secure;
            it->req_len = req.data_len;
            if (req.data_len > 0) memcpy(it->req_data, req.data, req.data_len);
            gReqTail = (gReqTail + 1u) % kReqQueueDepth;
            gReqCount++;
            q_status = 0u;
            IOLockWakeup(gLock, &gReqCount, true);
        } else {
            q_status = 1u; /* queue full */
        }
        IOLockUnlock(gLock);
    } else {
        req.qmi_txn = dada_qteels_rd16(body + 1u);
        req.msg_id = dada_qteels_rd16(body + 3u);
        IOLog("DadaQteels: bad req msg=%#x len=%zu\n", req.msg_id, len);
    }
    return dada_qteels_encode_resp(rsp_out, rsp_cap, req.qmi_txn, req.msg_id, q_status);
}

extern "C" __attribute__((visibility("default"))) void dada_qteels_poll_tx(
    int (*send_fn)(uint32_t dst_node, uint32_t dst_port, const uint8_t *data, uint32_t len)) {
    if (!gLock || !send_fn) return;
    for (;;) {
        TxItem item = {};
        IOLockLock(gLock);
        if (gTxCount == 0) {
            IOLockUnlock(gLock);
            return;
        }
        item = gTxQ[gTxHead];
        gTxQ[gTxHead].used = false;
        gTxHead = (gTxHead + 1u) % kTxQueueDepth;
        gTxCount--;
        IOLockUnlock(gLock);

        if (item.used && item.len > 0) {
            (void)send_fn(item.to_node, item.to_port, item.pkt, item.len);
        }
    }
}
