/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan verification of Xiaomi 15 (dada / SM8750) baseband map invariants. */
#include "DadaBasebandMap.h"

#include <assert.h>
#include <stdio.h>

static int regions_overlap(uint64_t a_base, uint64_t a_size, uint64_t b_base, uint64_t b_size) {
    uint64_t a_end = a_base + a_size;
    uint64_t b_end = b_base + b_size;
    return (a_base < b_end) && (b_base < a_end);
}

int main(void) {
    const size_t n = sizeof(kDadaBbReservedRegions) / sizeof(kDadaBbReservedRegions[0]);
    assert(n == 8u);

    /* 1. Every reserved region must be 4 KiB page-aligned, non-empty, and strictly disjoint. */
    for (size_t i = 0; i < n; ++i) {
        const dada_bb_region_t *r = &kDadaBbReservedRegions[i];
        assert(r->size > 0u);
        assert((r->base & 0xFFFull) == 0u);
        assert((r->size & 0xFFFull) == 0u);
        assert(r->base + r->size > r->base);
        for (size_t j = i + 1; j < n; ++j) {
            const dada_bb_region_t *o = &kDadaBbReservedRegions[j];
            assert(!regions_overlap(r->base, r->size, o->base, o->size));
        }
    }

    /* 2. IPA SMMU IOVA window must not collide with SMEM or IPA IMEM identity mappings. */
    assert(!regions_overlap(DADA_BB_IPA_IOVA_BASE, DADA_BB_IPA_IOVA_SIZE,
                            DADA_BB_SMEM_BASE, DADA_BB_SMEM_SIZE));
    assert(!regions_overlap(DADA_BB_IPA_IOVA_BASE, DADA_BB_IPA_IOVA_SIZE,
                            DADA_BB_IPA_IMEM_BASE, DADA_BB_IPA_IMEM_SIZE));

    /* 3. Verify below-4 GiB LowMeta scratch window fits actual Xiaomi 15 .mdt sizes
     *    and never overlaps any reserved memory region. */
    assert(DADA_BB_LOW_META_BASE + DADA_BB_LOW_META_SPAN < 0x100000000ull);
    assert(DADA_BB_LOW_META_DTB_SPAN >= 5396u);   /* modem_dtb.mdt */
    assert(DADA_BB_LOW_META_IMAGE_SPAN >= 9016u); /* modem.mdt */
    assert(DADA_BB_LOW_META_IPA_SPAN >= 4204u);   /* ipa_fws.mdt */
    assert(DADA_BB_LOW_META_DTB_OFF + DADA_BB_LOW_META_DTB_SPAN == DADA_BB_LOW_META_IMAGE_OFF);
    assert(DADA_BB_LOW_META_IMAGE_OFF + DADA_BB_LOW_META_IMAGE_SPAN == DADA_BB_LOW_META_IPA_OFF);
    assert(DADA_BB_LOW_META_IPA_OFF + DADA_BB_LOW_META_IPA_SPAN == DADA_BB_LOW_META_SPAN);
    for (size_t i = 0; i < n; ++i) {
        assert(!regions_overlap(DADA_BB_LOW_META_BASE, DADA_BB_LOW_META_SPAN,
                                kDadaBbReservedRegions[i].base, kDadaBbReservedRegions[i].size));
    }

    /* 4. Verify Mav25 V57AP ChipId & IPA v5.5 SMMU SID alignment. */
    assert(DADA_BB_CBS_CHIP_ID == 0x001F30E1u);
    assert(DADA_BB_IPA_SMMU_SID_AP == 0x04A0u);
    assert(DADA_BB_GSI_BASE == DADA_BB_IPA_BASE + 0x4000ull);
    assert(DADA_BB_MPSS_BASE + DADA_BB_MPSS_SIZE == DADA_BB_MPSS_DTB_BASE);
    assert(DADA_BB_MPSS_DTB_BASE + DADA_BB_MPSS_DTB_SIZE == DADA_BB_IPA_FW_BASE);
    assert(DADA_BB_IPA_FW_BASE + DADA_BB_IPA_FW_SIZE == DADA_BB_IPA_GSI_BASE);

    printf("test_dada_baseband_map: PASS (%zu disjoint 4K-aligned regions, IPA v5.5 SID=0x%x, Mav25=0x%08x)\n",
           n, DADA_BB_IPA_SMMU_SID_AP, DADA_BB_CBS_CHIP_ID);
    return 0;
}
