/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi 15 (dada / SM8750) UFS firmware + RAM-shadowed RMTFS + TFTP storage
 * adapter for QcomSdx70Baseband.
 *
 * Mounts BOTH read-only 4 KiB-sector FAT16 partitions via ShengUfs:
 *   1. modemfirmware_a/b (MODEM-FW.bin): modem.mdt, modem_dtb.mdt, .bXX, MBNs
 *   2. modem_a/b         (NON-HLOS.bin): ipa_fws.mdt, ipa_fws.bXX, fw_ipa_gsi_5.5_p.elf
 *
 * RMTFS EFS partitions (modemst1, modemst2, fsc, fsg) are loaded read-only from
 * UFS into RAM shadow buffers; writes stay strictly in RAM so hardware IMEI/EFS
 * partitions on flash are never modified.
 */
#include <IOKit/IOLib.h>
#include <string.h>
#include <sys/errno.h>

#include "DadaBasebandMap.h"
#include "FatVolume.h"
#include "QcomSdx70Baseband.h"

extern "C" {
int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
}

namespace {

struct UfsFatMount {
    uint32_t lun = 0;
    uint64_t first = 0;
    uint64_t cached = UINT64_MAX;
    uint8_t block[4096] = {};
    FatVolume vol = {};
    bool mounted = false;
    const char *name = nullptr;
};

int ufsFatRead(void *ctx, uint64_t offset, void *to, size_t length) {
    auto *m = static_cast<UfsFatMount *>(ctx);
    auto *out = static_cast<uint8_t *>(to);
    while (length > 0) {
        const uint64_t lba = offset / 4096u;
        const size_t within = (size_t)(offset % 4096u);
        if (!within && length >= 4096u) {
            const uint32_t n = length / 4096u > 256u ? 256u : (uint32_t)(length / 4096u);
            if (!native_ufs_part_read(m->lun, m->first + lba, n, out)) return EIO;
            out += (size_t)n * 4096u;
            offset += (uint64_t)n * 4096u;
            length -= (size_t)n * 4096u;
            continue;
        }
        if (m->cached != lba) {
            m->cached = UINT64_MAX;
            if (!native_ufs_part_read(m->lun, m->first + lba, 1u, m->block)) return EIO;
            m->cached = lba;
        }
        const size_t take = (4096u - within < length) ? (4096u - within) : length;
        memcpy(out, m->block + within, take);
        out += take;
        offset += take;
        length -= take;
    }
    return 0;
}

bool mountFirstFat(UfsFatMount *m, const char *partA, const char *partB) {
    if (m->mounted) return true;
    const char *names[2] = { partA, partB };
    for (int i = 0; i < 2; ++i) {
        uint64_t blocks = 0;
        if (!native_ufs_part_find(names[i], &m->lun, &m->first, &blocks)) continue;
        m->cached = UINT64_MAX;
        if (fat_mount_prefix(&m->vol, blocks * 4096u, ufsFatRead, m) == 0) {
            m->mounted = true;
            m->name = names[i];
            IOLog("DadaBaseband: mounted %s (LUN %u, %llu blocks)\n",
                  names[i], m->lun, (unsigned long long)blocks);
            return true;
        }
    }
    return false;
}

struct RmtfsShadow {
    const char *rfsPath;
    const char *gptName;
    uint8_t *ram;
    uint32_t bytes;
    bool loaded;
};

struct DadaBbStorage {
    UfsFatMount modemFw; /* modemfirmware_a/b */
    UfsFatMount modem;   /* modem_a/b */
    RmtfsShadow rmtfs[4] = {
        { "/boot/modem_fs1", "modemst1", nullptr, 0, false },
        { "/boot/modem_fs2", "modemst2", nullptr, 0, false },
        { "/boot/modem_fsc", "fsc",      nullptr, 0, false },
        { "/boot/modem_fsg", "fsg",      nullptr, 0, false },
    };
};

DadaBbStorage gStorage;

bool openFwFile(DadaBbStorage *s, const char *name, UfsFatMount **outMount, FatFile *outFile) {
    char path[256];
    UfsFatMount *order[2] = { &s->modemFw, &s->modem };
    /* Route ipa_fws* to modem_a first, modem* to modemfirmware_a first. */
    if (strncmp(name, "ipa_fws", 7) == 0 || strncmp(name, "fw_ipa", 6) == 0) {
        order[0] = &s->modem;
        order[1] = &s->modemFw;
    }
    for (int i = 0; i < 2; ++i) {
        UfsFatMount *m = order[i];
        if (!m->mounted) continue;
        snprintf(path, sizeof(path), "image/%s", name);
        if (fat_open(&m->vol, path, outFile) == 0) {
            *outMount = m;
            return true;
        }
        if (fat_open(&m->vol, name, outFile) == 0) {
            *outMount = m;
            return true;
        }
    }
    return false;
}

int fwStat(void *ctx, const char *name, uint64_t *sizeOut) {
    auto *s = static_cast<DadaBbStorage *>(ctx);
    UfsFatMount *m = nullptr;
    FatFile f = {};
    if (!openFwFile(s, name, &m, &f)) return ENOENT;
    *sizeOut = f.size;
    return 0;
}

int fwReadRange(void *ctx, const char *name, uint64_t offset, void *dst, size_t length) {
    auto *s = static_cast<DadaBbStorage *>(ctx);
    UfsFatMount *m = nullptr;
    FatFile f = {};
    if (!openFwFile(s, name, &m, &f)) return ENOENT;
    if (offset + length > f.size) return EINVAL;
    return fat_read(&m->vol, &f, offset, dst, length);
}

int fwReadFile(void *ctx, const char *name, void *dst, size_t maxBytes, size_t *outBytes) {
    uint64_t sz = 0;
    int rc = fwStat(ctx, name, &sz);
    if (rc) return rc;
    if (sz > maxBytes) return EFBIG;
    rc = fwReadRange(ctx, name, 0, dst, (size_t)sz);
    if (rc) return rc;
    if (outBytes) *outBytes = (size_t)sz;
    return 0;
}

int rmtfsOpen(void *ctx, const char *path, uint32_t *fileId, uint32_t *sectors) {
    auto *s = static_cast<DadaBbStorage *>(ctx);
    for (uint32_t i = 0; i < 4; ++i) {
        if (strcmp(path, s->rmtfs[i].rfsPath) != 0) continue;
        RmtfsShadow &e = s->rmtfs[i];
        if (!e.loaded) {
            uint32_t lun = 0;
            uint64_t first = 0, blocks = 0;
            if (!native_ufs_part_find(e.gptName, &lun, &first, &blocks) || blocks == 0) return ENOENT;
            if (blocks > 2048u) blocks = 2048u; /* Cap RAM shadow at 8 MiB per EFS slot */
            const uint32_t bytes = (uint32_t)(blocks * 4096u);
            auto *buf = static_cast<uint8_t *>(IOMallocData(bytes));
            if (!buf) return ENOMEM;
            for (uint64_t b = 0; b < blocks; b += 64u) {
                const uint32_t n = (blocks - b > 64u) ? 64u : (uint32_t)(blocks - b);
                if (!native_ufs_part_read(lun, first + b, n, buf + b * 4096u)) {
                    IOFreeData(buf, bytes);
                    return EIO;
                }
            }
            e.ram = buf;
            e.bytes = bytes;
            e.loaded = true;
            IOLog("DadaBaseband: RMTFS RAM shadow %s <- %s (%u KiB, flash read-only)\n",
                  e.rfsPath, e.gptName, bytes / 1024u);
        }
        *fileId = i + 1u;
        *sectors = e.bytes / 512u;
        return 0;
    }
    return ENOENT;
}

int rmtfsRead(void *ctx, uint32_t fileId, uint32_t sector, uint32_t count,
              uint64_t /*dstPhys*/, void *dstVirt) {
    auto *s = static_cast<DadaBbStorage *>(ctx);
    if (fileId == 0 || fileId > 4 || !dstVirt) return EINVAL;
    const RmtfsShadow &e = s->rmtfs[fileId - 1u];
    const uint64_t off = (uint64_t)sector * 512u;
    const uint64_t len = (uint64_t)count * 512u;
    if (!e.loaded || off + len > e.bytes) return EINVAL;
    memcpy(dstVirt, e.ram + off, (size_t)len);
    return 0;
}

int rmtfsWrite(void *ctx, uint32_t fileId, uint32_t sector, uint32_t count,
               uint64_t /*srcPhys*/, const void *srcVirt) {
    auto *s = static_cast<DadaBbStorage *>(ctx);
    if (fileId == 0 || fileId > 4 || !srcVirt) return EINVAL;
    RmtfsShadow &e = s->rmtfs[fileId - 1u];
    const uint64_t off = (uint64_t)sector * 512u;
    const uint64_t len = (uint64_t)count * 512u;
    if (!e.loaded || off + len > e.bytes) return EINVAL;
    /* Strictly RAM-only write: never corrupt flash IMEI/EFS partitions. */
    memcpy(e.ram + off, srcVirt, (size_t)len);
    return 0;
}

void rmtfsClose(void *, uint32_t) {}

const char *normalizeTftpPath(const char *relPath) {
    if (!relPath) return "";
    while (*relPath == '/') ++relPath;
    if (strncmp(relPath, "firmware/", 9) == 0) relPath += 9;
    while (*relPath == '/') ++relPath;
    return relPath;
}

int tftpStat(void *ctx, const char *relPath, uint32_t *sizeOut) {
    uint64_t sz = 0;
    int rc = fwStat(ctx, normalizeTftpPath(relPath), &sz);
    if (rc) return rc;
    *sizeOut = (uint32_t)sz;
    return 0;
}

int tftpRead(void *ctx, const char *relPath, uint32_t offset, void *dst, uint32_t length, uint32_t *readOut) {
    const char *norm = normalizeTftpPath(relPath);
    uint64_t sz = 0;
    int rc = fwStat(ctx, norm, &sz);
    if (rc) return rc;
    if (offset >= sz) { *readOut = 0; return 0; }
    const uint32_t take = (sz - offset < length) ? (uint32_t)(sz - offset) : length;
    rc = fwReadRange(ctx, norm, offset, dst, take);
    if (rc) return rc;
    *readOut = take;
    return 0;
}

int tftpWrite(void *, const char *, uint32_t, const void *, uint32_t) { return 0; }
int tftpUnlink(void *, const char *) { return 0; }

} /* namespace */

extern "C" bool dada_baseband_storage_init(struct qcom_sdx70_config *cfg) {
    if (!cfg) return false;
    const bool okFw = mountFirstFat(&gStorage.modemFw, DADA_BB_PART_MODEM_FW_A, DADA_BB_PART_MODEM_FW_B);
    const bool okModem = mountFirstFat(&gStorage.modem, DADA_BB_PART_MODEM_A, DADA_BB_PART_MODEM_B);
    if (!okFw || !okModem) {
        IOLog("DadaBaseband: storage init incomplete (modemfirmware=%d modem=%d)\n", okFw, okModem);
        return false;
    }
    cfg->fw.context = &gStorage;
    cfg->fw.read_file = fwReadFile;
    cfg->fw.stat_file = fwStat;
    cfg->fw.read_range = fwReadRange;

    cfg->rmtfs.context = &gStorage;
    cfg->rmtfs.open_file = rmtfsOpen;
    cfg->rmtfs.read_sectors = rmtfsRead;
    cfg->rmtfs.write_sectors = rmtfsWrite;
    cfg->rmtfs.close_file = rmtfsClose;

    cfg->tftp.context = &gStorage;
    cfg->tftp.stat_file = tftpStat;
    cfg->tftp.read_file = tftpRead;
    cfg->tftp.write_file = tftpWrite;
    cfg->tftp.unlink_file = tftpUnlink;

    cfg->cbs_chip_id = DADA_BB_CBS_CHIP_ID;
    cfg->enable_ims_sim2 = true;
    cfg->enable_wan = true;
    return true;
}
