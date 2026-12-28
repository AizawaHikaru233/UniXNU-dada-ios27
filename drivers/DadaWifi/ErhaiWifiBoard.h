/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Xiaomi 15 (dada, SM8750 + WCN7860 peach 17cb:110e) Wi-Fi board constants.
 * Verified against stock Xiaomi 15 Android DT (out/dada-stock.dts):
 *   qcom,cnss-peach@b0000000 + pcie@1c00000
 */
#pragma once

#define ERHAI_WIFI_WLAN_EN 16
#define ERHAI_WIFI_SW_CTRL 18
#define ERHAI_WIFI_PERST 102
#define ERHAI_WIFI_CLKREQ 103
#define ERHAI_WIFI_WAKE 104
#define ERHAI_WIFI_BT_SID 5
#define ERHAI_WIFI_BT_PAGE 0x8a

#define ERHAI_WIFI_RAILS(X) \
    X("vddio", "vreg_l3f_1p8", "ldof3", 5, 0, 3, 1, 1800, 1800, 7) \
    X("vddio1p2", "vreg_l2f_1p2", "ldof2", 5, 0, 2, 2, 1200, 1200, 7) \
    X("vddaon", "vreg_s4d_0p85", "smpd4", 3, 4, 0, 3, 876, 1036, 7) \
    X("vdddig", "vreg_s5f_0p85", "smpf5", 5, 5, 0, 4, 876, 1000, 7) \
    X("vddrfa1p2", "vreg_s7i_1p2", "smpi7", 8, 7, 0, 5, 1312, 1340, 7) \
    X("vddrfa1p8", "vreg_s3g_1p8", "smpg3", 6, 3, 0, 6, 1864, 2000, 4) \
    X("vdda-phy", "vreg_l1f_0p88", "ldof1", 5, 0, 1, 0, 880, 920, 7) \
    X("vdda-pll", "vreg_l3g_1p2", "ldog3", 6, 0, 3, 0, 1200, 1256, 7)

/* Stock digest values are informational-only in Sm8750Wifi::imageHash() (never block boot). */
#define ERHAI_WIFI_AMSS_SIZE 0
#define ERHAI_WIFI_AMSS_DIGEST {0}
#define ERHAI_WIFI_SBL_DIGEST {0}
#define ERHAI_WIFI_IMAGES
#define ERHAI_WIFI_MODEL_IMAGES
