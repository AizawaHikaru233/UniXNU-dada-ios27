/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi 15 (dada / SM8750) board integration for QcomSdx70Baseband (X80 MPSS +
 * IPA v5.5 / GSI 3.0 + Dual-SIM DSDS + iOS 27 V57AP Mav25 CommCenter bridge).
 *
 * Opt-in via kernel boot-arg `dada-baseband=1` so the daily-driver Wi-Fi/Metal
 * boot path remains untouched unless explicitly enabled.
 */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "AppsSmmuLock.h"
#include "DadaBasebandMap.h"
#include "QcomSdx70Baseband.h"

extern "C" bool dada_baseband_storage_init(struct qcom_sdx70_config *cfg);
extern "C" void dada_qteels_link_anchor(void);
extern "C" void dada_adsp_charger_probe(void);

namespace {

bool gStarted = false;
IOMemoryMap *gRmtfsMap = nullptr;

bool dadaSmmuLock(void *) {
    return (&sm8550_apps_smmu_lock != nullptr) ? sm8550_apps_smmu_lock() : true;
}

void dadaSmmuUnlock(void *) {
    if (&sm8550_apps_smmu_unlock != nullptr) sm8550_apps_smmu_unlock();
}

} /* namespace */

extern "C" __attribute__((visibility("default"))) void dada_baseband_probe(void) {
    dada_adsp_charger_probe();
    if (gStarted) return;
    unsigned enable = 0;
    PE_parse_boot_argn("dada-baseband", &enable, sizeof(enable));
    if (!enable) {
        native_sdx70_boot_stats[1] = -101;
        IOLog("DadaBaseband: disabled (pass dada-baseband=1 to enable SM8750 MPSS/DSDS)\n");
        return;
    }

    /* Publish /chosen/coachz-baseband = <1> so QcomSdx70Mpss::ensureBasebandConfigured()
     * activates the AppleBaseband / CommCenter bridge (and wraps preModLoad/postModLoad once). */
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        const uint32_t one = 1u;
        if (OSData *d = OSData::withBytes(&one, sizeof(one))) {
            chosen->setProperty("coachz-baseband", d);
            d->release();
        }
        chosen->release();
    }
    if (IORegistryEntry *prod = IORegistryEntry::fromPath("/product", gIODTPlane)) {
        static const char kChipset[] = "mav25";
        if (OSData *d = OSData::withBytes(kChipset, sizeof(kChipset))) {
            prod->setProperty("baseband-chipset", d);
            d->release();
        }
        const uint32_t hbr = 1u;
        if (OSData *d = OSData::withBytes(&hbr, sizeof(hbr))) {
            prod->setProperty("high-bandwidth-radio", d);
            d->release();
        }
        prod->release();
    }
    /* Publish stock V57AP IODeviceTree:/baseband node so libTelephonyUtilDynamic & CommCenter
     * select the Mav25 RadioModule instead of NoBBRadioModule. */
    if (!IORegistryEntry::fromPath("/baseband", gIODTPlane)) {
        if (IORegistryEntry *dtRoot = IORegistryEntry::fromPath("/", gIODTPlane)) {
            IOService *bbNode = OSTypeAlloc(IOService);
            if (bbNode && bbNode->init()) {
                bbNode->setName("baseband", gIODTPlane);
                bbNode->setName("baseband");
                auto setStr = [&](const char *k, const char *v) {
                    if (OSData *d = OSData::withBytes(v, (unsigned int)strlen(v) + 1u)) {
                        bbNode->setProperty(k, d);
                        d->release();
                    }
                };
                auto setU32 = [&](const char *k, uint32_t v) {
                    if (OSData *d = OSData::withBytes(&v, sizeof(v))) {
                        bbNode->setProperty(k, d);
                        d->release();
                    }
                };
                setStr("name", "baseband");
                setStr("device_type", "baseband");
                setStr("compatible", "baseband,n41");
                setU32("class", 3u);
                setU32("default-options", 4u);
                setU32("imeisv", 0x0du);
                bbNode->attachToParent(dtRoot, gIODTPlane);
                if (IOService *plat = IOService::getPlatform()) {
                    bbNode->attach(plat);
                }
                bbNode->registerService();
                IOLog("DadaBaseband: published V57AP IODeviceTree:/baseband (mav25, baseband,n41)\n");
            }
            OSSafeReleaseNULL(bbNode);
            dtRoot->release();
        }
    }

    struct qcom_sdx70_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (!dada_baseband_storage_init(&cfg)) {
        native_sdx70_boot_stats[1] = -102;
        IOLog("DadaBaseband: UFS modemfirmware/modem partitions not ready\n");
        return;
    }
    if (!gRmtfsMap) {
        IODeviceMemory *mem = IODeviceMemory::withRange(DADA_BB_RMTFS_PHYS, DADA_BB_RMTFS_SIZE);
        if (mem) {
            gRmtfsMap = mem->map(kIOMapWriteCombineCache);
            mem->release();
        }
    }
    if (gRmtfsMap && gRmtfsMap->getVirtualAddress()) {
        cfg.rmtfs.shared_phys = DADA_BB_RMTFS_PHYS;
        cfg.rmtfs.shared_size = (uint32_t)DADA_BB_RMTFS_SIZE;
        cfg.rmtfs.shared_virt = reinterpret_cast<void *>(gRmtfsMap->getVirtualAddress());
    }
    cfg.smmu.lock = dadaSmmuLock;
    cfg.smmu.unlock = dadaSmmuUnlock;
    cfg.smmu_output_bits = 0u; /* auto-detect from APPS SMMU IDR2 */
    cfg.cbs_chip_id = DADA_BB_CBS_CHIP_ID;
    cfg.enable_ims_sim2 = true;
    cfg.enable_wan = true;

    gStarted = true;
    dada_qteels_link_anchor(); /* pull DadaQteels.o; worker starts once MPSS GLINK is up */
    const int rc = qcom_sdx70_start(&cfg);
    if (rc) native_sdx70_boot_stats[1] = -103 - rc;
    IOLog("DadaBaseband: qcom_sdx70_start(mode=%u, chip=0x%08x) -> rc=%d\n",
          enable, cfg.cbs_chip_id, rc);
}
