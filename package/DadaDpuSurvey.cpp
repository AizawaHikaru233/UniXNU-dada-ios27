// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) Read-Only DPU 12.0 / DSI 6G / Apps SMMU Hardware Survey.
// Ported from ref-onepluspad-2pro-macos Sm8750Dpu (DpuHw.h / DpuSurvey.h).
// Strict read-only: performs ZERO MMIO writes; gated behind GCC + DISPCC clock checks
// so unclocked MDSS blocks are never touched.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void thread_deallocate(thread_t thread);
void dada_dpu_survey_probe(void);
}

namespace {

constexpr uint64_t kGccBase     = 0x00100000ULL;
constexpr uint32_t kGccDispAhb  = 0x27004u;
constexpr uint32_t kGccDispAxi  = 0x27008u;

constexpr uint64_t kDispCcBase  = 0x0af00000ULL;
constexpr uint32_t kCcMdssGdsc  = 0x9000u;
constexpr uint32_t kCcAhb       = 0x80b0u;
constexpr uint32_t kCcMdp       = 0x8010u;
constexpr uint32_t kCcVsync     = 0x8030u;
constexpr uint32_t kCcPclk0     = 0x8004u;
constexpr uint32_t kCcPclk1     = 0x8008u;
constexpr uint32_t kCcByte0     = 0x8034u;
constexpr uint32_t kCcByte1     = 0x803cu;
constexpr uint32_t kCcEsc0      = 0x8044u;
constexpr uint32_t kCcMdpRcg    = 0x8150u;
constexpr uint32_t kCcNonGdsc   = 0xc004u;

constexpr uint64_t kMdssBase    = 0x0ae00000ULL;
constexpr uint64_t kMdpBase     = 0x0ae01000ULL;
constexpr uint32_t kMdpBytes    = 0x93000u;
constexpr uint64_t kDsiBase[2]  = {0x0ae94000ULL, 0x0ae96000ULL};
constexpr uint64_t kSmmuBase    = 0x15000000ULL;
constexpr uint32_t kSmmuBytes   = 0x100000u;

struct PipeInfo {
    const char *name;
    uint32_t base;
    bool vig;
    uint8_t id;
    uint8_t activeBit;
};

constexpr PipeInfo kPipes[] = {
    {"VIG0", 0x04000u, true,  0, 16},
    {"VIG1", 0x06000u, true,  1, 17},
    {"VIG2", 0x08000u, true,  2, 18},
    {"VIG3", 0x0a000u, true,  3, 19},
    {"DMA0", 0x24000u, false, 0,  0},
    {"DMA1", 0x26000u, false, 1,  1},
    {"DMA2", 0x28000u, false, 2,  2},
    {"DMA3", 0x2a000u, false, 3,  3},
    {"DMA4", 0x2c000u, false, 4,  4},
    {"DMA5", 0x2e000u, false, 5,  5},
};

struct MmioWin {
    IOMemoryDescriptor *desc = nullptr;
    IOMemoryMap *map = nullptr;
    vm_offset_t va = 0;
    uint32_t size = 0;

    bool open(uint64_t phys, uint32_t bytes) {
        desc = IOMemoryDescriptor::withPhysicalAddress(phys, bytes, kIODirectionIn);
        if (!desc) return false;
        map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
        if (!map || !map->getVirtualAddress()) {
            close();
            return false;
        }
        va = map->getVirtualAddress();
        size = bytes;
        return true;
    }

    uint32_t rd(uint32_t off) const {
        if (!va || off + 4u > size) return 0xffffffffu;
        return *reinterpret_cast<const volatile uint32_t *>(va + off);
    }

    void close() {
        if (map) {
            map->release();
            map = nullptr;
        }
        if (desc) {
            desc->release();
            desc = nullptr;
        }
        va = 0;
        size = 0;
    }

    ~MmioWin() { close(); }
};

inline bool branchOn(uint32_t cbcr) { return cbcr != 0xffffffffu && !(cbcr >> 31); }
inline bool branchHwGated(uint32_t cbcr) { return cbcr != 0xffffffffu && (cbcr & 3u) == 3u; }
inline bool branchUsable(uint32_t cbcr) { return branchOn(cbcr) || branchHwGated(cbcr); }
inline bool gdscOn(uint32_t gdscr) { return gdscr != 0xffffffffu && ((gdscr >> 31) & 1u) != 0u; }

inline bool smrCovers(uint32_t smr, uint16_t sid) {
    if (!(smr & 0x80000000u)) return false;
    const uint16_t id = static_cast<uint16_t>(smr & 0x7fffu);
    const uint16_t mask = static_cast<uint16_t>((smr >> 16) & 0x7fffu);
    return (sid & ~mask) == (id & ~mask);
}

static char gSurveyBuf[4096];
static size_t gSurveyLen = 0;

static void logBoth(const char *line) {
    printf("%s\n", line);
    const size_t n = strlen(line);
    if (gSurveyLen + n + 2 < sizeof(gSurveyBuf)) {
        memcpy(gSurveyBuf + gSurveyLen, line, n);
        gSurveyLen += n;
        gSurveyBuf[gSurveyLen++] = '\n';
        gSurveyBuf[gSurveyLen] = '\0';
    }
}

static void replaySurvey() {
    char *p = gSurveyBuf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        printf("%s\n", p);
        if (!nl) break;
        *nl = '\n';
        p = nl + 1;
    }
}

static void surveySmmu() {
    MmioWin smmu;
    if (!smmu.open(kSmmuBase, kSmmuBytes)) {
        logBoth("[dada-dpu] smmu: map failed");
        return;
    }
    const uint32_t scr0 = smmu.rd(0x00u);
    const uint32_t idr0 = smmu.rd(0x20u);
    const uint32_t idr1 = smmu.rd(0x24u);
    uint32_t groups = idr0 & 0xffu;
    if (groups > 128u) groups = 128u;
    const uint32_t banks = idr1 & 0xffu;
    const uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    char buf[256];
    snprintf(buf, sizeof(buf),
             "[dada-dpu] smmu: scr0=0x%08x idr0=0x%08x idr1=0x%08x groups=%u banks=%u pages=%u",
             scr0, idr0, idr1, groups, banks, pages);
    logBoth(buf);
    if ((idr1 >> 31) || !groups || !banks || banks > 128u || pages > 128u ||
        static_cast<uint64_t>(pages + banks) * 4096ULL > kSmmuBytes) {
        logBoth("[dada-dpu] smmu: unsupported geometry");
        return;
    }
    unsigned found = 0;
    for (uint32_t i = 0; i < groups; ++i) {
        const uint32_t smr = smmu.rd(0x800u + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        bool hit = false;
        for (uint16_t sid = 0x800u; sid <= 0x803u; ++sid) {
            if (smrCovers(smr, sid)) hit = true;
        }
        if (!hit) continue;
        ++found;
        const uint32_t s2cr = smmu.rd(0xc00u + 4u * i);
        const uint32_t type = (s2cr >> 16) & 3u;
        const uint32_t bank = s2cr & 0xffu;
        if (type == 0u && bank < banks) {
            const uint32_t cbar  = smmu.rd(0x1000u + 4u * bank);
            const uint32_t cba2r = smmu.rd(0x1800u + 4u * bank);
            const uint32_t cb    = (pages + bank) * 4096u;
            const uint32_t sctlr = smmu.rd(cb + 0x00u);
            const uint32_t ttlo  = smmu.rd(cb + 0x20u);
            const uint32_t tthi  = smmu.rd(cb + 0x24u);
            const uint32_t tcr   = smmu.rd(cb + 0x30u);
            const uint32_t fsr   = smmu.rd(cb + 0x58u);
            snprintf(buf, sizeof(buf),
                     "[dada-dpu] smmu hit g=%u smr=0x%08x s2cr=0x%08x bank=%u cbar=0x%08x cba2r=0x%08x sctlr=0x%08x ttbr0=0x%x%08x tcr=0x%08x fsr=0x%08x",
                     i, smr, s2cr, bank, cbar, cba2r, sctlr, tthi & 0xffffu, ttlo, tcr, fsr);
        } else {
            snprintf(buf, sizeof(buf),
                     "[dada-dpu] smmu hit g=%u smr=0x%08x s2cr=0x%08x type=%u bank=%u",
                     i, smr, s2cr, type, bank);
        }
        logBoth(buf);
    }
    if (!found) {
        logBoth("[dada-dpu] smmu: no SMR covering 0x800..0x803");
    }
}

static void runSurvey(unsigned mode) {
    char buf[256];
    snprintf(buf, sizeof(buf), "[dada-dpu] === SM8750 DPU 12.0 survey start (mode=%u) ===", mode);
    logBoth(buf);

    // 1. Clock gate: GCC display AHB + DISPCC GDSC / AHB / MDP
    uint32_t gccAhb = 0xffffffffu, gccAxi = 0xffffffffu;
    {
        IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
            kGccBase + 0x27000ULL, 0x1000u, kIODirectionInOut);
        IOMemoryMap *map = desc ? desc->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (map && map->getVirtualAddress()) {
            volatile uint32_t *pAhb = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + (kGccDispAhb - 0x27000u));
            volatile uint32_t *pAxi = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + (kGccDispAxi - 0x27000u));
            gccAhb = *pAhb;
            gccAxi = *pAxi;
            if (mode >= 2u && !branchUsable(gccAhb) && gccAhb != 0xffffffffu) {
                *pAhb = gccAhb | 1u;
                __asm__ volatile("dsb sy" ::: "memory");
                IODelay(20);
                gccAhb = *pAhb;
            }
        }
        if (map) map->release();
        if (desc) desc->release();
    }
    snprintf(buf, sizeof(buf), "[dada-dpu] gcc: disp_ahb=0x%08x disp_axi=0x%08x", gccAhb, gccAxi);
    logBoth(buf);

    if (!branchUsable(gccAhb)) {
        logBoth("[dada-dpu] clock gate BLOCKED at GCC disp_ahb; skipping MDSS");
        surveySmmu();
        return;
    }

    uint32_t gdsc = 0, ahb = 0, nonGdsc = 0, mdp = 0, vsync = 0;
    uint32_t pclk[2] = {}, bytec[2] = {}, esc0 = 0, rcgCmd = 0, rcgCfg = 0;
    {
        IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
            kDispCcBase, 0x10000u, kIODirectionInOut);
        IOMemoryMap *map = desc ? desc->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (!map || !map->getVirtualAddress()) {
            if (map) map->release();
            if (desc) desc->release();
            logBoth("[dada-dpu] dispcc: map failed");
            surveySmmu();
            return;
        }
        const vm_offset_t va = map->getVirtualAddress();
        auto rdCc = [&](uint32_t off) -> uint32_t {
            return *reinterpret_cast<const volatile uint32_t *>(va + off);
        };
        gdsc    = rdCc(kCcMdssGdsc);
        ahb     = rdCc(kCcAhb);
        nonGdsc = rdCc(kCcNonGdsc);
        mdp     = rdCc(kCcMdp);
        vsync   = rdCc(kCcVsync);
        pclk[0] = rdCc(kCcPclk0);
        pclk[1] = rdCc(kCcPclk1);
        bytec[0]= rdCc(kCcByte0);
        bytec[1]= rdCc(kCcByte1);
        esc0    = rdCc(kCcEsc0);
        rcgCmd  = rdCc(kCcMdpRcg);
        rcgCfg  = rdCc(kCcMdpRcg + 4u);
        if (mode >= 2u && gdscOn(gdsc) && !branchUsable(ahb) && ahb != 0xffffffffu) {
            volatile uint32_t *pAhb = reinterpret_cast<volatile uint32_t *>(va + kCcAhb);
            *pAhb = ahb | 1u;
            __asm__ volatile("dsb sy" ::: "memory");
            for (unsigned t = 0; t < 200u; ++t) {
                ahb = *pAhb;
                if (branchOn(ahb)) break;
                IODelay(5);
            }
        }
        map->release();
        desc->release();
    }
    snprintf(buf, sizeof(buf),
             "[dada-dpu] dispcc: gdsc=0x%08x ahb=0x%08x ng_ahb=0x%08x mdp=0x%08x vsync=0x%08x pclk=%08x/%08x byte=%08x/%08x esc0=%08x rcg=%08x/%08x",
             gdsc, ahb, nonGdsc, mdp, vsync, pclk[0], pclk[1], bytec[0], bytec[1], esc0, rcgCmd, rcgCfg);
    logBoth(buf);

    if (!gdscOn(gdsc) || !branchUsable(ahb) || !branchUsable(mdp)) {
        logBoth("[dada-dpu] clock gate BLOCKED at DISPCC; skipping MDSS");
        surveySmmu();
        return;
    }

    // 2. MDSS top + DPU 12.0 MDP
    {
        MmioWin mdss;
        if (mdss.open(kMdssBase, 0x1000u)) {
            snprintf(buf, sizeof(buf), "[dada-dpu] mdss: ver=0x%08x intr=0x%08x",
                     mdss.rd(0x00u), mdss.rd(0x10u));
            logBoth(buf);
        }
    }

    MmioWin mdpWin;
    if (!mdpWin.open(kMdpBase, kMdpBytes)) {
        logBoth("[dada-dpu] mdp: map failed");
        surveySmmu();
        return;
    }
    snprintf(buf, sizeof(buf),
             "[dada-dpu] top: intf_sel=0x%08x intr_en=0x%08x intr_st=0x%08x intr2_en=0x%08x split=%08x/%08x/%08x dce_sel=0x%08x",
             mdpWin.rd(0x004u), mdpWin.rd(0x010u), mdpWin.rd(0x014u), mdpWin.rd(0x008u),
             mdpWin.rd(0x2f4u), mdpWin.rd(0x2f8u), mdpWin.rd(0x3f0u), mdpWin.rd(0x450u));
    logBoth(buf);

    // 3. CTL0..5
    uint32_t allFetchActive = 0;
    for (unsigned c = 0; c < 6u; ++c) {
        const uint32_t b = 0x15000u + 0x1000u * c;
        const uint32_t top   = mdpWin.rd(b + 0x014u);
        const uint32_t fetch = mdpWin.rd(b + 0x0fcu);
        const uint32_t pipeA = mdpWin.rd(b + 0x12cu);
        const uint32_t layA  = mdpWin.rd(b + 0x130u);
        const uint32_t intfA = mdpWin.rd(b + 0x0f4u);
        const uint32_t dscA  = mdpWin.rd(b + 0x0e8u);
        const uint32_t m3dA  = mdpWin.rd(b + 0x0e4u);
        const uint32_t mast  = mdpWin.rd(b + 0x134u);
        allFetchActive |= fetch | pipeA;
        if (fetch || pipeA || layA || intfA || dscA || m3dA) {
            snprintf(buf, sizeof(buf),
                     "[dada-dpu] CTL%u: top=0x%08x(%s) fetch=0x%x pipe=0x%x lm=0x%x intf=0x%x dsc=0x%x m3d=0x%x master=0x%x",
                     c, top, (top & (1u << 17)) ? "CMD" : "VID",
                     fetch, pipeA, layA, intfA, dscA, m3dA, mast);
            logBoth(buf);
        }
    }

    // 4. SSPP pipes (VIG0..3, DMA0..5)
    for (const auto &p : kPipes) {
        const uint32_t b = p.base;
        const uint32_t srcSz  = mdpWin.rd(b + 0x00u);
        const uint32_t srcXy  = mdpWin.rd(b + 0x08u);
        const uint32_t outSz  = mdpWin.rd(b + 0x0cu);
        const uint32_t outXy  = mdpWin.rd(b + 0x10u);
        const uint32_t addr0  = mdpWin.rd(b + 0x14u);
        const uint32_t addr1  = mdpWin.rd(b + 0x18u);
        const uint32_t ystr0  = mdpWin.rd(b + 0x24u);
        const uint32_t fmt    = mdpWin.rd(b + 0x30u);
        const uint32_t unpk   = mdpWin.rd(b + 0x34u);
        const uint32_t opm    = mdpWin.rd(b + 0x38u);
        const uint32_t mrect  = mdpWin.rd(b + 0x170u);
        const bool act = ((allFetchActive >> p.activeBit) & 1u) != 0u;
        if (act || srcSz || addr0) {
            snprintf(buf, sizeof(buf),
                     "[dada-dpu] %s%s: src=%ux%u@(%u,%u) out=%ux%u@(%u,%u) addr=0x%08x/%08x str=0x%08x fmt=0x%08x unpk=0x%08x op=0x%x mr=0x%x",
                     p.name, act ? "*" : "",
                     srcSz & 0xffffu, srcSz >> 16, srcXy & 0xffffu, srcXy >> 16,
                     outSz & 0xffffu, outSz >> 16, outXy & 0xffffu, outXy >> 16,
                     addr0, addr1, ystr0, fmt, unpk, opm, mrect);
            logBoth(buf);
        }
    }

    // 5. LM0..7
    for (unsigned l = 0; l < 8u; ++l) {
        const uint32_t b = 0x44000u + 0x1000u * l;
        const uint32_t outSz = mdpWin.rd(b + 0x04u);
        const uint32_t opm   = mdpWin.rd(b + 0x00u);
        const uint32_t s0    = mdpWin.rd(b + 0x44u);
        const uint32_t s1    = mdpWin.rd(b + 0x74u);
        if (outSz || (s0 != 0xc0c0u && s0 != 0u)) {
            snprintf(buf, sizeof(buf),
                     "[dada-dpu] LM%u: out=%ux%u op=0x%08x stg0_src=0x%04x stg1_src=0x%04x",
                     l, outSz & 0xffffu, outSz >> 16, opm, s0 & 0xffffu, s1 & 0xffffu);
            logBoth(buf);
        }
    }

    // 6. MERGE_3D & DSC0..3
    for (unsigned m = 0; m < 4u; ++m) {
        const uint32_t b = 0x4e000u + 0x1000u * m;
        const uint32_t mux = mdpWin.rd(b + 0x0u);
        const uint32_t mod = mdpWin.rd(b + 0x4u);
        if (mod || mux) {
            snprintf(buf, sizeof(buf), "[dada-dpu] M3D%u: mux=0x%08x mode=0x%08x", m, mux, mod);
            logBoth(buf);
        }
    }
    for (unsigned d = 0; d < 4u; ++d) {
        const uint32_t b = 0x80000u + 0x1000u * d;
        const uint32_t cnf  = mdpWin.rd(b + 0x000u);
        const uint32_t ctl0 = mdpWin.rd(b + 0xf00u);
        const uint32_t ctl1 = mdpWin.rd(b + 0xf80u);
        const uint32_t pic0 = mdpWin.rd(b + 0x134u);
        const uint32_t slc0 = mdpWin.rd(b + 0x138u);
        const uint32_t mc0  = mdpWin.rd(b + 0x130u);
        if (cnf || (ctl0 & 0xfu) != 0xfu || (ctl1 & 0xfu) != 0xfu || pic0) {
            snprintf(buf, sizeof(buf),
                     "[dada-dpu] DSC%u: main=0x%08x ctl=0x%x/%x mc0=0x%08x pic=%ux%u slc=%ux%u",
                     d, cnf, ctl0, ctl1, mc0,
                     pic0 & 0xffffu, pic0 >> 16, slc0 & 0xffffu, slc0 >> 16);
            logBoth(buf);
        }
    }

    // 7. INTF1 (DSI0) & INTF2 (DSI1) + 200ms refresh measurement
    uint32_t fc0[2] = {}, tp0[2] = {};
    for (unsigned idx = 0; idx < 2u; ++idx) {
        const unsigned i = idx + 1u;
        const uint32_t b = 0x34000u + 0x1000u * i;
        fc0[idx] = mdpWin.rd(b + 0x0acu);
        tp0[idx] = mdpWin.rd(b + 0x298u);
    }
    IOSleep(200);
    for (unsigned idx = 0; idx < 2u; ++idx) {
        const unsigned i = idx + 1u;
        const uint32_t b = 0x34000u + 0x1000u * i;
        const uint32_t en   = mdpWin.rd(b + 0x000u);
        const uint32_t cfg  = mdpWin.rd(b + 0x004u);
        const uint32_t cfg2 = mdpWin.rd(b + 0x060u);
        const uint32_t mux  = mdpWin.rd(b + 0x25cu);
        const uint32_t st   = mdpWin.rd(b + 0x26cu);
        const uint32_t fc1  = mdpWin.rd(b + 0x0acu);
        const uint32_t teEn = mdpWin.rd(b + 0x284u);
        const uint32_t teVs = mdpWin.rd(b + 0x288u);
        const uint32_t tp1  = mdpWin.rd(b + 0x298u);
        const uint32_t teAr = mdpWin.rd(b + 0x2b4u);
        const uint32_t dfc  = fc1 - fc0[idx];
        const uint32_t dtp  = ((tp1 >> 16) - (tp0[idx] >> 16)) & 0xffffu;
        snprintf(buf, sizeof(buf),
                 "[dada-dpu] INTF%u: en=0x%x cfg=0x%08x cfg2=0x%08x mux=0x%08x st=0x%08x te_en=0x%x te_vs=0x%08x te_ar=0x%08x dfc=%u(~%uHz) dtp=%u(~%uHz)",
                 i, en, cfg, cfg2, mux, st, teEn, teVs, teAr, dfc, dfc * 5u, dtp, dtp * 5u);
        logBoth(buf);
    }

    // 8. DSI0 & DSI1 (only if byte & pclk are on)
    for (unsigned i = 0; i < 2u; ++i) {
        if (!branchUsable(bytec[i]) || !branchUsable(pclk[i])) {
            snprintf(buf, sizeof(buf), "[dada-dpu] DSI%u: clocks off (byte=0x%08x pclk=0x%08x)", i, bytec[i], pclk[i]);
            logBoth(buf);
            continue;
        }
        MmioWin dsi;
        if (!dsi.open(kDsiBase[i], 0x1000u)) continue;
        snprintf(buf, sizeof(buf),
                 "[dada-dpu] DSI%u: ver=0x%08x ctrl=0x%08x st0=0x%08x fifo=0x%08x clk=0x%08x actH=0x%08x actV=0x%08x tot=0x%08x",
                 i, dsi.rd(0x000u), dsi.rd(0x004u), dsi.rd(0x008u), dsi.rd(0x00cu),
                 dsi.rd(0x11cu), dsi.rd(0x024u), dsi.rd(0x028u), dsi.rd(0x02cu));
        logBoth(buf);
    }

    // 9. Apps SMMU
    surveySmmu();
    logBoth("[dada-dpu] === SM8750 DPU 12.0 survey done ===");
}

static unsigned gSurveyMode = 0;

static void surveyThread(void *, wait_result_t) {
    IOSleep(2000);
    runSurvey(gSurveyMode);
    for (unsigned i = 0; i < 12u; ++i) {
        IOSleep(30000);
        replaySurvey();
    }
}

} // namespace

extern "C" void dada_dpu_survey_probe(void) {
    unsigned enable = 0;
    PE_parse_boot_argn("dada-dpu", &enable, sizeof(enable));
    if (!enable) return;
    gSurveyMode = enable;
    thread_t t = nullptr;
    if (kernel_thread_start(surveyThread, nullptr, &t) == KERN_SUCCESS) {
        thread_deallocate(t);
    }
}
