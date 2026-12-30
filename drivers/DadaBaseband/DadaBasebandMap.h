/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi 15 (dada / SM8750 / Snapdragon X80 integrated MPSS + IPA v5.5)
 * hardware memory map, MMIO bases, and interrupt/SMEM parameters verified
 * directly from stock vendor_boot.img (sm8750_base.dtb) and NON-HLOS.bin.
 *
 * Used to adapt UniXNU/drivers/QcomSdx70Baseband (SM8550 / X70) onto SM8750
 * without touching flash IMEI/EFS partitions (RMTFS runs in RAM shadow).
 */
#ifndef DADA_BASEBAND_MAP_H
#define DADA_BASEBAND_MAP_H

#include <stddef.h>
#include <stdint.h>

/* Apple iOS 27 V57AP (iPhone18,3) CommCenter Mav25 ChipId */
#define DADA_BB_CBS_CHIP_ID             0x001F30E1u

/* SM8750 Reserved Memory Regions (stock vendor_boot.img sm8750_base.dtb) */
#define DADA_BB_CMD_DB_BASE             0x81C60000ull
#define DADA_BB_CMD_DB_SIZE             0x00020000ull

#define DADA_BB_SMEM_BASE               0x81D00000ull
#define DADA_BB_SMEM_SIZE               0x00200000ull

#define DADA_BB_DSM_PART1_BASE          0x84A00000ull
#define DADA_BB_DSM_PART1_SIZE          0x04900000ull

#define DADA_BB_DSM_PART2_BASE          0x89300000ull
#define DADA_BB_DSM_PART2_SIZE          0x00A80000ull

#define DADA_BB_MPSS_BASE               0x8BA00000ull
#define DADA_BB_MPSS_SIZE               0x0F600000ull /* 246 MiB */

#define DADA_BB_MPSS_DTB_BASE           0x9B000000ull
#define DADA_BB_MPSS_DTB_SIZE           0x00080000ull /* 512 KiB */

#define DADA_BB_IPA_FW_BASE             0x9B080000ull
#define DADA_BB_IPA_FW_SIZE             0x00010000ull /* 64 KiB */

#define DADA_BB_IPA_GSI_BASE            0x9B090000ull
#define DADA_BB_IPA_GSI_SIZE            0x0000A000ull /* 40 KiB */

#define DADA_BB_RMTFS_SIZE              0x00400000ull /* 4 MiB (qcom,rmtfs_sharedmem@0) */

/* SM8750 Peripheral MMIO & IPC */
#define DADA_BB_IPCC_MPROC_BASE         0x00406000ull
#define DADA_BB_IPCC_MPROC_SIZE         0x00001000ull
#define DADA_BB_IPCC_MPROC_SPI          0xE5u

#define DADA_BB_TCSR_MUTEX_BASE         0x01F40000ull
#define DADA_BB_TCSR_MUTEX_SIZE         0x00020000ull
#define DADA_BB_SMEM_HWLOCK_ID          3u

#define DADA_BB_MPSS_PAS_BASE           0x04080000ull
#define DADA_BB_MPSS_PAS_SIZE           0x00010000ull
#define DADA_BB_MPSS_WDOG_SPI           0x108u

#define DADA_BB_AOSS_QMP_BASE           0x0C300000ull
#define DADA_BB_AOSS_QMP_SIZE           0x00000400ull

#define DADA_BB_APPS_SMMU_BASE          0x15000000ull
#define DADA_BB_APPS_SMMU_SIZE          0x00100000ull

#define DADA_BB_APPS_RSC_BASE           0x16500000ull
#define DADA_BB_APPS_RSC_DRV2_BASE      0x16520000ull
#define DADA_BB_APPS_RSC_TCS_OFFSET     0x0D00u
#define DADA_BB_APPS_RSC_TCS_DISTANCE   0x02A0u

/* SM8750 IPA v5.5 / GSI 3.0 (qcom,ipa@3e00000, fw_ipa_gsi_5.5_p.elf) */
#define DADA_BB_IPA_BASE                0x03E00000ull
#define DADA_BB_IPA_SIZE                0x00084000ull
#define DADA_BB_GSI_BASE                0x03E04000ull
#define DADA_BB_GSI_SIZE                0x000FC000ull
#define DADA_BB_IPA_CFG_OFFSET          0x00140000u
#define DADA_BB_IPA_HW_VER              0x18u
#define DADA_BB_IPA_IRQ_SPI             0x28Fu
#define DADA_BB_GSI_IRQ_SPI             0x1B0u
#define DADA_BB_IPA_SMMU_SID_AP         0x04A0u
#define DADA_BB_IPA_IOVA_BASE           0x20000000ull
#define DADA_BB_IPA_IOVA_SIZE           0x20000000ull
#define DADA_BB_IPA_IMEM_BASE           0x14683000ull
#define DADA_BB_IPA_IMEM_SIZE           0x00002000ull
#define DADA_BB_IPA_Q6_SMEM_SIZE        0x0000D800u

/* SM8750 PAS IDs, GLINK & SMP2P */
#define DADA_BB_PAS_ID_MPSS             4u
#define DADA_BB_PAS_ID_IPA_FW           0x0Fu
#define DADA_BB_PAS_ID_MPSS_DTB         0x26u

#define DADA_BB_GLINK_MPSS_PID          1u
#define DADA_BB_IPCC_CLIENT_MPSS        2u
#define DADA_BB_IPCC_SIG_GLINK          0u
#define DADA_BB_IPCC_SIG_SMP2P          2u

#define DADA_BB_SMP2P_SMEM_OUT          0x1B3u /* 435: APPS -> MPSS */
#define DADA_BB_SMP2P_SMEM_IN           0x1ACu /* 428: MPSS -> APPS */

/*
 * Below-4 GiB PAS metadata scratch window (QSEE pas_init_image requires < 4 GiB,
 * 4 KiB-aligned, physically contiguous, uncached DRAM).
 * On SM8750, 0x81480000 lies in an XPU-protected hole (causes SError);
 * 0xC0000000..0xD8000000 is open HLOS DRAM between xbl_ramdump@B8000000 and
 * tz_merged@D8000000 (and below XNU's allocator at 0x8C0000000).
 * Verified against Xiaomi 15 MODEM-FW.bin + NON-HLOS.bin actual .mdt sizes:
 *   - modem_dtb.mdt = 5,396 B -> 2 pages (0x2000)
 *   - modem.mdt     = 9,016 B -> 3 pages (0x3000)
 *   - ipa_fws.mdt   = 4,204 B -> 2 pages (0x2000)
 */
#define DADA_BB_LOW_META_BASE           0xD0000000ull
#define DADA_BB_LOW_META_SPAN           0x00007000ull
#define DADA_BB_LOW_META_DTB_OFF        0x0000ull
#define DADA_BB_LOW_META_DTB_SPAN       0x2000ull
#define DADA_BB_LOW_META_IMAGE_OFF      0x2000ull
#define DADA_BB_LOW_META_IMAGE_SPAN     0x3000ull
#define DADA_BB_LOW_META_IPA_OFF        0x5000ull
#define DADA_BB_LOW_META_IPA_SPAN       0x2000ull

/* 4 MiB-aligned HLOS<->MSS_MSA shared RMTFS buffer in open <4 GiB DRAM */
#define DADA_BB_RMTFS_PHYS              0xD0400000ull

/* Xiaomi 15 (dada) UFS GPT partition names (verified from flash_all_except_storage.sh) */
#define DADA_BB_PART_MODEM_FW_A         "modemfirmware_a"
#define DADA_BB_PART_MODEM_FW_B         "modemfirmware_b"
#define DADA_BB_PART_MODEM_A            "modem_a"
#define DADA_BB_PART_MODEM_B            "modem_b"

typedef struct dada_bb_region {
    const char *name;
    uint64_t base;
    uint64_t size;
} dada_bb_region_t;

static const dada_bb_region_t kDadaBbReservedRegions[] = {
    { "aop_cmd_db",   DADA_BB_CMD_DB_BASE,    DADA_BB_CMD_DB_SIZE },
    { "smem",         DADA_BB_SMEM_BASE,      DADA_BB_SMEM_SIZE },
    { "dsm_part1",    DADA_BB_DSM_PART1_BASE, DADA_BB_DSM_PART1_SIZE },
    { "dsm_part2",    DADA_BB_DSM_PART2_BASE, DADA_BB_DSM_PART2_SIZE },
    { "mpss",         DADA_BB_MPSS_BASE,      DADA_BB_MPSS_SIZE },
    { "mpss_dtb",     DADA_BB_MPSS_DTB_BASE,  DADA_BB_MPSS_DTB_SIZE },
    { "ipa_fw",       DADA_BB_IPA_FW_BASE,    DADA_BB_IPA_FW_SIZE },
    { "ipa_gsi",      DADA_BB_IPA_GSI_BASE,   DADA_BB_IPA_GSI_SIZE },
};

#endif /* DADA_BASEBAND_MAP_H */
