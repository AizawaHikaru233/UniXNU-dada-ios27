/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi 15 (dada / SM8750) QTEE ShmBridge, SMCInvoke transport, QSEE listeners
 * (RPMB 0x2000, FS 0x0a, TIME 0x0b), and CPFM (qwes TA, UID 119) client.
 *
 * Strictly read-only on UFS persist partition (/data/pfm, /secnvm); all VFS
 * mutations stay in RAM. RPMB access delegates directly to ShengUfs's
 * non-quarantining native_ufs_rpmb_info / native_ufs_rpmb_transfer.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <string.h>
#include <sys/errno.h>

#include "DadaQtee.h"

extern "C" {
void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
int native_ufs_rpmb_info(uint32_t *sectors512, uint32_t *rel_wr_count);
int native_ufs_rpmb_transfer(int to_device, void *buf, uint32_t frames);
}

volatile uint32_t native_dada_qtee_stats[8] = {};

namespace {

/* ---- SMCCC / QCOM SCM constants ---- */
constexpr uint64_t kSmcShmEnable      = 0x42000c1cULL;
constexpr uint64_t kSmcShmCreate      = 0x42000c1eULL;
constexpr uint64_t kSmcWaitqResume    = 0x42002402ULL;
constexpr uint64_t kSmcQseosDeregLid  = 0x72000202ULL;
constexpr uint64_t kSmcInvokeLegacy   = 0x72000600ULL;
constexpr uint64_t kSmcCbRsp          = 0x72000601ULL;
constexpr uint64_t kSmcInvoke         = 0x72000602ULL;

constexpr uint64_t kInvokeParamId     = 0x224ULL; /* 4 args: RW, VAL, RW, VAL */
constexpr uint64_t kCbRspParamId      = 0x22ULL;  /* 2 args: RW, VAL */

constexpr uint32_t kPermRw            = 6u;
constexpr uint32_t kVmidHlos          = 3u;
constexpr int64_t  kShmNotSupported   = 4LL;
constexpr uint64_t kResultInboundReq  = 3ULL;

/* SMCInvoke object handles and operations */
constexpr uint32_t kObjNull           = 0u;
constexpr uint32_t kObjRoot           = 1u;
constexpr uint32_t kOpRetain          = 0xfffeu;
constexpr uint32_t kOpRelease         = 0xffffu;

constexpr uint32_t kRootOpRegCred     = 5u;
constexpr uint32_t kRootOpRegLegacy   = 2u;
constexpr uint32_t kClientEnvOpOpen   = 0u;

constexpr uint32_t kUidAppLoader      = 3u;
constexpr uint32_t kUidRegListener    = 87u;
constexpr uint32_t kUidCpfm           = 119u;

constexpr uint32_t kAppLoaderOpEmbed  = 2u;
constexpr uint32_t kCpfmOpCheckSec    = 4u;
constexpr uint32_t kCpfmOpCheckFids   = 7u;

constexpr int32_t  kObjOk             = 0;
constexpr int32_t  kObjErrInvalid     = 2;
constexpr int32_t  kObjErrBadObj      = -2;
constexpr int32_t  kObjErrBusy        = -99;

constexpr uint16_t kKrnlSrvrId        = 0u;
constexpr uint16_t kMemRgnSrvrId      = 1u;
constexpr uint16_t kMemMapSrvrId      = 2u;
constexpr uint16_t kCbObjSrvrId       = 0x10u;

constexpr size_t   kMsgBufSize        = 131072u;
constexpr size_t   kListenerBufSize   = 65536u;
constexpr uint32_t kNumListeners      = 3u;
constexpr uint32_t kMaxCallbacks      = 4096u;
constexpr uint32_t kMaxArgs           = 16u;

static inline uint32_t handleMakeLocal(uint16_t srvr, uint16_t objid) {
    return (((uint32_t)(0x8000u | (objid & 0x7fffu)) << 16) | (uint32_t)srvr);
}
static inline bool handleIsLocal(uint32_t h) { return (h & 0x80000000u) != 0; }
static inline uint16_t handleSrvr(uint32_t h) { return (uint16_t)(h & 0xffffu); }
static inline uint16_t handleObjId(uint32_t h) { return (uint16_t)((h >> 16) & 0x7fffu); }

static inline uint32_t countsPack(uint32_t bi, uint32_t bo, uint32_t oi, uint32_t oo) {
    return (bi & 0xfu) | ((bo & 0xfu) << 4) | ((oi & 0xfu) << 8) | ((oo & 0xfu) << 12);
}
static inline size_t align8(size_t x) { return (x + 7u) & ~size_t(7u); }

static inline uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static inline void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void wrI32(uint8_t *p, int32_t v) { memcpy(p, &v, 4); }
static inline void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

struct QteeMsgHdr {
    uint32_t tzhandle;
    uint32_t op;
    uint32_t counts;
};

union QteeTzArg {
    struct {
        uint32_t offset;
        uint32_t size;
    } b;
    int32_t handle;
    uint64_t raw;
} __attribute__((packed, aligned(4)));

struct QteeCbReq {
    int32_t result;
    QteeMsgHdr hdr;
    QteeTzArg args[];
};

struct QteeMapInfo {
    uint64_t paddr;
    uint64_t len;
    uint32_t perms;
} __attribute__((packed));

struct QteeShm {
    IOBufferMemoryDescriptor *md;
    uint8_t *va;
    uint64_t pa;
    size_t size;
    uint64_t bridge_handle;
    bool registered;
};

struct QteeListener {
    uint32_t lid;
    const char *name;
    void (*dispatch)(uint8_t *buf, size_t len);
    QteeShm shm;
    uint32_t reg_obj;
    uint32_t cbo_handle;
    uint32_t mem_rgn_handle;
    uint32_t mem_map_handle;
    bool active;
};

/* ---- Read-only UFS persist byte-offset reader ---- */
struct PersistPart {
    bool probed;
    bool present;
    uint32_t lun;
    uint64_t first;
    uint64_t blocks;
    uint64_t cached_lba;
    uint8_t block[4096];
};
PersistPart gPersist = { false, false, 0, 0, 0, UINT64_MAX, {} };

int persistRead(uint64_t offset, void *dst, size_t len) {
    if (!gPersist.probed) {
        gPersist.probed = true;
        gPersist.cached_lba = UINT64_MAX;
        gPersist.present = native_ufs_part_find("persist", &gPersist.lun,
                                                &gPersist.first, &gPersist.blocks) != 0;
    }
    if (!gPersist.present) return -1;
    if (offset + len > gPersist.blocks * 4096ULL) return -1;
    auto *out = static_cast<uint8_t *>(dst);
    while (len > 0) {
        const uint64_t lba = offset / 4096ULL;
        const size_t within = (size_t)(offset % 4096ULL);
        if (gPersist.cached_lba != lba) {
            gPersist.cached_lba = UINT64_MAX;
            if (!native_ufs_part_read(gPersist.lun, gPersist.first + lba, 1u, gPersist.block))
                return -1;
            gPersist.cached_lba = lba;
        }
        const size_t take = (4096u - within < len) ? (4096u - within) : len;
        memcpy(out, gPersist.block + within, take);
        out += take;
        offset += take;
        len -= take;
    }
    return 0;
}

/* ---- In-memory VFS (seeded read-only from UFS persist ext4) ---- */
constexpr uint32_t kVfsMaxNodes    = 512u;
constexpr uint32_t kVfsMaxFds      = 32u;
constexpr uint32_t kVfsMaxDirs     = 16u;
constexpr size_t   kVfsPathMax     = 256u;
constexpr size_t   kVfsMaxFileSize = 2u * 1024u * 1024u;
constexpr size_t   kVfsMaxTotalMem = 16u * 1024u * 1024u;
constexpr uint32_t kFsMaxIo        = 20000u;

constexpr uint32_t kLinuxOWrOnly   = 0x0001u;
constexpr uint32_t kLinuxORdWr     = 0x0002u;
constexpr uint32_t kLinuxOCreat    = 0x0040u;
constexpr uint32_t kLinuxOExcl     = 0x0080u;
constexpr uint32_t kLinuxOTrunc    = 0x0200u;
constexpr uint32_t kLinuxOAppend   = 0x0400u;

struct VfsNode {
    bool used;
    bool is_dir;
    uint64_t ino;
    char path[kVfsPathMax];
    uint8_t *data;
    size_t size;
    size_t cap;
};

struct VfsFd {
    bool used;
    uint32_t node_idx;
    uint32_t flags;
    size_t offset;
};

struct VfsDir {
    bool used;
    char prefix[kVfsPathMax];
    uint32_t cursor;
};

VfsNode gVfsNodes[kVfsMaxNodes];
VfsFd   gVfsFds[kVfsMaxFds];
VfsDir  gVfsDirs[kVfsMaxDirs];
size_t  gVfsTotalBytes = 0;
uint64_t gVfsNextIno = 100u;
int32_t gFsLastErrno = 0;
bool gVfsSeeded = false;

void vfsNormPath(const char *raw, char *out, size_t out_cap) {
    char tmp[kVfsPathMax];
    const char *p = raw ? raw : "";
    if (strncmp(p, "/mnt/vendor/persist", 19) == 0 && (p[19] == '/' || p[19] == '\0')) {
        snprintf(tmp, sizeof(tmp), "/persist%s", p + 19);
    } else if (strncmp(p, "/vendor/persist", 15) == 0 && (p[15] == '/' || p[15] == '\0')) {
        snprintf(tmp, sizeof(tmp), "/persist%s", p + 15);
    } else if (strncmp(p, "/data/vendor/pfm", 16) == 0 && (p[16] == '/' || p[16] == '\0')) {
        snprintf(tmp, sizeof(tmp), "/persist/data/pfm%s", p + 16);
    } else if (strncmp(p, "/data/pfm", 9) == 0 && (p[9] == '/' || p[9] == '\0')) {
        snprintf(tmp, sizeof(tmp), "/persist/data/pfm%s", p + 9);
    } else if (p[0] != '/') {
        snprintf(tmp, sizeof(tmp), "/persist/%s", p);
    } else {
        strlcpy(tmp, p, sizeof(tmp));
    }
    size_t n = 0;
    for (size_t i = 0; tmp[i] != '\0' && n + 1 < out_cap; i++) {
        if (tmp[i] == '/' && n > 0 && out[n - 1] == '/') continue;
        out[n++] = tmp[i];
    }
    while (n > 1 && out[n - 1] == '/') n--;
    out[n] = '\0';
}

int vfsFind(const char *norm_path) {
    for (uint32_t i = 0; i < kVfsMaxNodes; i++) {
        if (gVfsNodes[i].used && strcmp(gVfsNodes[i].path, norm_path) == 0)
            return (int)i;
    }
    return -1;
}

int vfsEnsureDir(const char *norm_path) {
    char cur[kVfsPathMax];
    const size_t len = strlen(norm_path);
    if (len == 0 || len >= sizeof(cur)) return -1;
    strlcpy(cur, norm_path, sizeof(cur));
    for (size_t i = 1; i <= len; i++) {
        if (cur[i] != '/' && cur[i] != '\0') continue;
        const char saved = cur[i];
        cur[i] = '\0';
        int idx = vfsFind(cur);
        if (idx < 0) {
            for (uint32_t s = 0; s < kVfsMaxNodes; s++) {
                if (!gVfsNodes[s].used) {
                    gVfsNodes[s].used = true;
                    gVfsNodes[s].is_dir = true;
                    gVfsNodes[s].ino = gVfsNextIno++;
                    strlcpy(gVfsNodes[s].path, cur, sizeof(gVfsNodes[s].path));
                    gVfsNodes[s].data = nullptr;
                    gVfsNodes[s].size = 0;
                    gVfsNodes[s].cap = 0;
                    idx = (int)s;
                    break;
                }
            }
        } else if (!gVfsNodes[idx].is_dir) {
            return -1;
        }
        cur[i] = saved;
        if (idx < 0) return -1;
    }
    return vfsFind(norm_path);
}

int vfsCreateFile(const char *norm_path, const uint8_t *initial, size_t initial_len) {
    if (initial_len > kVfsMaxFileSize) return -1;
    int idx = vfsFind(norm_path);
    if (idx >= 0) {
        if (gVfsNodes[idx].is_dir) return -1;
    } else {
        char parent[kVfsPathMax];
        strlcpy(parent, norm_path, sizeof(parent));
        if (char *slash = strrchr(parent, '/'); slash && slash != parent) {
            *slash = '\0';
            (void)vfsEnsureDir(parent);
        }
        for (uint32_t s = 0; s < kVfsMaxNodes; s++) {
            if (!gVfsNodes[s].used) {
                gVfsNodes[s].used = true;
                gVfsNodes[s].is_dir = false;
                gVfsNodes[s].ino = gVfsNextIno++;
                strlcpy(gVfsNodes[s].path, norm_path, sizeof(gVfsNodes[s].path));
                gVfsNodes[s].data = nullptr;
                gVfsNodes[s].size = 0;
                gVfsNodes[s].cap = 0;
                idx = (int)s;
                break;
            }
        }
        if (idx < 0) return -1;
    }
    if (initial && initial_len > 0) {
        if (gVfsTotalBytes + initial_len > kVfsMaxTotalMem) return -1;
        auto *buf = static_cast<uint8_t *>(IOMallocData(initial_len));
        if (!buf) return -1;
        memcpy(buf, initial, initial_len);
        if (gVfsNodes[idx].data) {
            IOFreeData(gVfsNodes[idx].data, gVfsNodes[idx].cap);
            gVfsTotalBytes -= gVfsNodes[idx].cap;
        }
        gVfsNodes[idx].data = buf;
        gVfsNodes[idx].size = initial_len;
        gVfsNodes[idx].cap = initial_len;
        gVfsTotalBytes += initial_len;
    }
    return idx;
}

/* ---- Read-only ext4 walker for UFS persist /data/pfm ---- */
struct Ext4Sb {
    uint32_t block_size;
    uint32_t inodes_per_grp;
    uint32_t inodes_count;
    uint16_t inode_size;
    uint16_t desc_size;
};

int ext4ReadInode(const Ext4Sb *sb, uint32_t ino, uint8_t *inode_buf, size_t cap) {
    uint8_t desc[64] = {};
    if (ino == 0 || ino > sb->inodes_count || cap < 128u) return -1;
    const uint32_t grp = (ino - 1u) / sb->inodes_per_grp;
    const uint32_t idx = (ino - 1u) % sb->inodes_per_grp;
    const uint64_t desc_off = (sb->block_size == 1024u ? 2048ULL : (uint64_t)sb->block_size) +
                              (uint64_t)grp * sb->desc_size;
    const size_t dlen = sb->desc_size < sizeof(desc) ? sb->desc_size : sizeof(desc);
    if (persistRead(desc_off, desc, dlen) != 0) return -1;
    uint64_t itab_blk = rd32(desc + 8);
    if (sb->desc_size >= 64u) itab_blk |= (uint64_t)rd32(desc + 40) << 32;
    if (itab_blk == 0) return -1;
    const uint64_t inode_off = itab_blk * sb->block_size + (uint64_t)idx * sb->inode_size;
    const size_t ilen = cap < sb->inode_size ? cap : sb->inode_size;
    return persistRead(inode_off, inode_buf, ilen);
}

int ext4WalkExtents(const Ext4Sb *sb, const uint8_t *hdr, int depth_guard,
                    uint8_t *dst, size_t file_size) {
    const uint16_t magic = rd16(hdr + 0);
    const uint16_t entries = rd16(hdr + 2);
    const uint16_t depth = rd16(hdr + 6);
    if (magic != 0xf30au || depth_guard > 4) return -1;
    if (depth == 0) {
        for (uint16_t i = 0; i < entries; i++) {
            const uint8_t *ex = hdr + 12u + (size_t)i * 12u;
            const uint32_t ee_block = rd32(ex + 0);
            const uint16_t ee_len = rd16(ex + 4);
            const uint64_t pblk = (uint64_t)rd32(ex + 8) | ((uint64_t)rd16(ex + 6) << 32);
            const bool unwritten = (ee_len > 32768u);
            const uint32_t nblks = unwritten ? (ee_len - 32768u) : ee_len;
            for (uint32_t b = 0; b < nblks; b++) {
                const size_t foff = (size_t)(ee_block + b) * sb->block_size;
                if (foff >= file_size) break;
                const size_t take = (sb->block_size < file_size - foff) ? sb->block_size : (file_size - foff);
                if (unwritten) {
                    bzero(dst + foff, take);
                } else if (persistRead((pblk + b) * sb->block_size, dst + foff, take) != 0) {
                    return -1;
                }
            }
        }
        return 0;
    }
    auto *blk = static_cast<uint8_t *>(IOMallocData(sb->block_size));
    if (!blk) return -1;
    int rc = 0;
    for (uint16_t i = 0; i < entries && rc == 0; i++) {
        const uint8_t *ix = hdr + 12u + (size_t)i * 12u;
        const uint64_t leaf_blk = (uint64_t)rd32(ix + 4) | ((uint64_t)rd16(ix + 8) << 32);
        if (leaf_blk == 0 || persistRead(leaf_blk * sb->block_size, blk, sb->block_size) != 0) {
            rc = -1;
            break;
        }
        rc = ext4WalkExtents(sb, blk, depth_guard + 1, dst, file_size);
    }
    IOFreeData(blk, sb->block_size);
    return rc;
}

uint8_t *ext4ReadFile(const Ext4Sb *sb, const uint8_t *inode, size_t *size_out) {
    uint64_t sz = (uint64_t)rd32(inode + 4);
    const uint16_t mode = rd16(inode + 0);
    const uint32_t flags = rd32(inode + 32);
    if ((mode & 0xf000u) == 0x8000u) sz |= (uint64_t)rd32(inode + 108) << 32;
    if (sz > kVfsMaxFileSize) return nullptr;
    *size_out = (size_t)sz;
    if (sz == 0) return nullptr;
    auto *buf = static_cast<uint8_t *>(IOMallocZeroData((size_t)sz));
    if (!buf) return nullptr;
    if ((flags & 0x80000u) != 0) {
        if (ext4WalkExtents(sb, inode + 40, 0, buf, (size_t)sz) != 0) {
            IOFreeData(buf, (size_t)sz);
            return nullptr;
        }
        return buf;
    }
    for (uint32_t i = 0; i < 12u; i++) {
        const uint32_t pblk = rd32(inode + 40 + i * 4u);
        const size_t foff = (size_t)i * sb->block_size;
        if (foff >= sz) break;
        if (pblk == 0) continue;
        const size_t take = (sb->block_size < (size_t)sz - foff) ? sb->block_size : ((size_t)sz - foff);
        if (persistRead((uint64_t)pblk * sb->block_size, buf + foff, take) != 0) {
            IOFreeData(buf, (size_t)sz);
            return nullptr;
        }
    }
    return buf;
}

uint32_t ext4LookupChild(const Ext4Sb *sb, uint32_t dir_ino, const char *name) {
    uint8_t inode[256] = {};
    size_t dir_sz = 0;
    const size_t nlen = strlen(name);
    if (ext4ReadInode(sb, dir_ino, inode, sizeof(inode)) != 0) return 0;
    uint8_t *dir_data = ext4ReadFile(sb, inode, &dir_sz);
    if (!dir_data || dir_sz == 0) return 0;
    uint32_t found = 0;
    for (size_t off = 0; off + 8u <= dir_sz;) {
        const uint32_t ino = rd32(dir_data + off);
        const uint16_t rec_len = rd16(dir_data + off + 4);
        const uint8_t elen = dir_data[off + 6];
        if (rec_len < 8u || off + rec_len > dir_sz) break;
        if (ino != 0 && elen == nlen && memcmp(dir_data + off + 8, name, nlen) == 0) {
            found = ino;
            break;
        }
        off += rec_len;
    }
    IOFreeData(dir_data, dir_sz);
    return found;
}

void ext4ImportDir(const Ext4Sb *sb, uint32_t dir_ino, const char *vfs_dir,
                   int depth, uint32_t *files_imported) {
    if (depth > 4) return;
    (void)vfsEnsureDir(vfs_dir);
    uint8_t inode[256] = {};
    if (ext4ReadInode(sb, dir_ino, inode, sizeof(inode)) != 0) return;
    size_t dir_sz = 0;
    uint8_t *dir_data = ext4ReadFile(sb, inode, &dir_sz);
    if (!dir_data || dir_sz == 0) return;
    for (size_t off = 0; off + 8u <= dir_sz;) {
        const uint32_t ino = rd32(dir_data + off);
        const uint16_t rec_len = rd16(dir_data + off + 4);
        const uint8_t elen = dir_data[off + 6];
        if (rec_len < 8u || off + rec_len > dir_sz) break;
        if (ino != 0 && elen > 0 && elen < 128u && off + 8u + elen <= dir_sz) {
            char name[128];
            memcpy(name, dir_data + off + 8, elen);
            name[elen] = '\0';
            if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
                char child_path[kVfsPathMax];
                uint8_t cinode[256] = {};
                snprintf(child_path, sizeof(child_path), "%s/%s", vfs_dir, name);
                if (ext4ReadInode(sb, ino, cinode, sizeof(cinode)) == 0) {
                    const uint16_t mode = rd16(cinode + 0) & 0xf000u;
                    if (mode == 0x4000u) {
                        ext4ImportDir(sb, ino, child_path, depth + 1, files_imported);
                    } else if (mode == 0x8000u) {
                        size_t fsz = 0;
                        uint8_t *fdata = ext4ReadFile(sb, cinode, &fsz);
                        if (vfsCreateFile(child_path, fdata, fsz) >= 0) (*files_imported)++;
                        if (fdata) IOFreeData(fdata, fsz);
                    }
                }
            }
        }
        off += rec_len;
    }
    IOFreeData(dir_data, dir_sz);
}

void vfsSeedFromPersist() {
    if (gVfsSeeded) return;
    gVfsSeeded = true;
    (void)vfsEnsureDir("/persist/data/pfm/licenses");
    (void)vfsEnsureDir("/persist/secnvm");

    uint8_t sb_buf[2048];
    if (persistRead(0, sb_buf, sizeof(sb_buf)) != 0) {
        IOLog("DadaQtee: persist partition unreadable; using empty VFS\n");
        return;
    }
    const uint8_t *s = sb_buf + 1024;
    const uint16_t magic = rd16(s + 0x38);
    const uint32_t log_bs = rd32(s + 0x18);
    const uint32_t incompat = rd32(s + 0x60);

    Ext4Sb sb = {};
    sb.block_size = (log_bs <= 4u) ? (1024u << log_bs) : 0;
    sb.inodes_count = rd32(s + 0x00);
    sb.inodes_per_grp = rd32(s + 0x28);
    sb.inode_size = rd16(s + 0x58);
    sb.desc_size = ((incompat & 0x80u) != 0) ? rd16(s + 0xfe) : 32u;

    if (magic != 0xef53u || sb.block_size < 1024u || sb.inodes_per_grp == 0 ||
        sb.inode_size < 128u || sb.inode_size > 1024u || sb.desc_size < 32u) {
        IOLog("DadaQtee: persist ext4 superblock invalid (magic=%#x bs=%u)\n", magic, sb.block_size);
        return;
    }

    uint32_t imported = 0;
    const uint32_t data_ino = ext4LookupChild(&sb, 2u, "data");
    const uint32_t pfm_ino = data_ino ? ext4LookupChild(&sb, data_ino, "pfm") : 0;
    if (pfm_ino) ext4ImportDir(&sb, pfm_ino, "/persist/data/pfm", 0, &imported);
    const uint32_t secnvm_ino = ext4LookupChild(&sb, 2u, "secnvm");
    if (secnvm_ino) ext4ImportDir(&sb, secnvm_ino, "/persist/secnvm", 0, &imported);

    native_dada_qtee_stats[7] = imported;
    IOLog("DadaQtee: seeded VFS from persist ext4: %u files (%zu bytes)\n",
          imported, gVfsTotalBytes);
}

/* ---- FS listener (lid 0x0a, libdrmfs.so contract) ---- */
void fsFillStat(uint8_t *rsp, const VfsNode *node) {
    bzero(rsp + 4, 96);
    wr64(rsp + 4, 1ULL);
    wr32(rsp + 20, node->is_dir ? 0040755u : 0100644u);
    wr32(rsp + 24, 1u);
    wr64(rsp + 48, (uint64_t)node->size);
    wr32(rsp + 56, 4096u);
    wr64(rsp + 60, (uint64_t)((node->size + 511u) / 512u));
    wr64(rsp + 92, node->ino);
    wrI32(rsp + 100, 0);
}

void listenerDispatchFs(uint8_t *buf, size_t buf_len) {
    if (buf_len < 512u) return;
    const uint32_t cmd = rd32(buf);
    char path[kVfsPathMax], path2[kVfsPathMax];
    native_dada_qtee_stats[5]++;

    switch (cmd) {
    case 514u: /* open */
    case 515u: /* openat */
    case 518u: /* creat */ {
        char raw[kVfsPathMax];
        const size_t path_off = (cmd == 515u) ? 8u : 4u;
        const uint32_t flags = (cmd == 518u)
            ? (kLinuxOCreat | kLinuxOWrOnly | kLinuxOTrunc)
            : rd32(buf + ((cmd == 515u) ? 0x108u : 0x104u));
        memcpy(raw, buf + path_off, sizeof(raw) - 1);
        raw[sizeof(raw) - 1] = '\0';
        vfsNormPath(raw, path, sizeof(path));

        int nidx = vfsFind(path);
        if (nidx < 0 && (flags & kLinuxOCreat) != 0) {
            nidx = vfsCreateFile(path, nullptr, 0);
        } else if (nidx >= 0 && (flags & kLinuxOCreat) != 0 && (flags & kLinuxOExcl) != 0) {
            gFsLastErrno = EEXIST;
            wr32(buf, cmd);
            wrI32(buf + 4, -1);
            return;
        }
        if (nidx < 0 || gVfsNodes[nidx].is_dir) {
            gFsLastErrno = (nidx < 0) ? ENOENT : EISDIR;
            wr32(buf, cmd);
            wrI32(buf + 4, -1);
            return;
        }
        if ((flags & kLinuxOTrunc) != 0) gVfsNodes[nidx].size = 0;

        int fd = -1;
        for (uint32_t i = 0; i < kVfsMaxFds; i++) {
            if (!gVfsFds[i].used) {
                gVfsFds[i].used = true;
                gVfsFds[i].node_idx = (uint32_t)nidx;
                gVfsFds[i].flags = flags;
                gVfsFds[i].offset = (flags & kLinuxOAppend) ? gVfsNodes[nidx].size : 0;
                fd = (int)(i + 1u);
                break;
            }
        }
        if (fd < 0) gFsLastErrno = EMFILE;
        wr32(buf, cmd);
        wrI32(buf + 4, fd);
        return;
    }
    case 517u: /* fcntl */ {
        const int32_t fd = (int32_t)rd32(buf + 4);
        const int32_t fcmd = (int32_t)rd32(buf + 8);
        int32_t ret = -1;
        if (fd >= 1 && (uint32_t)fd <= kVfsMaxFds && gVfsFds[fd - 1].used) {
            ret = (fcmd == 3) ? (int32_t)gVfsFds[fd - 1].flags : 0;
        } else {
            gFsLastErrno = EBADF;
        }
        wr32(buf, 517u);
        wrI32(buf + 4, ret);
        return;
    }
    case 519u: /* read */ {
        const int32_t fd = (int32_t)rd32(buf + 4);
        uint32_t count = rd32(buf + 8);
        if (buf_len < kFsMaxIo + 8u) return;
        if (fd < 1 || (uint32_t)fd > kVfsMaxFds || !gVfsFds[fd - 1].used) {
            gFsLastErrno = EBADF;
            wr32(buf, 519u);
            wrI32(buf + kFsMaxIo + 4u, -1);
            return;
        }
        VfsFd *f = &gVfsFds[fd - 1];
        VfsNode *n = &gVfsNodes[f->node_idx];
        if (count > kFsMaxIo) count = kFsMaxIo;
        const size_t avail = (f->offset < n->size) ? (n->size - f->offset) : 0;
        const size_t take = ((size_t)count < avail) ? (size_t)count : avail;
        if (take > 0 && n->data) {
            memcpy(buf + 4, n->data + f->offset, take);
            f->offset += take;
        }
        wr32(buf, 519u);
        wrI32(buf + kFsMaxIo + 4u, (int32_t)take);
        return;
    }
    case 520u: /* write (RAM-only, never touches flash) */ {
        const int32_t fd = (int32_t)rd32(buf + 4);
        uint32_t count = (buf_len >= kFsMaxIo + 12u) ? rd32(buf + kFsMaxIo + 8u) : 0;
        if (fd < 1 || (uint32_t)fd > kVfsMaxFds || !gVfsFds[fd - 1].used) {
            gFsLastErrno = EBADF;
            wr32(buf, 520u);
            wrI32(buf + 4, -1);
            return;
        }
        VfsFd *f = &gVfsFds[fd - 1];
        VfsNode *n = &gVfsNodes[f->node_idx];
        if (count > kFsMaxIo) count = kFsMaxIo;
        if ((f->flags & kLinuxOAppend) != 0) f->offset = n->size;
        const size_t need = f->offset + count;
        if (need > kVfsMaxFileSize) {
            gFsLastErrno = ENOSPC;
            wr32(buf, 520u);
            wrI32(buf + 4, -1);
            return;
        }
        if (need > n->cap) {
            size_t new_cap = (need + 4095u) & ~size_t(4095u);
            if (new_cap > kVfsMaxFileSize) new_cap = kVfsMaxFileSize;
            if (gVfsTotalBytes - n->cap + new_cap > kVfsMaxTotalMem) {
                gFsLastErrno = ENOSPC;
                wr32(buf, 520u);
                wrI32(buf + 4, -1);
                return;
            }
            auto *nbuf = static_cast<uint8_t *>(IOMallocZeroData(new_cap));
            if (!nbuf) {
                gFsLastErrno = ENOMEM;
                wr32(buf, 520u);
                wrI32(buf + 4, -1);
                return;
            }
            if (n->data) {
                memcpy(nbuf, n->data, n->size);
                IOFreeData(n->data, n->cap);
                gVfsTotalBytes -= n->cap;
            }
            n->data = nbuf;
            n->cap = new_cap;
            gVfsTotalBytes += new_cap;
        }
        if (count > 0) {
            memcpy(n->data + f->offset, buf + 8, count);
            f->offset += count;
            if (f->offset > n->size) n->size = f->offset;
        }
        wr32(buf, 520u);
        wrI32(buf + 4, (int32_t)count);
        return;
    }
    case 521u: /* close */ {
        const int32_t fd = (int32_t)rd32(buf + 4);
        int32_t ret = -1;
        if (fd >= 1 && (uint32_t)fd <= kVfsMaxFds && gVfsFds[fd - 1].used) {
            gVfsFds[fd - 1].used = false;
            ret = 0;
        } else {
            gFsLastErrno = EBADF;
        }
        wr32(buf, 521u);
        wrI32(buf + 4, ret);
        return;
    }
    case 522u: /* lseek */ {
        const int32_t fd = (int32_t)rd32(buf + 4);
        const int32_t off = (int32_t)rd32(buf + 8);
        const int32_t whence = (int32_t)rd32(buf + 12);
        int32_t ret = -1;
        if (fd >= 1 && (uint32_t)fd <= kVfsMaxFds && gVfsFds[fd - 1].used) {
            VfsFd *f = &gVfsFds[fd - 1];
            VfsNode *n = &gVfsNodes[f->node_idx];
            const int64_t target = (whence == 0) ? off :
                                   (whence == 1) ? ((int64_t)f->offset + off) :
                                   (whence == 2) ? ((int64_t)n->size + off) : -1;
            if (target >= 0 && (uint64_t)target <= kVfsMaxFileSize) {
                f->offset = (size_t)target;
                ret = (int32_t)target;
            } else {
                gFsLastErrno = EINVAL;
            }
        } else {
            gFsLastErrno = EBADF;
        }
        wr32(buf, 522u);
        wrI32(buf + 4, ret);
        return;
    }
    case 516u: /* unlinkat */
    case 524u: /* unlink */
    case 525u: /* rmdir */
    case 531u: /* remove */ {
        char raw[kVfsPathMax];
        const size_t path_off = (cmd == 516u) ? 8u : 4u;
        memcpy(raw, buf + path_off, sizeof(raw) - 1);
        raw[sizeof(raw) - 1] = '\0';
        vfsNormPath(raw, path, sizeof(path));
        const int idx = vfsFind(path);
        int32_t ret = -1;
        if (idx >= 0 && gVfsNodes[idx].is_dir) {
            const size_t plen = strlen(path);
            bool has_child = false;
            for (uint32_t i = 0; i < kVfsMaxNodes; i++) {
                if (gVfsNodes[i].used && i != (uint32_t)idx &&
                    strncmp(gVfsNodes[i].path, path, plen) == 0 &&
                    gVfsNodes[i].path[plen] == '/') {
                    has_child = true;
                    break;
                }
            }
            if (has_child) {
                gFsLastErrno = ENOTEMPTY;
                wr32(buf, cmd);
                wrI32(buf + 4, -1);
                return;
            }
        }
        if (idx >= 0) {
            if (gVfsNodes[idx].data) {
                IOFreeData(gVfsNodes[idx].data, gVfsNodes[idx].cap);
                gVfsTotalBytes -= gVfsNodes[idx].cap;
            }
            bzero(&gVfsNodes[idx], sizeof(gVfsNodes[idx]));
            ret = 0;
        } else {
            gFsLastErrno = ENOENT;
        }
        wr32(buf, cmd);
        wrI32(buf + 4, ret);
        return;
    }
    case 526u: /* fstat */ {
        const int32_t fd = (int32_t)rd32(buf + 4);
        wr32(buf, 526u);
        if (fd >= 1 && (uint32_t)fd <= kVfsMaxFds && gVfsFds[fd - 1].used) {
            fsFillStat(buf, &gVfsNodes[gVfsFds[fd - 1].node_idx]);
        } else {
            gFsLastErrno = EBADF;
            wrI32(buf + 100, -1);
        }
        return;
    }
    case 527u: /* lstat */ {
        char raw[kVfsPathMax];
        memcpy(raw, buf + 4, sizeof(raw) - 1);
        raw[sizeof(raw) - 1] = '\0';
        vfsNormPath(raw, path, sizeof(path));
        const int idx = vfsFind(path);
        wr32(buf, 527u);
        if (idx >= 0) {
            fsFillStat(buf, &gVfsNodes[idx]);
        } else {
            gFsLastErrno = ENOENT;
            wrI32(buf + 100, -1);
        }
        return;
    }
    case 528u: /* mkdir */ {
        char raw[kVfsPathMax];
        memcpy(raw, buf + 4, sizeof(raw) - 1);
        raw[sizeof(raw) - 1] = '\0';
        vfsNormPath(raw, path, sizeof(path));
        const int idx = vfsEnsureDir(path);
        wr32(buf, 528u);
        wrI32(buf + 4, idx >= 0 ? 0 : -1);
        return;
    }
    case 529u: /* testdir */ {
        char raw[kVfsPathMax];
        memcpy(raw, buf + 4, sizeof(raw) - 1);
        raw[sizeof(raw) - 1] = '\0';
        vfsNormPath(raw, path, sizeof(path));
        const int idx = vfsFind(path);
        wr32(buf, 529u);
        wrI32(buf + 4, (idx >= 0 && gVfsNodes[idx].is_dir) ? 1 : 0);
        return;
    }
    case 530u: /* telldir */ {
        char raw[kVfsPathMax];
        memcpy(raw, buf + 4, sizeof(raw) - 1);
        raw[sizeof(raw) - 1] = '\0';
        vfsNormPath(raw, path, sizeof(path));
        const int idx = vfsFind(path);
        if (idx < 0 || !gVfsNodes[idx].is_dir) gFsLastErrno = ENOENT;
        wr32(buf, 530u);
        wrI32(buf + 4, (idx >= 0 && gVfsNodes[idx].is_dir) ? 0 : -1);
        return;
    }
    case 532u: /* chown_chmod */
    case 533u: /* chmod */
    case 534u: /* sync */
    case 541u: /* end */
        wr32(buf, cmd);
        wrI32(buf + 4, 0);
        return;
    case 535u: /* rename */ {
        char raw1[kVfsPathMax], raw2[kVfsPathMax];
        memcpy(raw1, buf + 4, sizeof(raw1) - 1);
        raw1[sizeof(raw1) - 1] = '\0';
        memcpy(raw2, buf + 260, sizeof(raw2) - 1);
        raw2[sizeof(raw2) - 1] = '\0';
        vfsNormPath(raw1, path, sizeof(path));
        vfsNormPath(raw2, path2, sizeof(path2));
        const int src = vfsFind(path);
        const int dst = vfsFind(path2);
        int32_t ret = -1;
        if (src >= 0) {
            if (dst >= 0 && dst != src) {
                if (gVfsNodes[dst].data) {
                    IOFreeData(gVfsNodes[dst].data, gVfsNodes[dst].cap);
                    gVfsTotalBytes -= gVfsNodes[dst].cap;
                }
                bzero(&gVfsNodes[dst], sizeof(gVfsNodes[dst]));
            }
            strlcpy(gVfsNodes[src].path, path2, sizeof(gVfsNodes[src].path));
            ret = 0;
        } else {
            gFsLastErrno = ENOENT;
        }
        wr32(buf, 535u);
        wrI32(buf + 4, ret);
        return;
    }
    case 536u: /* file_get_partition_free_size */ {
        const uint64_t free_b = (gVfsTotalBytes < kVfsMaxTotalMem)
            ? (uint64_t)(kVfsMaxTotalMem - gVfsTotalBytes) : 0ULL;
        wr32(buf, 536u);
        wr64(buf + 4, free_b);
        wrI32(buf + 12, 0);
        return;
    }
    case 537u: /* opendir */ {
        char raw[kVfsPathMax];
        memcpy(raw, buf + 4, sizeof(raw) - 1);
        raw[sizeof(raw) - 1] = '\0';
        vfsNormPath(raw, path, sizeof(path));
        const int idx = vfsFind(path);
        wr32(buf, 537u);
        if (idx < 0 || !gVfsNodes[idx].is_dir) {
            gFsLastErrno = ENOENT;
            wr64(buf + 4, 0);
            wrI32(buf + 12, -3);
            return;
        }
        for (uint32_t d = 0; d < kVfsMaxDirs; d++) {
            if (!gVfsDirs[d].used) {
                gVfsDirs[d].used = true;
                strlcpy(gVfsDirs[d].prefix, path, sizeof(gVfsDirs[d].prefix));
                gVfsDirs[d].cursor = 0;
                wr64(buf + 4, (uint64_t)(d + 1u));
                wrI32(buf + 12, 0);
                return;
            }
        }
        gFsLastErrno = EMFILE;
        wr64(buf + 4, 0);
        wrI32(buf + 12, -1);
        return;
    }
    case 538u: /* readdir (283-byte packed response) */ {
        const uint64_t dh = rd64(buf + 4);
        bzero(buf, 284u);
        wr32(buf, 538u);
        if (dh == 0 || dh > kVfsMaxDirs || !gVfsDirs[dh - 1].used) {
            gFsLastErrno = EBADF;
            wrI32(buf + 279, -2);
            return;
        }
        VfsDir *dir = &gVfsDirs[dh - 1];
        const size_t plen = strlen(dir->prefix);
        while (dir->cursor < kVfsMaxNodes) {
            const VfsNode *n = &gVfsNodes[dir->cursor++];
            if (!n->used) continue;
            if (strncmp(n->path, dir->prefix, plen) != 0 || n->path[plen] != '/') continue;
            const char *child = n->path + plen + 1;
            if (*child == '\0' || strchr(child, '/') != nullptr) continue;
            wr64(buf + 4, n->ino);
            wr64(buf + 12, (uint64_t)dir->cursor);
            wr16(buf + 20, (uint16_t)(24u + strlen(child) + 1u));
            buf[22] = n->is_dir ? 4u : 8u;
            strlcpy(reinterpret_cast<char *>(buf + 23), child, 256u);
            wrI32(buf + 279, 0);
            return;
        }
        wr64(buf + 4, 0);
        wrI32(buf + 279, 0);
        return;
    }
    case 539u: /* closedir */ {
        const uint64_t dh = rd64(buf + 4);
        int32_t ret = -2;
        if (dh >= 1 && dh <= kVfsMaxDirs && gVfsDirs[dh - 1].used) {
            gVfsDirs[dh - 1].used = false;
            ret = 0;
        }
        wr32(buf, 539u);
        wrI32(buf + 4, ret);
        return;
    }
    case 540u: /* get_errno */
        wr32(buf, 540u);
        wrI32(buf + 4, gFsLastErrno);
        return;
    default:
        IOLog("DadaQtee: fs listener unhandled cmd=%u\n", cmd);
        wr32(buf, cmd);
        wrI32(buf + 4, -1);
        return;
    }
}

/* ---- RPMB listener (lid 0x2000, librpmb.so contract) ---- */
uint32_t gRpmbSizeMult = 0;
uint32_t gRpmbRelWr = 1u;
bool gRpmbInited = false;

void listenerDispatchRpmb(uint8_t *buf, size_t buf_len) {
    if (buf_len < 64u) return;
    const uint32_t cmd = rd32(buf);
    native_dada_qtee_stats[4]++;

    if (!gRpmbInited) {
        uint32_t sm = 0, rw = 0;
        if (native_ufs_rpmb_info(&sm, &rw) == 0 && rw > 0) {
            gRpmbSizeMult = sm;
            gRpmbRelWr = rw;
            gRpmbInited = true;
            IOLog("DadaQtee: UFS RPMB ready (size_mult=%u rel_wr=%u)\n", sm, rw);
        }
    }

    switch (cmd) {
    case 257u: /* RPMB_INIT */ {
        const uint32_t ver = rd32(buf + 4);
        const int32_t st = gRpmbInited ? 0 : -1;
        uint32_t rel_wr = gRpmbRelWr ? gRpmbRelWr : 1u;
        const uint32_t max_frames = (uint32_t)((buf_len - 20u) / 512u);
        if (rel_wr > max_frames) rel_wr = max_frames;
        wr32(buf + 0, 257u);
        wr32(buf + 4, ver >= 2u ? 2u : 1u);
        wrI32(buf + 8, st);
        wr32(buf + 12, gRpmbSizeMult);
        wr32(buf + 16, rel_wr);
        if (ver >= 2u) {
            wr32(buf + 20, 9u); /* UFS */
            bzero(buf + 24, 16u);
        }
        return;
    }
    case 258u: /* RPMB_READ */ {
        const uint32_t num_blks = rd32(buf + 4);
        const uint32_t req_off = rd32(buf + 12);
        const uint32_t max_chunk = gRpmbRelWr ? gRpmbRelWr : 1u;
        const uint32_t total_bytes = num_blks * 512u;
        if (num_blks == 0 || req_off >= buf_len || buf_len - req_off < 512u ||
            total_bytes > buf_len - 20u) {
            wrI32(buf + 4, -1);
            wr32(buf + 8, 0);
            wr32(buf + 12, 20u);
            return;
        }
        uint32_t num_reqs = (num_blks + max_chunk - 1u) / max_chunk;
        uint32_t req_bytes = num_reqs * 512u;
        if (req_bytes > buf_len - req_off) {
            req_bytes = 512u;
            num_reqs = 1u;
        }
        auto *req_copy = static_cast<uint8_t *>(IOMallocData(req_bytes));
        if (!req_copy) {
            wrI32(buf + 4, -1);
            wr32(buf + 8, 0);
            wr32(buf + 12, 20u);
            return;
        }
        memcpy(req_copy, buf + req_off, req_bytes);
        int e = 0;
        uint32_t done = 0;
        for (uint32_t r = 0; done < num_blks && e == 0; r++) {
            const uint32_t cnt = (max_chunk < num_blks - done) ? max_chunk : (num_blks - done);
            const uint32_t ridx = (r < num_reqs) ? r : 0;
            uint8_t *rf = req_copy + ridx * 512u;
            const uint16_t req_type = ((uint16_t)rf[510] << 8) | rf[511];
            const uint32_t spi_blks = (req_type == 0x0002u) ? 1u : cnt;
            e = native_ufs_rpmb_transfer(1, rf, 1u);
            if (e == 0) e = native_ufs_rpmb_transfer(0, buf + 20u + done * 512u, spi_blks);
            if (e != 0) {
                IOLog("DadaQtee: rpmb read failed (e=%d num_blks=%u cnt=%u spi_blks=%u req_type=%#04x)\n",
                      e, num_blks, cnt, spi_blks, req_type);
            }
            done += cnt;
        }
        IOFreeData(req_copy, req_bytes);
        wr32(buf + 0, 258u);
        wrI32(buf + 4, e == 0 ? 0 : -1);
        wr32(buf + 8, e == 0 ? total_bytes : 0);
        wr32(buf + 12, 20u);
        return;
    }
    case 259u: /* RPMB_WRITE */ {
        const uint32_t num_blks = rd32(buf + 4);
        const uint32_t req_off = rd32(buf + 12);
        uint32_t rel_wr = rd32(buf + 20);
        if (rel_wr == 0) rel_wr = 1u;
        if (num_blks == 0 || req_off >= buf_len || (uint64_t)num_blks * 512u > buf_len - req_off) {
            wrI32(buf + 4, -1);
            wr32(buf + 8, 0);
            wr32(buf + 12, 20u);
            return;
        }
        uint8_t result_req[512] = {};
        uint8_t resp_frame[512] = {};
        result_req[510] = 0x00u;
        result_req[511] = 0x05u; /* RPMB_REQ_RESULT_READ */
        int e = 0;
        uint32_t done = 0;
        while (done < num_blks && e == 0) {
            const uint32_t cnt = (rel_wr < num_blks - done) ? rel_wr : (num_blks - done);
            e = native_ufs_rpmb_transfer(1, buf + req_off + done * 512u, cnt);
            if (e == 0) e = native_ufs_rpmb_transfer(1, result_req, 1u);
            if (e == 0) e = native_ufs_rpmb_transfer(0, resp_frame, 1u);
            done += cnt;
        }
        if (e == 0) memcpy(buf + 20u, resp_frame, 512u);
        wr32(buf + 0, 259u);
        wrI32(buf + 4, e == 0 ? 0 : -1);
        wr32(buf + 8, e == 0 ? 512u : 0);
        wr32(buf + 12, 20u);
        return;
    }
    default:
        wr32(buf + 0, cmd);
        wrI32(buf + 4, -1);
        wr32(buf + 8, 0);
        wr32(buf + 12, 16u);
        return;
    }
}

/* ---- TIME listener (lid 0x0b, libdrmtime.so contract) ---- */
void unixToTm(uint64_t sec, int32_t tm_out[9]) {
    const int64_t days = (int64_t)(sec / 86400ULL);
    const int32_t rem = (int32_t)(sec % 86400ULL);
    const int64_t z = days + 719468LL;
    const int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    const uint32_t doe = (uint32_t)(z - era * 146097LL);
    const uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = (int64_t)yoe + era * 400LL;
    const uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint32_t mp = (5u * doy + 2u) / 153u;
    const uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
    const uint32_t m = mp < 10u ? mp + 3u : mp - 9u;
    if (m <= 2u) y++;
    const bool leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    const uint32_t yday = (m >= 3u) ? (doy + (leap ? 60u : 59u)) : (doy - 306u);

    tm_out[0] = rem % 60;
    tm_out[1] = (rem / 60) % 60;
    tm_out[2] = rem / 3600;
    tm_out[3] = (int32_t)d;
    tm_out[4] = (int32_t)(m - 1u);
    tm_out[5] = (int32_t)(y - 1900);
    tm_out[6] = (int32_t)((days + 4LL) % 7LL);
    tm_out[7] = (int32_t)yday;
    tm_out[8] = 0;
}

void listenerDispatchTime(uint8_t *buf, size_t buf_len) {
    if (buf_len < 64u) return;
    const uint32_t cmd = rd32(buf);
    native_dada_qtee_stats[6]++;
    clock_sec_t sec = 0;
    clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    const uint32_t nsec = (uint32_t)usec * 1000u;

    switch (cmd) {
    case 0x302u:
        wr32(buf + 0, 0);
        wr32(buf + 4, (uint32_t)sec);
        wr32(buf + 8, 0);
        wrI32(buf + 12, 0);
        return;
    case 0x303u: {
        int32_t tm[9];
        unixToTm((uint64_t)sec, tm);
        wr32(buf + 0, 0);
        for (int i = 0; i < 9; i++) wrI32(buf + 4 + i * 4, tm[i]);
        wrI32(buf + 40, 0);
        return;
    }
    case 0x304u:
        wr32(buf + 0, 0);
        wr64(buf + 4, (uint64_t)sec * 1000ULL + (uint64_t)(usec / 1000u));
        return;
    case 0x305u:
        wr32(buf + 0, 0);
        wr32(buf + 4, (uint32_t)sec);
        wr32(buf + 8, nsec);
        wrI32(buf + 12, 0);
        return;
    case 0x306u:
        wr32(buf + 0, 0);
        wrI32(buf + 4, 0);
        return;
    default:
        wr32(buf + 0, 0);
        wrI32(buf + 4, -1);
        return;
    }
}

/* ---- Core QTEE state ---- */
IOLock *gQteeLock = nullptr;
bool gReady = false;
bool gShmEnabled = false;
int gShmMode = 0; /* 0=unprobed, 1=hyp-self-owner, 2=hlos-vmid */
uint64_t gInvokeSmcId = kSmcInvoke;

QteeShm gInShm = {};
QteeShm gOutShm = {};

uint32_t gClientEnv = kObjNull;
uint32_t gAppLoader = kObjNull;
uint32_t gQwesCtrl  = kObjNull;
uint32_t gCpfmObj   = kObjNull;

QteeListener gListeners[kNumListeners] = {
    { 0x2000u, "rpmb", listenerDispatchRpmb, {}, 0, 0, 0, 0, false },
    { 0x000au, "fs",   listenerDispatchFs,   {}, 0, 0, 0, 0, false },
    { 0x000bu, "time", listenerDispatchTime, {}, 0, 0, 0, 0, false },
};

/* ---- Low-level ARM SMCCC SMC64 transport ---- */
int64_t qteeSmc64(uint64_t smc_id, uint64_t arginfo,
                  uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                  uint64_t *r1_out, uint64_t *r2_out, uint64_t *r3_out) {
    uint64_t x0 = smc_id, x1 = arginfo, x2 = a0, x3 = a1, x4 = a2, x5 = a3, x6 = 0;
    unsigned busy_tries = 0;

    for (unsigned tries = 0; tries < 2000u; tries++) {
        register uint64_t rx0 __asm__("x0") = x0;
        register uint64_t rx1 __asm__("x1") = x1;
        register uint64_t rx2 __asm__("x2") = x2;
        register uint64_t rx3 __asm__("x3") = x3;
        register uint64_t rx4 __asm__("x4") = x4;
        register uint64_t rx5 __asm__("x5") = x5;
        register uint64_t rx6 __asm__("x6") = x6;
        register uint64_t rx7 __asm__("x7") = 0;

        __asm__ volatile("smc #0"
            : "+r"(rx0), "+r"(rx1), "+r"(rx2), "+r"(rx3),
              "+r"(rx4), "+r"(rx5), "+r"(rx6), "+r"(rx7)
            :
            : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");

        if (rx0 == 1ULL) {
            /* QCOM_SCM_INTERRUPTED */
            x0 = 1ULL;
            x6 = rx6;
            IOSleep(1);
            continue;
        }
        const int64_t sr0 = (rx0 >> 32) == 0 ? (int64_t)(int32_t)rx0 : (int64_t)rx0;
        if (sr0 == 2LL) {
            /* QCOM_SCM_WAITQ_SLEEP: brief sleep then resume with smc_call_ctx in x2 */
            IOSleep(1);
            x0 = kSmcWaitqResume;
            x1 = 1u;
            x2 = rx2;
            x3 = x4 = x5 = x6 = 0;
            continue;
        }
        if ((sr0 == -12 || sr0 == -3145800) && busy_tries < 200u) {
            busy_tries++;
            x0 = smc_id; x1 = arginfo; x2 = a0; x3 = a1; x4 = a2; x5 = a3; x6 = 0;
            IOSleep(20);
            continue;
        }
        if (r1_out) *r1_out = rx1;
        if (r2_out) *r2_out = rx2;
        if (r3_out) *r3_out = rx3;
        return sr0;
    }
    return -ETIMEDOUT;
}

/* ---- ShmBridge management ---- */
void shmEnable() {
    uint64_t r1 = 0;
    const int64_t sr = qteeSmc64(kSmcShmEnable, 0, 0, 0, 0, 0, &r1, nullptr, nullptr);
    const int64_t st = (sr != 0) ? sr : (int64_t)(int32_t)r1;
    if (st == 0 || st == 15) gShmEnabled = true;
    else if (st == kShmNotSupported) gShmEnabled = false;
    else gShmEnabled = true;
    IOLog("DadaQtee: shmbridge enable sr=%lld r1=%lld -> enabled=%u\n",
          (long long)sr, (long long)r1, gShmEnabled ? 1u : 0u);
}

int shmCreateTry(uint64_t pa, size_t size, int mode, uint64_t *handle_out) {
    uint64_t a0, a1, a2, a3, r1 = 0, r2 = 0;
    if (mode == 1) {
        a0 = pa;
        a1 = pa | kPermRw;
        a2 = (uint64_t)size | (1ULL << 1) | ((uint64_t)kPermRw << 2);
        a3 = 0ULL;
    } else {
        a0 = pa | kPermRw;
        a1 = pa | kPermRw;
        a2 = (uint64_t)size | (1ULL << 9);
        a3 = kVmidHlos;
    }
    const int64_t sr = qteeSmc64(kSmcShmCreate, 4ULL, a0, a1, a2, a3, &r1, &r2, nullptr);
    if (sr == 0 && (int32_t)r1 == 0) {
        *handle_out = r2;
        return 0;
    }
    IOLog("DadaQtee: shmbridge create mode=%d pa=%#llx sz=%zu failed (sr=%lld r1=%lld)\n",
          mode, (unsigned long long)pa, size, (long long)sr, (long long)(int32_t)r1);
    return EIO;
}

int shmAlloc(QteeShm *shm, size_t size) {
    bzero(shm, sizeof(*shm));
    const size_t alloc_sz = (size + 4095u) & ~size_t(4095u);
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        alloc_sz, 0x0000FFFFFFFFF000ULL);
    if (!md) return ENOMEM;
    if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        md->release();
        return EIO;
    }
    IOByteCount seg_len = 0;
    const addr64_t pa = md->getPhysicalSegment(0, &seg_len, kIOMemoryMapperNone);
    auto *va = static_cast<uint8_t *>(md->getBytesNoCopy());
    if (!pa || !va || seg_len < alloc_sz) {
        md->complete(kIODirectionInOut);
        md->release();
        return EFAULT;
    }
    bzero(va, alloc_sz);
    FlushPoC_DcacheRegion((vm_offset_t)va, alloc_sz);
    shm->md = md;
    shm->va = va;
    shm->pa = (uint64_t)pa;
    shm->size = alloc_sz;

    if (gShmEnabled) {
        int e = EIO;
        if (gShmMode != 0) {
            e = shmCreateTry(shm->pa, alloc_sz, gShmMode, &shm->bridge_handle);
        } else if (shmCreateTry(shm->pa, alloc_sz, 1, &shm->bridge_handle) == 0) {
            gShmMode = 1;
            e = 0;
        } else if (shmCreateTry(shm->pa, alloc_sz, 2, &shm->bridge_handle) == 0) {
            gShmMode = 2;
            e = 0;
        }
        if (e == 0) shm->registered = true;
        else gShmEnabled = false;
    }
    return 0;
}

/* ---- Inbound callback dispatcher ---- */
void handleInboundCb() {
    auto *cb = reinterpret_cast<QteeCbReq *>(gOutShm.va);
    const uint32_t h = cb->hdr.tzhandle;
    const uint32_t op = cb->hdr.op & 0xffffu;
    const uint32_t counts = cb->hdr.counts;

    if (!handleIsLocal(h)) {
        cb->result = kObjErrBadObj;
        return;
    }
    const uint16_t srvr = handleSrvr(h);
    const uint16_t objid = handleObjId(h);

    if (srvr == kKrnlSrvrId) {
        switch (op) {
        case 0u: /* MAP_REGION */ {
            if (counts != countsPack(0, 1, 1, 1) ||
                cb->args[0].b.offset + sizeof(QteeMapInfo) > gOutShm.size) {
                cb->result = kObjErrInvalid;
                return;
            }
            const uint32_t rgn_h = (uint32_t)cb->args[1].handle;
            const uint16_t rgn_idx = handleObjId(rgn_h);
            if (!handleIsLocal(rgn_h) || handleSrvr(rgn_h) != kMemRgnSrvrId ||
                rgn_idx < 1u || rgn_idx > kNumListeners) {
                cb->result = kObjErrBadObj;
                return;
            }
            QteeListener *l = &gListeners[rgn_idx - 1u];
            QteeMapInfo info = { l->shm.pa, (uint64_t)l->shm.size, kPermRw };
            memcpy(gOutShm.va + cb->args[0].b.offset, &info, sizeof(info));
            cb->args[2].handle = (int32_t)l->mem_map_handle;
            cb->result = kObjOk;
            return;
        }
        case 1u: /* YIELD */
            cb->result = kObjOk;
            return;
        case 2u: /* SLEEP */ {
            if (counts == countsPack(1, 0, 0, 0) &&
                cb->args[0].b.size >= sizeof(uint32_t) &&
                cb->args[0].b.offset + sizeof(uint32_t) <= gOutShm.size) {
                uint32_t ms = rd32(gOutShm.va + cb->args[0].b.offset);
                if (ms > 5000u) ms = 5000u;
                IOSleep(ms);
                cb->result = kObjOk;
            } else {
                cb->result = kObjErrInvalid;
            }
            return;
        }
        default:
            cb->result = kObjErrInvalid;
            return;
        }
    }

    if (srvr == kMemMapSrvrId || srvr == kMemRgnSrvrId) {
        cb->result = (op == kOpRelease || op == kOpRetain) ? kObjOk : kObjErrInvalid;
        return;
    }

    if (srvr == kCbObjSrvrId && objid >= 1u && objid <= kNumListeners) {
        QteeListener *l = &gListeners[objid - 1u];
        if (op == 0u) {
            FlushPoC_DcacheRegion((vm_offset_t)l->shm.va, l->shm.size);
            l->dispatch(l->shm.va, l->shm.size);
            FlushPoC_DcacheRegion((vm_offset_t)l->shm.va, l->shm.size);
            if (counts == 0x4020u) {
                cb->args[0].b.size &= ~3u;
                if (cb->args[1].b.size >= 4u && cb->args[1].b.offset + 4u <= gOutShm.size)
                    wr32(gOutShm.va + cb->args[1].b.offset, 0);
                for (int i = 2; i < 6; i++) cb->args[i].handle = 0;
            }
            cb->result = kObjOk;
            return;
        }
        if (op == 1u || op == kOpRetain || op == kOpRelease) {
            cb->result = kObjOk;
            return;
        }
        cb->result = kObjErrInvalid;
        return;
    }

    cb->result = kObjErrBadObj;
}

/* ---- SMCInvoke object invocation ---- */
struct BufArg {
    void *ptr;
    size_t size;
    size_t out_len;
};

int qteeInvoke(uint32_t obj, uint32_t op,
               BufArg *bi, uint32_t n_bi,
               BufArg *bo, uint32_t n_bo,
               const uint32_t *oi, uint32_t n_oi,
               uint32_t *oo, uint32_t n_oo,
               int32_t *obj_result_out) {
    const uint32_t n_total = n_bi + n_bo + n_oi + n_oo;
    if (n_total > kMaxArgs || !gInShm.va || !gOutShm.va) return EINVAL;

    bzero(gInShm.va, gInShm.size);
    bzero(gOutShm.va, gOutShm.size);

    auto *hdr = reinterpret_cast<QteeMsgHdr *>(gInShm.va);
    auto *args = reinterpret_cast<QteeTzArg *>(gInShm.va + sizeof(*hdr));
    size_t off = align8(sizeof(*hdr) + (size_t)n_total * sizeof(*args));
    uint32_t idx = 0;

    hdr->tzhandle = obj;
    hdr->op = op;
    hdr->counts = countsPack(n_bi, n_bo, n_oi, n_oo);

    for (uint32_t i = 0; i < n_bi; i++, idx++) {
        if (off + bi[i].size > gInShm.size) return E2BIG;
        args[idx].b.offset = (uint32_t)off;
        args[idx].b.size = (uint32_t)bi[i].size;
        if (bi[i].size > 0 && bi[i].ptr) memcpy(gInShm.va + off, bi[i].ptr, bi[i].size);
        off += align8(bi[i].size);
    }
    for (uint32_t i = 0; i < n_bo; i++, idx++) {
        if (off + bo[i].size > gInShm.size) return E2BIG;
        bo[i].out_len = 0;
        args[idx].b.offset = (uint32_t)off;
        args[idx].b.size = (uint32_t)bo[i].size;
        off += align8(bo[i].size);
    }
    for (uint32_t i = 0; i < n_oi; i++, idx++) args[idx].handle = (int32_t)oi[i];
    for (uint32_t i = 0; i < n_oo; i++, idx++) args[idx].handle = 0;

    FlushPoC_DcacheRegion((vm_offset_t)gInShm.va, gInShm.size);
    FlushPoC_DcacheRegion((vm_offset_t)gOutShm.va, gOutShm.size);

    uint64_t resp_type = 0, r2 = 0, r3 = 0;
    int64_t sr = qteeSmc64(gInvokeSmcId, kInvokeParamId,
                           gInShm.pa, gInShm.size, gOutShm.pa, gOutShm.size,
                           &resp_type, &r2, &r3);
    if (sr == -1 && gInvokeSmcId == kSmcInvoke) {
        gInvokeSmcId = kSmcInvokeLegacy;
        sr = qteeSmc64(gInvokeSmcId, kInvokeParamId,
                       gInShm.pa, gInShm.size, gOutShm.pa, gOutShm.size,
                       &resp_type, &r2, &r3);
    }
    if (sr != 0) {
        IOLog("DadaQtee: smc invoke obj=%u op=%u failed sr=%lld\n", obj, op, (long long)sr);
        return EIO;
    }

    uint32_t cb_iter = 0;
    while (resp_type == kResultInboundReq) {
        if (++cb_iter > kMaxCallbacks) {
            IOLog("DadaQtee: exceeded max inbound callbacks\n");
            return ELOOP;
        }
        FlushPoC_DcacheRegion((vm_offset_t)gOutShm.va, gOutShm.size);
        handleInboundCb();
        FlushPoC_DcacheRegion((vm_offset_t)gOutShm.va, gOutShm.size);

        sr = qteeSmc64(kSmcCbRsp, kCbRspParamId, gOutShm.pa, gOutShm.size, 0, 0,
                       &resp_type, &r2, &r3);
        if (sr != 0) {
            IOLog("DadaQtee: smc cb_rsp failed sr=%lld\n", (long long)sr);
            return EIO;
        }
    }

    FlushPoC_DcacheRegion((vm_offset_t)gInShm.va, gInShm.size);
    const int32_t obj_res = (int32_t)r2;
    if (obj_result_out) *obj_result_out = obj_res;
    if (obj_res != kObjOk) {
        IOLog("DadaQtee: invoke obj=%u op=%u -> resp=%llu res=%d cbs=%u\n",
              obj, op, (unsigned long long)resp_type, obj_res, cb_iter);
        return 0;
    }

    for (uint32_t i = 0; i < n_bo; i++) {
        const uint32_t ai = n_bi + i;
        const uint32_t roff = args[ai].b.offset;
        const uint32_t rlen = args[ai].b.size;
        if (roff > gInShm.size || rlen > gInShm.size - roff) return EPROTO;
        const size_t copy_len = ((size_t)rlen < bo[i].size) ? (size_t)rlen : bo[i].size;
        if (copy_len > 0 && bo[i].ptr) memcpy(bo[i].ptr, gInShm.va + roff, copy_len);
        bo[i].out_len = copy_len;
    }
    for (uint32_t i = 0; i < n_oo; i++) {
        oo[i] = (uint32_t)args[n_bi + n_bo + n_oi + i].handle;
    }
    return 0;
}

int clientEnvOpen(uint32_t uid, uint32_t *obj_out) {
    uint32_t uid_le = uid;
    BufArg bi = { &uid_le, sizeof(uid_le), 0 };
    int32_t res = -1;
    const int e = qteeInvoke(gClientEnv, kClientEnvOpOpen, &bi, 1, nullptr, 0,
                             nullptr, 0, obj_out, 1, &res);
    if (e != 0 || res != kObjOk || *obj_out == kObjNull) {
        IOLog("DadaQtee: IClientEnv_open(uid=%u) failed (e=%d res=%d obj=%u)\n",
              uid, e, res, *obj_out);
        return e != 0 ? e : EIO;
    }
    return 0;
}

} /* namespace */

extern "C" int dada_qtee_init(void) {
    if (!gQteeLock) gQteeLock = IOLockAlloc();
    if (!gQteeLock) return ENOMEM;

    IOLockLock(gQteeLock);
    if (gReady) {
        IOLockUnlock(gQteeLock);
        return 0;
    }

    vfsSeedFromPersist();

    if (!gInShm.va && !gOutShm.va) shmEnable();
    if (!gInShm.va && shmAlloc(&gInShm, kMsgBufSize) != 0) {
        IOLockUnlock(gQteeLock);
        return ENOMEM;
    }
    if (!gOutShm.va && shmAlloc(&gOutShm, kMsgBufSize) != 0) {
        IOLockUnlock(gQteeLock);
        return ENOMEM;
    }

    if (gClientEnv == kObjNull) {
        uint32_t cred = kObjNull;
        int32_t res = -1;
        int e = qteeInvoke(kObjRoot, kRootOpRegCred, nullptr, 0, nullptr, 0,
                           &cred, 1, &gClientEnv, 1, &res);
        if (e == 0 && res == kObjErrInvalid) {
            e = qteeInvoke(kObjRoot, kRootOpRegLegacy, nullptr, 0, nullptr, 0,
                           &cred, 1, &gClientEnv, 1, &res);
        }
        if (e != 0 || res != kObjOk || gClientEnv == kObjNull) {
            IOLog("DadaQtee: root clientEnv open failed (e=%d res=%d)\n", e, res);
            IOLockUnlock(gQteeLock);
            return e != 0 ? e : EIO;
        }
        IOLog("DadaQtee: clientEnv opened (handle=%u shm_mode=%d)\n", gClientEnv, gShmMode);
    }

    for (uint32_t i = 0; i < kNumListeners; i++) {
        QteeListener *l = &gListeners[i];
        if (l->active) continue;
        if (!l->shm.va && shmAlloc(&l->shm, kListenerBufSize) != 0) {
            IOLog("DadaQtee: listener %s shm alloc failed\n", l->name);
            IOLockUnlock(gQteeLock);
            return ENOMEM;
        }
        l->cbo_handle = handleMakeLocal(kCbObjSrvrId, (uint16_t)(i + 1u));
        l->mem_rgn_handle = handleMakeLocal(kMemRgnSrvrId, (uint16_t)(i + 1u));
        l->mem_map_handle = handleMakeLocal(kMemMapSrvrId, (uint16_t)(i + 1u));

        if (clientEnvOpen(kUidRegListener, &l->reg_obj) != 0) {
            IOLockUnlock(gQteeLock);
            return EIO;
        }
        uint32_t lid = l->lid;
        BufArg bi = { &lid, sizeof(lid), 0 };
        uint32_t oi[2] = { l->cbo_handle, l->mem_rgn_handle };
        int32_t res = -1;
        int e = qteeInvoke(l->reg_obj, 0u, &bi, 1, nullptr, 0, oi, 2, nullptr, 0, &res);
        if (e == 0 && res == kObjErrBusy) {
            /* Deregister stale UEFI QseeComDxe listener when ExitBootServices was skipped. */
            uint64_t dr1 = 0;
            const int64_t dsr = qteeSmc64(kSmcQseosDeregLid, 1ULL, lid, 0, 0, 0,
                                          &dr1, nullptr, nullptr);
            IOLog("DadaQtee: QSEOS deregister lid=%#x -> sr=%lld r1=%lld\n",
                  lid, (long long)dsr, (long long)(int32_t)dr1);
            res = -1;
            e = qteeInvoke(l->reg_obj, 0u, &bi, 1, nullptr, 0, oi, 2, nullptr, 0, &res);
        }
        if (e != 0 || res != kObjOk) {
            IOLog("DadaQtee: register listener %s (lid=%#x) failed (e=%d res=%d)\n",
                  l->name, l->lid, e, res);
            continue;
        }
        l->active = true;
        IOLog("DadaQtee: listener %s (lid=%#x) registered (reg=%u pa=%#llx)\n",
              l->name, l->lid, l->reg_obj, (unsigned long long)l->shm.pa);
    }

    if (gQwesCtrl == kObjNull) {
        if (gAppLoader == kObjNull && clientEnvOpen(kUidAppLoader, &gAppLoader) != 0) {
            IOLockUnlock(gQteeLock);
            return EIO;
        }
        char app_name[4] = { 'q', 'w', 'e', 's' };
        BufArg bi = { app_name, sizeof(app_name), 0 };
        int32_t res = -1;
        const int e = qteeInvoke(gAppLoader, kAppLoaderOpEmbed, &bi, 1, nullptr, 0,
                                 nullptr, 0, &gQwesCtrl, 1, &res);
        if (e != 0 || res != kObjOk || gQwesCtrl == kObjNull) {
            IOLog("DadaQtee: IAppLoader_loadEmbedded(qwes) failed (e=%d res=%d)\n", e, res);
        } else {
            IOLog("DadaQtee: embedded qwes TA loaded (ctrl=%u)\n", gQwesCtrl);
        }
    }

    if (gCpfmObj == kObjNull) {
        if (clientEnvOpen(kUidCpfm, &gCpfmObj) != 0) {
            IOLockUnlock(gQteeLock);
            return EIO;
        }
    }

    gReady = true;
    native_dada_qtee_stats[0] = 1u;
    IOLog("DadaQtee: CPFM (UID 119) ready (handle=%u rpmb=%u fs=%u time=%u)\n",
          gCpfmObj, native_dada_qtee_stats[4], native_dada_qtee_stats[5],
          native_dada_qtee_stats[6]);
    IOLockUnlock(gQteeLock);
    return 0;
}

extern "C" bool dada_qtee_ready(void) {
    return gReady;
}

extern "C" int dada_qtee_pfm_check(bool is_secure, const uint8_t *req, size_t req_len,
                                   uint8_t *resp_out, size_t resp_cap, size_t *resp_len_out) {
    if (!req || req_len == 0 || !resp_out || resp_cap == 0 || !resp_len_out) return -EINVAL;
    *resp_len_out = 0;

    if (!gReady) {
        const int ie = dada_qtee_init();
        if (ie != 0) return -ie;
    }

    IOLockLock(gQteeLock);
    native_dada_qtee_stats[1]++;
    const uint32_t op = is_secure ? kCpfmOpCheckSec : kCpfmOpCheckFids;
    int32_t res = -1;
    int e = EIO;

    for (unsigned attempt = 0; attempt < 5u; attempt++) {
        BufArg bi = { const_cast<uint8_t *>(req), req_len, 0 };
        BufArg bo = { resp_out, resp_cap, 0 };
        res = -1;
        e = qteeInvoke(gCpfmObj, op, &bi, 1, &bo, 1, nullptr, 0, nullptr, 0, &res);
        if (e == 0 && res == kObjOk) {
            *resp_len_out = bo.out_len;
            native_dada_qtee_stats[2]++;
            IOLockUnlock(gQteeLock);
            return 0;
        }
        if (e == 0 && res == kObjErrBusy && attempt + 1u < 5u) {
            IOSleep(1000);
            continue;
        }
        break;
    }

    native_dada_qtee_stats[3]++;
    IOLog("DadaQtee: CPFM op=%u failed (e=%d res=%d rpmb=%u fs=%u time=%u)\n",
          op, e, res, native_dada_qtee_stats[4], native_dada_qtee_stats[5],
          native_dada_qtee_stats[6]);
    IOLockUnlock(gQteeLock);
    return e != 0 ? -e : (res != 0 ? res : -EIO);
}
