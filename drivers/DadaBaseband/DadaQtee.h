/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi 15 (dada / SM8750) QTEE ShmBridge, SMCInvoke transport, QSEE listeners
 * (RPMB 0x2000, FS 0x0a, TIME 0x0b), and CPFM (qwes TA, UID 119) client.
 *
 * Services MPSS Smart Transmit (FID 1118) license verification via QTEE using
 * ShengUfs native RPMB pass-through (W-LUN 0xC4) and read-only UFS persist
 * ext4 /data/pfm seeding. Protocol contract cross-referenced with SM8750 QTEE
 * / hackios-redmi-k90-annibale (iola1999).
 */
#ifndef DADA_QTEE_H
#define DADA_QTEE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Live diagnostic counters:
 * [0]=ready, [1]=pfm_calls, [2]=pfm_ok, [3]=pfm_err,
 * [4]=rpmb_ops, [5]=fs_ops, [6]=time_ops, [7]=persist_files */
extern volatile uint32_t native_dada_qtee_stats[8];

/* Initialize QTEE ShmBridge, listeners, embedded qwes TA, and CPFM handle. */
int dada_qtee_init(void);

/* Returns true once CPFM handle is open and ready to service requests. */
bool dada_qtee_ready(void);

/*
 * Perform a CPFM license check (Smart Transmit FID 1118, etc.):
 *   is_secure=true  -> CPFM_CheckSecured (op 4)
 *   is_secure=false -> CPFM_CheckFeatureIds (op 7)
 * Returns 0 on success, negative errno or positive QTEE object error on failure.
 */
int dada_qtee_pfm_check(bool is_secure, const uint8_t *req, size_t req_len,
                        uint8_t *resp_out, size_t resp_cap, size_t *resp_len_out);

#ifdef __cplusplus
}
#endif

#endif /* DADA_QTEE_H */
