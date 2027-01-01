/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * DadaCameraStream.c - Xiaomi 15 (dada, SM8750) OVX9100 rear wide RAW10 DMA streaming engine.
 *
 * Pipeline:
 *   OVX9100 (Mode 24: 2560x1920 RAW10 GRBG, 3-trio C-PHY, VC=1, DT=0x2b, settle=20, 30.067 fps)
 *   -> CSIPHY3 (0x0adaf000, C-PHY v2.3.0/v2.4, ldog3 1.2V + ldof1 0.88V)
 *   -> CSID-lite0 + VFE-lite0 (0x0ad6d000, RDI0 + WM0 ping-pong DMA)
 *   -> APPS_SMMU (0x15000000, SID 0x1c00, S1 bypass SCTLR.M=0)
 *   -> Two physically contiguous <36-bit DRAM slots (6,144,000 B each).
 */
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "DadaCameraEngine.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void redwood_tl(const char *format, ...) __printflike(1, 2);
extern bool hakios_rpmh_regulator(const char *name, uint32_t mv, bool enable, uint32_t mode);
extern bool hakios_rpmh_level(const char *name, uint32_t level);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);

#define say(...) redwood_tl("dcam-stream: " __VA_ARGS__)

#define RPMH_MODE_NONE 0u
#define RPMH_MODE_HPM  7u

#define GCC_PHYS        0x00100000UL
#define GCC_SIZE        0x000b0000UL
#define GCC_APSS_VOTE_1         0x52010u
#define GCC_CAMERA_AHB_CBCR     0x26004u
#define GCC_CAMERA_HF_AXI_CBCR  0x26014u
#define GCC_CAMERA_SF_AXI_CBCR  0x26024u
#define GCC_CAMERA_XO_CBCR      0x26034u
#define GCC_MCLK_AHB_CBCR       0xa0004u

#define CAM_CPAS_PHYS       0x0ac04000UL
#define CAM_CPAS_SIZE       0x00001000UL

#define CAMCC_PHYS      0x0ade0000UL
#define CAMCC_SIZE      0x00020000UL
#define CAMCC_PHY3_TIMER_CMD            0x10064u
#define CAMCC_PHY3_TIMER_CBCR           0x1007cu
#define CAMCC_PHY3_RX_CBCR              0x10080u
#define CAMCC_FAST_AHB_CMD_RCGR         0x100dcu
#define CAMCC_SLOW_AHB_CMD_RCGR         0x10100u
#define CAMCC_IFE_LITE_CMD_RCGR         0x11150u
#define CAMCC_IFE_LITE_CBCR             0x11168u
#define CAMCC_CAMNOC_RT_IFE_LITE_CBCR   0x11178u
#define CAMCC_IFE_LITE_CSID_CMD_RCGR    0x1117cu
#define CAMCC_IFE_LITE_CSID_CBCR        0x11194u
#define CAMCC_IFE_LITE_CPHY_RX_CBCR     0x111a4u
#define CAMCC_IFE_LITE_AHB_CBCR         0x111a8u
#define CAMCC_ICP_AHB_CBCR              0x11264u
#define CAMCC_CAMNOC_AXI_RT_CMD_RCGR    0x112e8u
#define CAMCC_CAMNOC_AXI_RT_CBCR        0x11300u
#define CAMCC_CAMNOC_AXI_NRT_CBCR       0x11310u
#define CAMCC_CAMNOC_DCD_XO_CBCR        0x11320u
#define CAMCC_CAMNOC_XO_CBCR            0x11324u
#define CAMCC_QDSS_DEBUG_XO_CBCR        0x11348u
#define CAMCC_TITAN_TOP_GDSC            0x1134cu
#define CAMCC_TITAN_TOP_CFG_GDSCR       0x11350u
#define CAMCC_CORE_AHB_CBCR             0x11360u
#define CAMCC_XO_CMD_RCGR               0x11364u
#define CAMCC_XO_CBCR                   0x1137cu
#define CAMCC_SLEEP_CMD_RCGR            0x11380u
#define CAMCC_SLEEP_CBCR                0x11398u
#define CAMCC_CPAS_FAST_AHB_CBCR        0x1139cu
#define CAMCC_CPAS_AHB_CBCR             0x113acu
#define CAMCC_DRV_XO_CBCR               0x113c0u
#define CAMCC_DRV_AHB_CBCR              0x113c4u

#define CAM_PLL_LOCK        (1u << 31)
#define CAM_PLL_VOTE_RUN    (1u << 25)
#define CAM_RCG_FIELDS      (0x1fu | (7u << 8) | (3u << 12) | (1u << 20))

#define CAM_CRM_PHYS        0x0adcb000UL
#define CAM_CRM_SIZE        0x00005000UL
#define CAM_CRM_C           0x2600u
#define CAM_CRM_COMMON      0x4d00u
#define CAM_CRM_RX_VCD      7u
#define CAM_CRM_RX_SW       (0x11cu + CAM_CRM_RX_VCD * 0x20u)
#define CAM_CRM_RT_SW       0x21cu
#define CAM_CRM_RT_IRQ      0x24cu
#define CAM_CRM_VCD_STRIDE  0x210u
#define CAM_CRM_LEVEL_STRIDE 0x18u

#define CSIPHY3_PHYS        0x0adaf000UL
#define CSIPHY3_SIZE        0x00002000UL

#define CSID_LITE0_PHYS     0x0ad6d000UL
#define CSID_LITE0_SIZE     0x00002800UL
#define CAM980_HW_VERSION        0x000u
#define CAM980_RESET_CONFIG      0x00cu
#define CAM980_RESET_COMMAND     0x010u
#define CAM980_IRQ_COMMAND       0x014u
#define CAM980_RUP_AUP           0x018u
#define CAM980_RUP_AUP_RDI0      0x100010u
#define CAM980_TOP_STATUS        0x07cu
#define CAM980_TOP_MASK          0x080u
#define CAM980_TOP_CLEAR         0x084u
#define CAM980_BUF_STATUS        0x08cu
#define CAM980_BUF_MASK          0x090u
#define CAM980_BUF_CLEAR         0x094u
#define CAM980_RX_STATUS         0x09cu
#define CAM980_RX_MASK           0x0a0u
#define CAM980_RX_CLEAR          0x0a4u
#define CAM980_PATH_STATUS       0x0ecu
#define CAM980_PATH_MASK         0x0f0u
#define CAM980_PATH_CLEAR        0x0f4u
#define CAM980_RX_CFG0           0x200u
#define CAM980_RX_CFG1           0x204u
#define CAM980_PATH_CFG0         0x500u
#define CAM980_PATH_CONTROL      0x504u
#define CAM980_PATH_CFG1         0x510u
#define CAM980_PATH_OVERFLOW     0x514u
#define CAM980_BUS_OVERFLOW_CLR  0x1260u
#define CAM980_BUS_OVERFLOW      0x1268u
#define CAM980_WM_CFG            0x1700u
#define CAM980_WM_ADDRESS        0x1704u
#define CAM980_WM_FRAME_INCR     0x1708u
#define CAM980_WM_IMAGE_CFG0     0x170cu
#define CAM980_WM_IMAGE_CFG1     0x1710u
#define CAM980_WM_IMAGE_CFG2     0x1714u
#define CAM980_WM_PACKER         0x1718u
#define CAM980_WM_HEADER         0x1728u
#define CAM980_WM_LINE_DONE      0x172cu
#define CAM980_WM_IRQ_PERIOD     0x1730u
#define CAM980_WM_IRQ_PATTERN    0x1734u
#define CAM980_WM_PREFETCH       0x1760u
#define CAM980_WM_PREFETCH_MASK  0x1764u
#define CAM980_WM_ADDR_CONFIG    0x1770u
#define CAM980_WM_CONSUMED       0x1790u
#define CAM980_WM_FIFO           0x1798u
#define CAM980_RDI0_DONE         2u
#define CAM980_RX_FATAL          0x019fa800u
#define CAM980_PATH_FATAL        0x20186001u

#define APPS_SMMU_PHYS      0x15000000UL
#define APPS_SMMU_SIZE      0x00100000UL
#define SMMU_CR0            0x000u
#define SMMU_IDR0           0x020u
#define SMMU_IDR1           0x024u
#define SMMU_IDR2           0x028u
#define SMMU_TLBGSYNC       0x070u
#define SMMU_TLBGSTATUS     0x074u
#define SMMU_SMR(n)         (0x800u + 4u * (n))
#define SMMU_S2CR(n)        (0xc00u + 4u * (n))
#define SMMU_GR1_CBAR(n)    (0x000u + 4u * (n))
#define SMMU_GR1_CBA2R(n)   (0x800u + 4u * (n))
#define SMMU_SMR_VALID      (1u << 31)
#define SMMU_SID_IFE        0x1c00u
#define SMMU_S2CR_TYPE      (3u << 16)
#define SMMU_FAULT          (2u << 16)
#define SMMU_NSH            (3u << 8)
#define SMMU_CBAR_S1        0x1f300u
#define SMMU_SCTLR          0x000u
#define SMMU_ACTLR          0x004u
#define SMMU_TCR2           0x010u
#define SMMU_TTBR0          0x020u
#define SMMU_TTBR1          0x028u
#define SMMU_TCR            0x030u
#define SMMU_MAIR0          0x038u
#define SMMU_MAIR1          0x03cu
#define SMMU_FSR            0x058u
#define SMMU_FSR_FAULT      0xc00001feu
#define SMMU_FAR            0x060u
#define SMMU_TLBIASID       0x610u
#define SMMU_TLBSYNC        0x7f0u
#define SMMU_TLBSTATUS      0x7f4u
#define SMMU_NO_WALKS       ((1u << 23) | (1u << 7))
#define SMMU_S1_BYPASS_SCTLR ((2u << 26) | (2u << 24) | (1u << 22) | (1u << 20) | \
                              (15u << 16) | (1u << 6) | (1u << 5) | (1u << 2) | (1u << 1))
#define SMMU_S1_BYPASS_TCR2 ((1u << 4) | (1u << 5) | (1u << 6))

#define OVX9100_SETTLE_COUNT 20u
#define OVX9100_LANE_COUNT   3u
#define OVX9100_LANE_ASSIGN  0x0210u
#define OVX9100_VC           0u
#define OVX9100_DT           0x2bu

static inline uint32_t reg_rd(vm_offset_t base, uint32_t off) {
	return *(volatile uint32_t *)(base + off);
}

static inline void reg_wr(vm_offset_t base, uint32_t off, uint32_t val) {
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline void reg_wr64(vm_offset_t base, uint32_t off, uint64_t val) {
	*(volatile uint32_t *)(base + off) = (uint32_t)(val & 0xffffffffu);
	*(volatile uint32_t *)(base + off + 4u) = (uint32_t)(val >> 32);
	__asm__ volatile("dsb sy" ::: "memory");
}

static void udelay_cam(uint32_t us) {
	if (us) {
		delay_for_interval(us, NSEC_PER_USEC);
	}
}

static bool poll_reg(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t expect, uint32_t timeout_us) {
	for (uint32_t t = 0; t <= timeout_us; t += 10u) {
		uint32_t v = reg_rd(base, off);
		if (v != UINT32_MAX && (v & mask) == expect) {
			return true;
		}
		udelay_cam(10u);
	}
	return false;
}

static bool cbcr_on(vm_offset_t base, uint32_t off) {
	uint32_t v = reg_rd(base, off);
	if (v == UINT32_MAX) return false;
	reg_wr(base, off, v | 1u);
	return poll_reg(base, off, 1u << 31, 0u, 5000u);
}

static bool rcg_write(vm_offset_t base, uint32_t cmd_off, uint32_t cfg_val, uint32_t root_bit) {
	uint32_t cmd = reg_rd(base, cmd_off);
	if (cmd == UINT32_MAX || (cmd & 1u) != 0) return false;
	reg_wr(base, cmd_off + 4u, cfg_val);
	reg_wr(base, cmd_off, (cmd & ~3u) | (root_bit & 2u) | 1u);
	return poll_reg(base, cmd_off, 1u, 0u, 5000u) && reg_rd(base, cmd_off + 4u) == cfg_val;
}

/* ---- MMIO & state ---- */
static vm_offset_t g_gcc, g_camcc, g_crm, g_phy3, g_csid, g_smmu, g_cpas;
static vm_offset_t g_slot_va[2];
static uint64_t g_slot_pa[2];
static void *g_slot_handle[2];
static uint32_t g_dma_bytes;
static uint32_t g_writing_slot;
static uint32_t g_seq;
static bool g_running;
static bool g_phy_supplies;
static bool g_smmu_sync_failed;
static uint8_t g_smmu_slot = 0xffu, g_smmu_bank = 0xffu;
static uint32_t g_smmu_pgsz, g_smmu_cb_off, g_smmu_streams;
static uint32_t g_smmu_cbar, g_smmu_cba2r;
static uint32_t g_bus_ovf_stale;

/* ---- CSIPHY3 3-trio C-PHY v2.3.0/v2.4 tables ---- */
struct phy_reg { uint16_t off; uint8_t val, param; uint16_t delay_us; };

static const struct phy_reg k_phy3_cphy_rate[] = {
	{ 0x0268, 0xf1, 1u, 0u }, { 0x026c, 0x1d, 1u, 0u }, { 0x0270, 0x00, 1u, 0u }, { 0x0274, 0x00, 1u, 0u },
	{ 0x0278, 0x12, 1u, 0u }, { 0x0288, 0x00, 1u, 0u }, { 0x028c, 0x75, 1u, 0u }, { 0x0290, 0x02, 1u, 0u },
	{ 0x0668, 0xf1, 1u, 0u }, { 0x066c, 0x1d, 1u, 0u }, { 0x0670, 0x00, 1u, 0u }, { 0x0674, 0x00, 1u, 0u },
	{ 0x0678, 0x12, 1u, 0u }, { 0x0688, 0x00, 1u, 0u }, { 0x068c, 0x75, 1u, 0u }, { 0x0690, 0x02, 1u, 0u },
	{ 0x0a68, 0xf1, 1u, 0u }, { 0x0a6c, 0x1d, 1u, 0u }, { 0x0a70, 0x00, 1u, 0u }, { 0x0a74, 0x00, 1u, 10u },
	{ 0x0a78, 0x12, 1u, 0u }, { 0x0a88, 0x00, 1u, 0u }, { 0x0a8c, 0x75, 1u, 0u }, { 0x0a90, 0x02, 1u, 0u },
	{ 0x020c, 0x21, 4u, 0u }, { 0x0208, 0x00, 8u, 0u }, { 0x0210, 0x00, 1u, 0u }, { 0x0214, 0x00, 1u, 0u },
	{ 0x060c, 0x21, 4u, 0u }, { 0x0608, 0x00, 8u, 0u }, { 0x0610, 0x00, 1u, 0u }, { 0x0614, 0x00, 1u, 0u },
	{ 0x0a0c, 0x21, 4u, 0u }, { 0x0a08, 0x00, 8u, 0u }, { 0x0a10, 0x00, 1u, 0u }, { 0x0a14, 0x00, 1u, 0u },
};

static const struct phy_reg k_phy3_cphy[] = {
	{ 0x0294, 0x0d, 1u, 0u }, { 0x02f4, 0x00, 1u, 0u }, { 0x02f8, 0x00, 1u, 0u }, { 0x02fc, 0x00, 1u, 0u },
	{ 0x02f0, 0xef, 1u, 211u },
	{ 0x0694, 0x0d, 1u, 0u }, { 0x06f4, 0x00, 1u, 0u }, { 0x06f8, 0x00, 1u, 0u }, { 0x06fc, 0x00, 1u, 0u },
	{ 0x06f0, 0xef, 1u, 211u },
	{ 0x0a94, 0x0d, 1u, 0u }, { 0x0af4, 0x00, 1u, 0u }, { 0x0af8, 0x00, 1u, 0u }, { 0x0afc, 0x00, 1u, 0u },
	{ 0x0af0, 0xef, 1u, 211u },
	{ 0x0204, 0x00, 1u, 0u }, { 0x02e4, 0x00, 1u, 0u }, { 0x02e8, 0x7f, 1u, 0u }, { 0x02ec, 0x7f, 1u, 0u },
	{ 0x0218, 0x3e, 1u, 0u }, { 0x021c, 0x41, 1u, 0u }, { 0x0220, 0x41, 1u, 0u }, { 0x0224, 0x7f, 1u, 0u },
	{ 0x0228, 0x00, 1u, 0u }, { 0x022c, 0x00, 1u, 0u }, { 0x0264, 0x01, 1u, 0u }, { 0x0244, 0xb2, 1u, 0u },
	{ 0x0310, 0x35, 1u, 0u }, { 0x02bc, 0xd0, 1u, 0u }, { 0x0254, 0x00, 1u, 0u }, { 0x0240, 0x00, 1u, 0u },
	{ 0x0260, 0xa8, 1u, 0u }, { 0x0284, 0x00, 1u, 0u }, { 0x0290, 0x02, 1u, 0u },
	{ 0x0604, 0x00, 1u, 0u }, { 0x06e4, 0x00, 1u, 0u }, { 0x06e8, 0x7f, 1u, 0u }, { 0x06ec, 0x7f, 1u, 0u },
	{ 0x0618, 0x3e, 1u, 0u }, { 0x061c, 0x41, 1u, 0u }, { 0x0620, 0x41, 1u, 0u }, { 0x0624, 0x7f, 1u, 0u },
	{ 0x0628, 0x00, 1u, 0u }, { 0x062c, 0x00, 1u, 0u }, { 0x0664, 0x01, 1u, 0u }, { 0x0644, 0xb2, 1u, 0u },
	{ 0x0710, 0x35, 1u, 0u }, { 0x06bc, 0xd0, 1u, 0u }, { 0x0654, 0x00, 1u, 0u }, { 0x0640, 0x00, 1u, 0u },
	{ 0x0660, 0xa8, 1u, 0u }, { 0x0684, 0x00, 1u, 0u }, { 0x0690, 0x02, 1u, 0u },
	{ 0x0a04, 0x00, 1u, 0u }, { 0x0ae4, 0x00, 1u, 0u }, { 0x0ae8, 0x7f, 1u, 0u }, { 0x0aec, 0x7f, 1u, 0u },
	{ 0x0a18, 0x3e, 1u, 0u }, { 0x0a1c, 0x41, 1u, 0u }, { 0x0a20, 0x41, 1u, 0u }, { 0x0a24, 0x7f, 1u, 0u },
	{ 0x0a28, 0x00, 1u, 0u }, { 0x0a2c, 0x00, 1u, 0u }, { 0x0a64, 0x01, 1u, 0u }, { 0x0a44, 0xb2, 1u, 0u },
	{ 0x0b10, 0x35, 1u, 0u }, { 0x0abc, 0xd0, 1u, 0u }, { 0x0a54, 0x00, 1u, 0u }, { 0x0a40, 0x00, 1u, 0u },
	{ 0x0a60, 0xa8, 1u, 0u }, { 0x0a84, 0x00, 1u, 0u }, { 0x0a90, 0x02, 1u, 0u },
};

static bool map_all_mmio(void) {
	if (!g_gcc)   g_gcc   = ml_io_map(GCC_PHYS, GCC_SIZE);
	if (!g_camcc) g_camcc = ml_io_map(CAMCC_PHYS, CAMCC_SIZE);
	if (!g_crm)   g_crm   = ml_io_map(CAM_CRM_PHYS, CAM_CRM_SIZE);
	if (!g_phy3)  g_phy3  = ml_io_map(CSIPHY3_PHYS, CSIPHY3_SIZE);
	if (!g_csid)  g_csid  = ml_io_map(CSID_LITE0_PHYS, CSID_LITE0_SIZE);
	if (!g_smmu)  g_smmu  = ml_io_map(APPS_SMMU_PHYS, APPS_SMMU_SIZE);
	if (!g_cpas)  g_cpas  = ml_io_map(CAM_CPAS_PHYS, CAM_CPAS_SIZE);
	return g_gcc && g_camcc && g_crm && g_phy3 && g_csid && g_smmu && g_cpas;
}

static bool camcc_pll0_up(void) {
	uint32_t mode = reg_rd(g_camcc, 0x00u);
	uint32_t user = reg_rd(g_camcc, 0x18u);
	bool rate_ok = (reg_rd(g_camcc, 0x10u) & 0xffffu) == 0x3eu &&
	               (reg_rd(g_camcc, 0x14u) & 0xffffu) == 0x8000u &&
	               ((user >> 10) & 0xfu) == 1u;
	if ((mode & CAM_PLL_LOCK) != 0 || (user & CAM_PLL_VOTE_RUN) != 0) {
		return rate_ok && (mode & CAM_PLL_LOCK) != 0 && (mode & 1u) != 0;
	}
	reg_wr(g_camcc, 0x00u, mode & ~1u);
	reg_wr(g_camcc, 0x04u, 0u);
	reg_wr(g_camcc, 0x10u, 0x4444003eu);
	reg_wr(g_camcc, 0x14u, 0x8000u);
	reg_wr(g_camcc, 0x20u, 0x19660387u);
	reg_wr(g_camcc, 0x24u, 0x098060a0u);
	reg_wr(g_camcc, 0x28u, 0xb416cb20u);
	reg_wr(g_camcc, 0x18u, 0x8407u);
	reg_wr(g_camcc, 0x1cu, 2u);
	reg_wr(g_camcc, 0x2cu, 0u);
	reg_wr(g_camcc, 0x30u, 0u);
	reg_wr(g_camcc, 0x00u, (mode & ~1u) | 4u);
	reg_wr(g_camcc, 0x04u, 1u);
	if (!poll_reg(g_camcc, 0x00u, CAM_PLL_LOCK, CAM_PLL_LOCK, 5000u)) {
		say("CAMCC PLL0 failed to lock (mode=%#x)\n", reg_rd(g_camcc, 0x00u));
		return false;
	}
	reg_wr(g_camcc, 0x00u, reg_rd(g_camcc, 0x00u) | 1u);
	return true;
}

static uint32_t crm_find_rx_level(void) {
	uint64_t prev = 0;
	for (uint32_t level = 1; level <= 3; level++) {
		uint32_t off = CAM_CRM_C + CAM_CRM_RX_VCD * CAM_CRM_VCD_STRIDE + level * CAM_CRM_LEVEL_STRIDE;
		uint32_t cfg = reg_rd(g_crm, off + 0x150u);
		uint32_t packed = reg_rd(g_crm, off + 0x154u);
		uint32_t src = (cfg >> 8) & 7u;
		if (cfg == UINT32_MAX || packed == UINT32_MAX || src != 1u || (cfg & (3u << 12)) != 0) {
			return 0;
		}
		uint32_t l = packed & 0xffu, alpha = packed >> 16;
		uint64_t parent = l ? (19200000ULL * l + ((19200000ULL * alpha) >> 16)) : 1200000000ULL;
		uint64_t rate = parent * 2u / ((cfg & 0x1fu) + 1u);
		if (rate <= prev) return 0;
		if (rate >= 266666666ULL) return level;
		prev = rate;
	}
	return 0;
}

static bool crm_vote(uint32_t off, uint32_t irq, uint32_t active, uint32_t sleep_v, uint32_t wake_v) {
	reg_wr(g_crm, irq + 4u, 1u);
	if (!poll_reg(g_crm, irq, 1u, 0u, 5000u)) return false;
	reg_wr(g_crm, irq + 8u, 1u);
	reg_wr(g_crm, off, active);
	if (!poll_reg(g_crm, irq, 1u, 1u, 100000u)) return false;
	reg_wr(g_crm, irq + 4u, 1u);
	reg_wr(g_crm, off + 4u, sleep_v);
	reg_wr(g_crm, off + 8u, wake_v);
	return true;
}

static void rcgr_xo(vm_offset_t base, uint32_t cmd_off) {
	reg_wr(base, cmd_off + 4u, 0x01u);
	reg_wr(base, cmd_off, reg_rd(base, cmd_off) | 0x03u);
	(void)poll_reg(base, cmd_off, 1u, 0u, 5000u);
}

static bool qchannel_on(uint32_t ctrl_off, uint32_t stat_off) {
	if ((reg_rd(g_cpas, stat_off) & 1u) != 0) return true;
	reg_wr(g_cpas, ctrl_off, reg_rd(g_cpas, ctrl_off) | 1u);
	return poll_reg(g_cpas, stat_off, 1u, 1u, 5000u);
}

static bool clocks_up(void) {
	extern bool hakios_rpmh_write(const char *name, uint32_t value);
	(void)hakios_rpmh_level("mmcx.lvl", 256u);
	(void)hakios_rpmh_level("mxc.lvl", 256u);
	(void)hakios_rpmh_write("xo.lvl", 3u);
	udelay_cam(2000u);

	/* 1. GCC camera AHB / XO / MCLK AHB first */
	reg_wr(g_gcc, GCC_APSS_VOTE_1, reg_rd(g_gcc, GCC_APSS_VOTE_1) | (1u << 20) | (1u << 21));
	reg_wr(g_gcc, GCC_CAMERA_AHB_CBCR, reg_rd(g_gcc, GCC_CAMERA_AHB_CBCR) | 1u);
	(void)cbcr_on(g_gcc, GCC_CAMERA_XO_CBCR);
	reg_wr(g_gcc, GCC_MCLK_AHB_CBCR, reg_rd(g_gcc, GCC_MCLK_AHB_CBCR) | 1u);
	udelay_cam(50u);

	/* 2. CAMCC AO RCGs/branches BEFORE TITAN_TOP GDSC (exact cam_cc_sun_probe order) */
	rcgr_xo(g_camcc, CAMCC_XO_CMD_RCGR);
	(void)cbcr_on(g_camcc, CAMCC_XO_CBCR);
	rcgr_xo(g_camcc, CAMCC_SLEEP_CMD_RCGR);
	(void)cbcr_on(g_camcc, CAMCC_SLEEP_CBCR);
	reg_wr(g_camcc, CAMCC_DRV_XO_CBCR, reg_rd(g_camcc, CAMCC_DRV_XO_CBCR) | 1u);
	reg_wr(g_camcc, CAMCC_DRV_AHB_CBCR, reg_rd(g_camcc, CAMCC_DRV_AHB_CBCR) | 1u);
	rcgr_xo(g_camcc, CAMCC_FAST_AHB_CMD_RCGR);
	rcgr_xo(g_camcc, CAMCC_SLOW_AHB_CMD_RCGR);

	/* 3. TITAN_TOP GDSC with CFG_GDSCR |= 0x3e00000 */
	reg_wr(g_camcc, CAMCC_TITAN_TOP_CFG_GDSCR, reg_rd(g_camcc, CAMCC_TITAN_TOP_CFG_GDSCR) | 0x3e00000u);
	reg_wr(g_camcc, CAMCC_TITAN_TOP_GDSC, reg_rd(g_camcc, CAMCC_TITAN_TOP_GDSC) & ~1u);
	if (!poll_reg(g_camcc, CAMCC_TITAN_TOP_CFG_GDSCR, 1u << 16, 1u << 16, 5000u)) {
		say("TITAN_TOP GDSC not ON\n");
		return false;
	}

	/* 4. GCC HF/SF AXI AFTER TITAN_TOP GDSC un-gates downstream CLK_OFF */
	bool hf_ok = cbcr_on(g_gcc, GCC_CAMERA_HF_AXI_CBCR);
	bool sf_ok = cbcr_on(g_gcc, GCC_CAMERA_SF_AXI_CBCR);

	/* 5. Base CAMCC AHB/XO/CPAS/CAMNOC branches */
	(void)cbcr_on(g_camcc, CAMCC_CPAS_AHB_CBCR);
	(void)cbcr_on(g_camcc, CAMCC_CPAS_FAST_AHB_CBCR);
	(void)cbcr_on(g_camcc, CAMCC_CORE_AHB_CBCR);
	(void)cbcr_on(g_camcc, CAMCC_ICP_AHB_CBCR);
	rcgr_xo(g_camcc, CAMCC_CAMNOC_AXI_RT_CMD_RCGR);
	(void)cbcr_on(g_camcc, CAMCC_CAMNOC_AXI_RT_CBCR);
	reg_wr(g_camcc, CAMCC_CAMNOC_AXI_NRT_CBCR, reg_rd(g_camcc, CAMCC_CAMNOC_AXI_NRT_CBCR) | 1u);
	(void)cbcr_on(g_camcc, CAMCC_CAMNOC_DCD_XO_CBCR);
	(void)cbcr_on(g_camcc, CAMCC_CAMNOC_XO_CBCR);
	(void)cbcr_on(g_camcc, CAMCC_QDSS_DEBUG_XO_CBCR);
	(void)cbcr_on(g_camcc, CAMCC_IFE_LITE_AHB_CBCR);

	/* 6. Activate CAM-CPAS RT & NRT QChannels */
	bool qrt = qchannel_on(0xecu, 0xf0u);
	bool qnrt = qchannel_on(0xf4u, 0xf8u);
	say("cpas ver=%#x hf=%u sf=%u qch=%u/%u\n", reg_rd(g_cpas, 0x00u), hf_ok, sf_ok, qrt, qnrt);

	if (!camcc_pll0_up()) return false;

	static const struct { uint32_t cmd, cfg; } rcgs[] = {
		{ CAMCC_FAST_AHB_CMD_RCGR,      (1u << 20) | (2u << 8) | 3u },
		{ CAMCC_SLOW_AHB_CMD_RCGR,      (1u << 20) | (2u << 8) | 14u },
		{ CAMCC_IFE_LITE_CMD_RCGR,      (1u << 20) | (1u << 8) | 5u }, /* 400 MHz */
		{ CAMCC_IFE_LITE_CSID_CMD_RCGR, (1u << 20) | (1u << 8) | 5u }, /* 400 MHz */
		{ CAMCC_PHY3_TIMER_CMD,         (1u << 20) | (1u << 8) | 5u }, /* 400 MHz */
	};
	for (size_t i = 0; i < sizeof(rcgs) / sizeof(rcgs[0]); i++) {
		uint32_t saved = reg_rd(g_camcc, rcgs[i].cmd + 4u);
		if (!rcg_write(g_camcc, rcgs[i].cmd, (saved & ~CAM_RCG_FIELDS) | rcgs[i].cfg, 2u)) {
			say("RCG %#x write failed\n", rcgs[i].cmd);
			return false;
		}
	}

	/* CRM SW DRV0 RX (use highest level 3 = 400 MHz) + CAMNOC RT votes */
	uint32_t rx_lvl = 3u;
	if (!crm_vote(CAM_CRM_RX_SW, CAM_CRM_RX_SW + 0x10u, rx_lvl, rx_lvl, rx_lvl)) {
		rx_lvl = crm_find_rx_level();
		if (rx_lvl == 0 || !crm_vote(CAM_CRM_RX_SW, CAM_CRM_RX_SW + 0x10u, rx_lvl, rx_lvl, rx_lvl)) {
			say("CRM RX vote failed\n");
			return false;
		}
	}
	uint32_t bw = 0x60000000u | 400u; /* 400 MHz CAMNOC RT */
	if (!crm_vote(CAM_CRM_RT_SW, CAM_CRM_RT_IRQ, bw | (1u << 31), bw, bw)) {
		say("CRM RT vote failed\n");
		return false;
	}
	say("CRM rx_lvl=%u cphy_rx_rcg=%#x/%#x phy3_cb=%#x/%#x\n",
	    rx_lvl, reg_rd(g_camcc, 0x11068u), reg_rd(g_camcc, 0x1106cu),
	    reg_rd(g_camcc, CAMCC_PHY3_TIMER_CBCR), reg_rd(g_camcc, CAMCC_PHY3_RX_CBCR));

	static const uint32_t stream_cb[] = {
		CAMCC_IFE_LITE_CBCR, CAMCC_IFE_LITE_CSID_CBCR, CAMCC_IFE_LITE_CPHY_RX_CBCR,
		CAMCC_PHY3_TIMER_CBCR, CAMCC_PHY3_RX_CBCR,
		CAMCC_CAMNOC_AXI_RT_CBCR, CAMCC_CAMNOC_RT_IFE_LITE_CBCR,
	};
	for (size_t i = 0; i < sizeof(stream_cb) / sizeof(stream_cb[0]); i++) {
		if (!cbcr_on(g_camcc, stream_cb[i])) {
			say("CBCR %#x failed to turn on (val=%#x)\n", stream_cb[i], reg_rd(g_camcc, stream_cb[i]));
			return false;
		}
	}
	say("clocks up: CSID_VER=%#x VFE_VER=%#x\n", reg_rd(g_csid, 0x000u), reg_rd(g_csid, 0x1000u));
	return true;
}

static bool phy3_up(void) {
	if (!hakios_rpmh_regulator("ldog3", 1200u, true, RPMH_MODE_HPM)) {
		say("ldog3 failed\n");
		return false;
	}
	if (!hakios_rpmh_regulator("ldof1", 880u, true, RPMH_MODE_HPM)) {
		say("ldof1 failed\n");
		return false;
	}
	g_phy_supplies = true;

	reg_wr(g_phy3, 0x1014u, 0u);
	reg_wr(g_phy3, 0x1000u, 1u);
	udelay_cam(1u);
	if (!poll_reg(g_phy3, 0x1184u, 1u << 7, 1u << 7, 10000u)) {
		say("CSIPHY3 REFGEN lock timeout (st=%#x)\n", reg_rd(g_phy3, 0x1184u));
		return false;
	}
	reg_wr(g_phy3, 0x1014u, 0x2au); /* 3-trio C-PHY */
	reg_wr(g_phy3, 0x1084u, 0u);
	reg_wr(g_phy3, 0x108cu, 0x0eu);
	udelay_cam(1u);
	reg_wr(g_phy3, 0x101cu, 0x7au);
	reg_wr(g_phy3, 0x1018u, 1u);

	for (size_t i = 0; i < sizeof(k_phy3_cphy_rate) / sizeof(k_phy3_cphy_rate[0]); i++) {
		const struct phy_reg *e = &k_phy3_cphy_rate[i];
		uint32_t v = e->param == 4u ? (OVX9100_SETTLE_COUNT & 0xffu) :
		             (e->param == 8u ? (OVX9100_SETTLE_COUNT >> 8) : e->val);
		reg_wr(g_phy3, e->off, v);
		udelay_cam(e->delay_us);
	}
	for (size_t i = 0; i < sizeof(k_phy3_cphy) / sizeof(k_phy3_cphy[0]); i++) {
		const struct phy_reg *e = &k_phy3_cphy[i];
		reg_wr(g_phy3, e->off, e->val);
		udelay_cam(e->delay_us);
	}
	reg_wr(g_phy3, 0x102cu, 0xffu);
	reg_wr(g_phy3, 0x1030u, 0xffu);
	reg_wr(g_phy3, 0x1034u, 0xfbu);
	reg_wr(g_phy3, 0x1038u, 0xffu);
	reg_wr(g_phy3, 0x103cu, 0x7fu);
	reg_wr(g_phy3, 0x1040u, 0xffu);
	reg_wr(g_phy3, 0x1044u, 0xffu);
	reg_wr(g_phy3, 0x1048u, 0xefu);
	reg_wr(g_phy3, 0x104cu, 0xffu);
	reg_wr(g_phy3, 0x1050u, 0xffu);
	reg_wr(g_phy3, 0x1054u, 0xffu);
	udelay_cam(100u);
	reg_wr(g_phy3, 0x1000u, 0x0eu);
	udelay_cam(3048u);
	bool ok = reg_rd(g_phy3, 0x1014u) == 0x2au && reg_rd(g_phy3, 0x1000u) == 0x0eu;
	say("CSIPHY3 C-PHY up: %s\n", ok ? "OK" : "FAIL");
	return ok;
}

static void phy3_down(void) {
	if (g_phy3 && g_phy_supplies) {
		reg_wr(g_phy3, 0x1014u, 0u);
		reg_wr(g_phy3, 0x1000u, 1u);
		udelay_cam(1u);
	}
	if (g_phy_supplies) {
		(void)hakios_rpmh_regulator("ldof1", 880u, false, RPMH_MODE_NONE);
		(void)hakios_rpmh_regulator("ldog3", 1200u, false, RPMH_MODE_NONE);
		g_phy_supplies = false;
	}
}

/* ---- APPS_SMMU SID 0x1c00 S1 bypass ---- */
static bool smmu_sync(uint32_t cb) {
	if (!g_smmu || g_smmu_sync_failed) return false;
	uint32_t sync_off = cb == 0 ? SMMU_TLBGSYNC : cb + SMMU_TLBSYNC;
	uint32_t stat_off = cb == 0 ? SMMU_TLBGSTATUS : cb + SMMU_TLBSTATUS;
	reg_wr(g_smmu, sync_off, 0u);
	if (!poll_reg(g_smmu, stat_off, 1u, 0u, 10000u)) {
		g_smmu_sync_failed = true;
		return false;
	}
	return true;
}

static bool smmu_route(bool allow) {
	if (g_smmu_slot == 0xffu) return false;
	uint32_t val = SMMU_NSH | (allow ? (uint32_t)g_smmu_bank : SMMU_FAULT);
	reg_wr(g_smmu, SMMU_S2CR(g_smmu_slot), val);
	return reg_rd(g_smmu, SMMU_S2CR(g_smmu_slot)) == val && smmu_sync(0);
}

static bool smmu_enable(void) {
	if (g_smmu_slot != 0xffu) {
		return smmu_route(true);
	}
	uint32_t idr0 = reg_rd(g_smmu, SMMU_IDR0);
	uint32_t idr1 = reg_rd(g_smmu, SMMU_IDR1);
	uint32_t streams = idr0 & 0xffu;
	uint32_t banks = idr1 & 0xffu;
	uint32_t first_s1 = (idr1 >> 16) & 0xffu;
	uint32_t pgsz = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	if (streams == 0 || banks < 2u || banks > 128u || first_s1 >= banks - 1u) {
		say("SMMU bad IDR0=%#x IDR1=%#x\n", idr0, idr1);
		return false;
	}
	g_smmu_pgsz = pgsz;
	g_smmu_streams = streams;

	bool ref[128];
	memset(ref, 0, sizeof(ref));
	uint32_t free_slot = UINT32_MAX;
	for (uint32_t i = 0; i < streams; i++) {
		uint32_t smr = reg_rd(g_smmu, SMMU_SMR(i));
		uint32_t s2cr = reg_rd(g_smmu, SMMU_S2CR(i));
		if ((s2cr & SMMU_S2CR_TYPE) == 0) {
			uint32_t b = s2cr & 0xffu;
			if (b < 128u) ref[b] = true;
		}
		if ((smr & SMMU_SMR_VALID) == 0) {
			if (free_slot == UINT32_MAX) free_slot = i;
		} else {
			uint32_t mask = (smr >> 16) & 0x7fffu;
			if (((smr ^ SMMU_SID_IFE) & 0xffffu & ~mask) == 0) {
				say("SMMU SID 0x1c00 already mapped at slot %u\n", i);
				return false;
			}
		}
	}
	if (free_slot == UINT32_MAX) {
		say("SMMU no free SMR slot\n");
		return false;
	}

	bool init_bank = (g_smmu_bank == 0xffu);
	if (init_bank) {
		for (uint32_t b = first_s1; b < banks - 1u; b++) {
			if (!ref[b] &&
			    reg_rd(g_smmu, pgsz + SMMU_GR1_CBAR(b)) == 0 &&
			    reg_rd(g_smmu, pgsz + SMMU_GR1_CBA2R(b)) == 0) {
				g_smmu_bank = (uint8_t)b;
				g_smmu_cb_off = (pages + b) * pgsz;
				break;
			}
		}
		if (g_smmu_bank == 0xffu) {
			say("SMMU no free CB\n");
			return false;
		}
	}

	reg_wr(g_smmu, pgsz + SMMU_GR1_CBA2R(g_smmu_bank), 1u);
	reg_wr(g_smmu, pgsz + SMMU_GR1_CBAR(g_smmu_bank), SMMU_CBAR_S1);
	g_smmu_cbar = reg_rd(g_smmu, pgsz + SMMU_GR1_CBAR(g_smmu_bank));
	g_smmu_cba2r = reg_rd(g_smmu, pgsz + SMMU_GR1_CBA2R(g_smmu_bank));
	if ((g_smmu_cbar & ~0xffu) != SMMU_CBAR_S1 || (g_smmu_cba2r & 0xffffu) != 1u) {
		say("SMMU CBAR/CBA2R rejected (%#x / %#x)\n", g_smmu_cbar, g_smmu_cba2r);
		return false;
	}
	reg_wr(g_smmu, g_smmu_cb_off + SMMU_SCTLR, 0u);
	reg_wr(g_smmu, g_smmu_cb_off + SMMU_FSR, SMMU_FSR_FAULT);
	if (init_bank) {
		reg_wr(g_smmu, g_smmu_cb_off + SMMU_TCR2, SMMU_S1_BYPASS_TCR2);
		reg_wr(g_smmu, g_smmu_cb_off + SMMU_TCR, SMMU_NO_WALKS);
		reg_wr64(g_smmu, g_smmu_cb_off + SMMU_TTBR0, (uint64_t)g_smmu_bank << 48);
		reg_wr64(g_smmu, g_smmu_cb_off + SMMU_TTBR1, (uint64_t)g_smmu_bank << 48);
		reg_wr(g_smmu, g_smmu_cb_off + SMMU_MAIR0, 0u);
		reg_wr(g_smmu, g_smmu_cb_off + SMMU_MAIR1, 0u);
		reg_wr(g_smmu, g_smmu_cb_off + SMMU_ACTLR, 1u);
	}
	reg_wr(g_smmu, g_smmu_cb_off + SMMU_SCTLR, SMMU_S1_BYPASS_SCTLR);
	reg_wr(g_smmu, g_smmu_cb_off + SMMU_TLBIASID, g_smmu_bank);
	if (!smmu_sync(g_smmu_cb_off)) return false;

	g_smmu_slot = (uint8_t)free_slot;
	reg_wr(g_smmu, SMMU_S2CR(g_smmu_slot), SMMU_FAULT | SMMU_NSH);
	reg_wr(g_smmu, SMMU_SMR(g_smmu_slot), SMMU_SMR_VALID | SMMU_SID_IFE);
	if (!smmu_sync(0)) return false;
	bool ok = smmu_route(true);
	say("SMMU SID 0x1c00 bypass: slot=%u bank=%u ok=%u\n", g_smmu_slot, g_smmu_bank, ok ? 1u : 0u);
	return ok;
}

static void smmu_disable(void) {
	if (g_smmu_slot != 0xffu) {
		(void)smmu_route(false);
		reg_wr(g_smmu, SMMU_SMR(g_smmu_slot), 0u);
		(void)smmu_sync(0);
		g_smmu_slot = 0xffu;
	}
	if (g_smmu_bank != 0xffu && g_smmu) {
		reg_wr(g_smmu, g_smmu_cb_off + SMMU_SCTLR, 0u);
		reg_wr(g_smmu, g_smmu_cb_off + SMMU_TLBIASID, g_smmu_bank);
		(void)smmu_sync(g_smmu_cb_off);
	}
}

/* ---- CSID-lite0 + VFE-lite0 RDI0 WM0 ---- */
static bool csid_reset(bool global) {
	reg_wr(g_csid, CAM980_TOP_CLEAR, 1u);
	reg_wr(g_csid, CAM980_IRQ_COMMAND, 1u);
	if (!poll_reg(g_csid, CAM980_TOP_STATUS, 1u, 0u, 5000u)) return false;
	reg_wr(g_csid, CAM980_TOP_MASK, 1u);
	if (global) {
		reg_wr(g_csid, CAM980_RX_CFG0, 0u);
		reg_wr(g_csid, CAM980_RX_CFG1, 0u);
	}
	reg_wr(g_csid, CAM980_RESET_CONFIG, global ? 0x11u : 1u);
	reg_wr(g_csid, CAM980_RESET_COMMAND, global ? 2u : 1u);
	bool done = poll_reg(g_csid, CAM980_TOP_STATUS, 1u, 1u, 100000u);
	if (done) {
		reg_wr(g_csid, CAM980_TOP_CLEAR, 1u);
		reg_wr(g_csid, CAM980_IRQ_COMMAND, 1u);
	}
	return done;
}

static bool csid_configure(void) {
	if (!csid_reset(true)) {
		say("CSID global reset failed\n");
		return false;
	}
	reg_wr(g_csid, CAM980_TOP_CLEAR, UINT32_MAX);
	reg_wr(g_csid, CAM980_BUF_CLEAR, UINT32_MAX);
	reg_wr(g_csid, CAM980_RX_CLEAR, UINT32_MAX);
	reg_wr(g_csid, CAM980_PATH_CLEAR, UINT32_MAX);
	reg_wr(g_csid, CAM980_IRQ_COMMAND, 1u);
	if (!poll_reg(g_csid, CAM980_BUF_STATUS, CAM980_RDI0_DONE, 0u, 5000u)) return false;

	reg_wr(g_csid, CAM980_BUF_MASK, CAM980_RDI0_DONE);
	reg_wr(g_csid, CAM980_RX_MASK, CAM980_RX_FATAL);
	reg_wr(g_csid, CAM980_PATH_MASK, CAM980_PATH_FATAL | 0x18u);
	reg_wr(g_csid, CAM980_TOP_MASK, 1u | 0x2000u | 0x100u | 0x10u);
	reg_wr(g_csid, 0x1218u, 0u);
	reg_wr(g_csid, 0x1220u, UINT32_MAX);
	reg_wr(g_csid, 0x1230u, 1u);

	/* PHY3 (sel=4), C-PHY (bit 24=1), 3 trios (lane_count-1=2), lane_assign=0x0210, EPD bit 8 (0x141) */
	uint32_t rx_cfg0 = (OVX9100_LANE_COUNT - 1u) | (OVX9100_LANE_ASSIGN << 4) | (4u << 20) | (1u << 24);
	reg_wr(g_csid, CAM980_RX_CFG0, rx_cfg0);
	reg_wr(g_csid, CAM980_RX_CFG1, (1u << 8) | (1u << 6) | 1u);

	uint32_t path = (OVX9100_VC << 22) | (OVX9100_DT << 16) | (2u << 12) | (1u << 6) | (2u << 8);
	reg_wr(g_csid, CAM980_PATH_CFG0, path);
	reg_wr(g_csid, CAM980_PATH_CONTROL, 0u);
	reg_wr(g_csid, 0x50cu, 0u);
	reg_wr(g_csid, CAM980_PATH_CFG1, 1u << 15);
	reg_wr(g_csid, CAM980_PATH_OVERFLOW, 9u);
	reg_wr(g_csid, 0x548u, 1u);
	reg_wr(g_csid, 0x54cu, 0u);
	reg_wr(g_csid, 0x558u, 0u);
	reg_wr(g_csid, 0x55cu, 0u);
	reg_wr(g_csid, 0x560u, 0u);
	reg_wr(g_csid, 0x564u, 0u);
	reg_wr(g_csid, CAM980_PATH_CFG0, path | (1u << 31));

	reg_wr(g_csid, CAM980_WM_CFG, 0u);
	reg_wr(g_csid, CAM980_WM_IMAGE_CFG0, (DADA_CAM_HEIGHT << 16) | (DADA_CAM_STRIDE / 16u));
	reg_wr(g_csid, CAM980_WM_IMAGE_CFG1, 0u);
	reg_wr(g_csid, CAM980_WM_IMAGE_CFG2, DADA_CAM_STRIDE);
	reg_wr(g_csid, CAM980_WM_PACKER, 0u);
	reg_wr(g_csid, CAM980_WM_FRAME_INCR, g_dma_bytes >> 8);
	reg_wr(g_csid, CAM980_WM_HEADER, 0u);
	reg_wr(g_csid, CAM980_WM_LINE_DONE, 0u);
	reg_wr(g_csid, CAM980_WM_IRQ_PERIOD, 0u);
	reg_wr(g_csid, CAM980_WM_IRQ_PATTERN, 1u);
	reg_wr(g_csid, CAM980_WM_PREFETCH, 0u);
	reg_wr(g_csid, CAM980_WM_PREFETCH_MASK, 0u);
	reg_wr(g_csid, CAM980_WM_ADDR_CONFIG, (uint32_t)(g_slot_pa[0] & 0xffu));
	reg_wr(g_csid, CAM980_BUS_OVERFLOW_CLR, UINT32_MAX);
	g_bus_ovf_stale = reg_rd(g_csid, CAM980_BUS_OVERFLOW);
	return true;
}

bool dada_cam_stream_start(void) {
	if (g_running) return true;
	g_dma_bytes = (DADA_CAM_BYTES + 511u) & ~511u;

	if (!map_all_mmio()) {
		say("MMIO map failed\n");
		return false;
	}
	for (int s = 0; s < 2; s++) {
		if (!g_slot_va[s]) {
			if (!dada_cam_alloc_dma(g_dma_bytes, &g_slot_va[s], &g_slot_pa[s], &g_slot_handle[s])) {
				say("DMA alloc slot %d failed\n", s);
				return false;
			}
			say("DMA slot %d: pa=%#llx bytes=%u\n", s, (unsigned long long)g_slot_pa[s], g_dma_bytes);
		}
		memset((void *)g_slot_va[s], 0, g_dma_bytes);
		dada_cam_flush_dcache(g_slot_va[s], g_dma_bytes);
	}

	if (!clocks_up() || !phy3_up()) {
		say("CAMSS clocks/PHY3 bringup failed\n");
		dada_cam_stream_stop();
		return false;
	}
	if (!dada_ovx9100_power_up_and_init(true)) {
		say("OVX9100 power/init failed\n");
		dada_cam_stream_stop();
		return false;
	}
	if (!csid_configure() || !smmu_enable()) {
		say("CSID/SMMU bringup failed\n");
		dada_cam_stream_stop();
		return false;
	}

	g_writing_slot = 0;
	g_seq = 0;

	say("pre-stream: rx=%#x path=%#x phy_irq=%#x/%#x/%#x/%#x\n",
	    reg_rd(g_csid, CAM980_RX_STATUS), reg_rd(g_csid, CAM980_PATH_STATUS),
	    reg_rd(g_phy3, 0x1138u), reg_rd(g_phy3, 0x113cu),
	    reg_rd(g_phy3, 0x1140u), reg_rd(g_phy3, 0x1144u));

	boolean_t istate = ml_set_interrupts_enabled(FALSE);
	reg_wr(g_csid, CAM980_WM_ADDRESS, (uint32_t)(g_slot_pa[0] >> 8));
	reg_wr(g_csid, CAM980_WM_CFG, 1u);
	reg_wr(g_csid, CAM980_RUP_AUP, CAM980_RUP_AUP_RDI0);
	reg_wr(g_csid, CAM980_PATH_CONTROL, 1u);
	ml_set_interrupts_enabled(istate);

	if (!dada_ovx9100_stream_on()) {
		say("OVX9100 stream_on failed\n");
		dada_cam_stream_stop();
		return false;
	}
	g_running = true;
	say("OVX9100 stream started (2560x1920 RAW10 C-PHY 3-trio)\n");
	return true;
}

bool dada_cam_stream_grab(const uint8_t **out_raw, uint32_t *out_seq, uint64_t *out_ts_us) {
	if (!g_running) return false;

	uint32_t buf_acc = 0, rx_acc = 0, path_acc = 0;
	for (uint32_t elapsed = 0; elapsed < 500000u; elapsed += 1000u) {
		uint32_t buf = reg_rd(g_csid, CAM980_BUF_STATUS);
		uint32_t rx = reg_rd(g_csid, CAM980_RX_STATUS);
		uint32_t path = reg_rd(g_csid, CAM980_PATH_STATUS);
		buf_acc |= buf;
		rx_acc |= rx;
		path_acc |= path;
		if ((buf_acc & CAM980_RDI0_DONE) != 0) {
			uint32_t consumed = reg_rd(g_csid, CAM980_WM_CONSUMED);
			uint32_t finished = g_writing_slot;
			uint32_t next_slot = finished ^ 1u;
			g_writing_slot = next_slot;

			reg_wr(g_csid, CAM980_BUF_CLEAR, CAM980_RDI0_DONE);
			reg_wr(g_csid, CAM980_IRQ_COMMAND, 1u);
			reg_wr(g_csid, CAM980_WM_ADDRESS, (uint32_t)(g_slot_pa[next_slot] >> 8));
			reg_wr(g_csid, CAM980_RUP_AUP, CAM980_RUP_AUP_RDI0);

			dada_cam_flush_dcache(g_slot_va[finished], g_dma_bytes);
			g_seq++;
			if (out_raw) *out_raw = (const uint8_t *)g_slot_va[finished];
			if (out_seq) *out_seq = g_seq;
			if (out_ts_us) *out_ts_us = dada_cam_now_us();
			(void)consumed;
			return true;
		}
		uint32_t ovf = reg_rd(g_csid, CAM980_BUS_OVERFLOW);
		if (ovf != UINT32_MAX && (ovf & ~g_bus_ovf_stale) != 0) {
			say("frame %u bus overflow=%#x rx=%#x path=%#x\n", g_seq + 1u, ovf, rx_acc, path_acc);
			return false;
		}
		udelay_cam(1000u);
	}
	say("frame %u timeout: buf=%#x rx=%#x path=%#x phy_irq=%#x/%#x/%#x/%#x wm_cfg=%#x fifo=%#x fsr=%#x\n",
	    g_seq + 1u, buf_acc, rx_acc, path_acc,
	    reg_rd(g_phy3, 0x1138u), reg_rd(g_phy3, 0x113cu),
	    reg_rd(g_phy3, 0x1140u), reg_rd(g_phy3, 0x1144u),
	    reg_rd(g_csid, CAM980_WM_CFG), reg_rd(g_csid, CAM980_WM_FIFO),
	    (g_smmu && g_smmu_bank != 0xffu) ? reg_rd(g_smmu, g_smmu_cb_off + SMMU_FSR) : 0u);
	/* Sweep settle_count on live PHY3 stream to check C-PHY timing lock */
	if (g_seq == 0) {
		static const uint32_t settles[] = { 6u, 10u, 14u, 20u, 26u, 33u, 42u, 56u };
		for (size_t i = 0; i < sizeof(settles) / sizeof(settles[0]); i++) {
			uint32_t sc = settles[i];
			reg_wr(g_phy3, 0x020cu, sc);
			reg_wr(g_phy3, 0x060cu, sc);
			reg_wr(g_phy3, 0x0a0cu, sc);
			reg_wr(g_csid, CAM980_RX_CLEAR, UINT32_MAX);
			reg_wr(g_csid, CAM980_PATH_CLEAR, UINT32_MAX);
			reg_wr(g_csid, CAM980_BUF_CLEAR, UINT32_MAX);
			reg_wr(g_csid, CAM980_IRQ_COMMAND, 1u);
			uint32_t b = 0, r = 0, p = 0;
			for (uint32_t t = 0; t < 100000u; t += 1000u) {
				b |= reg_rd(g_csid, CAM980_BUF_STATUS);
				r |= reg_rd(g_csid, CAM980_RX_STATUS);
				p |= reg_rd(g_csid, CAM980_PATH_STATUS);
				if ((b & CAM980_RDI0_DONE) != 0) break;
				udelay_cam(1000u);
			}
			say("settle=%u: buf=%#x rx=%#x path=%#x\n", sc, b, r, p);
			if ((b & CAM980_RDI0_DONE) != 0) {
				uint32_t finished = g_writing_slot;
				g_writing_slot = finished ^ 1u;
				reg_wr(g_csid, CAM980_BUF_CLEAR, CAM980_RDI0_DONE);
				reg_wr(g_csid, CAM980_IRQ_COMMAND, 1u);
				reg_wr(g_csid, CAM980_WM_ADDRESS, (uint32_t)(g_slot_pa[g_writing_slot] >> 8));
				reg_wr(g_csid, CAM980_RUP_AUP, CAM980_RUP_AUP_RDI0);
				dada_cam_flush_dcache(g_slot_va[finished], g_dma_bytes);
				g_seq++;
				if (out_raw) *out_raw = (const uint8_t *)g_slot_va[finished];
				if (out_seq) *out_seq = g_seq;
				if (out_ts_us) *out_ts_us = dada_cam_now_us();
				return true;
			}
		}
	}
	return false;
}

void dada_cam_stream_stop(void) {
	if (g_running) {
		(void)dada_ovx9100_stream_off();
		udelay_cam(40000u);
		g_running = false;
	}
	if (g_csid) {
		(void)csid_reset(true);
		reg_wr(g_csid, CAM980_RX_CFG0, 0u);
		reg_wr(g_csid, CAM980_RX_CFG1, 0u);
		reg_wr(g_csid, CAM980_PATH_CFG0, 0u);
		reg_wr(g_csid, CAM980_WM_CFG, 0u);
		(void)poll_reg(g_csid, CAM980_WM_FIFO, UINT32_MAX, 0u, 100000u);
	}
	smmu_disable();
	phy3_down();
	dada_ovx9100_power_down();
	say("OVX9100 stream stopped cleanly (total frames=%u)\n", g_seq);
}

bool dada_cam_stream_is_running(void) {
	return g_running;
}

bool dada_cam_set_exposure(uint32_t exposure_lines, uint32_t gain_q8) {
	if (!g_running) return false;
	if (exposure_lines < 4u) exposure_lines = 4u;
	if (exposure_lines > 2740u) exposure_lines = 2740u;
	if (gain_q8 < 256u) gain_q8 = 256u;
	if (gain_q8 > 4096u) gain_q8 = 4096u;
	/* OVX9100 group hold 0, write exposure (0x3500..0x3502) + gain (0x3508..0x3509), release */
	bool ok = dada_ovx9100_write8(0x3208u, 0x00u);
	ok = ok && dada_ovx9100_write8(0x3500u, (uint8_t)((exposure_lines >> 16) & 0xffu));
	ok = ok && dada_ovx9100_write8(0x3501u, (uint8_t)((exposure_lines >> 8) & 0xffu));
	ok = ok && dada_ovx9100_write8(0x3502u, (uint8_t)(exposure_lines & 0xffu));
	ok = ok && dada_ovx9100_write8(0x3508u, (uint8_t)((gain_q8 >> 8) & 0x1fu));
	ok = ok && dada_ovx9100_write8(0x3509u, (uint8_t)(gain_q8 & 0xffu));
	ok = ok && dada_ovx9100_write8(0x3208u, 0x10u);
	ok = ok && dada_ovx9100_write8(0x3208u, 0xa0u);
	return ok;
}

static bool phy_n_up(uint32_t phy_idx) {
	vm_offset_t base = ml_io_map(0x0ada9000UL + 0x2000UL * phy_idx, 0x2000UL);
	if (!base) return false;
	uint32_t timer_cmd  = 0x10004u + 0x20u * phy_idx;
	uint32_t timer_cbcr = 0x1001cu + 0x20u * phy_idx;
	uint32_t rx_cbcr    = 0x10020u + 0x20u * phy_idx;
	uint32_t saved = reg_rd(g_camcc, timer_cmd + 4u);
	(void)rcg_write(g_camcc, timer_cmd, (saved & ~CAM_RCG_FIELDS) | ((1u << 20) | (1u << 8) | 5u), 2u);
	(void)cbcr_on(g_camcc, timer_cbcr);
	(void)cbcr_on(g_camcc, rx_cbcr);

	reg_wr(base, 0x1014u, 0u);
	reg_wr(base, 0x1000u, 1u);
	udelay_cam(1u);
	if (!poll_reg(base, 0x1184u, 1u << 7, 1u << 7, 10000u)) {
		say("PHY%u REFGEN timeout\n", phy_idx);
		return false;
	}
	reg_wr(base, 0x1014u, 0x2au);
	reg_wr(base, 0x1084u, 0u);
	reg_wr(base, 0x108cu, 0x0eu);
	udelay_cam(1u);
	reg_wr(base, 0x101cu, 0x7au);
	reg_wr(base, 0x1018u, 1u);
	for (size_t i = 0; i < sizeof(k_phy3_cphy_rate) / sizeof(k_phy3_cphy_rate[0]); i++) {
		const struct phy_reg *e = &k_phy3_cphy_rate[i];
		uint32_t v = e->param == 4u ? (OVX9100_SETTLE_COUNT & 0xffu) :
		             (e->param == 8u ? (OVX9100_SETTLE_COUNT >> 8) : e->val);
		reg_wr(base, e->off, v);
		udelay_cam(e->delay_us);
	}
	for (size_t i = 0; i < sizeof(k_phy3_cphy) / sizeof(k_phy3_cphy[0]); i++) {
		reg_wr(base, k_phy3_cphy[i].off, k_phy3_cphy[i].val);
		udelay_cam(k_phy3_cphy[i].delay_us);
	}
	reg_wr(base, 0x102cu, 0xffu); reg_wr(base, 0x1030u, 0xffu); reg_wr(base, 0x1034u, 0xfbu);
	reg_wr(base, 0x1038u, 0xffu); reg_wr(base, 0x103cu, 0x7fu); reg_wr(base, 0x1040u, 0xffu);
	reg_wr(base, 0x1044u, 0xffu); reg_wr(base, 0x1048u, 0xefu); reg_wr(base, 0x104cu, 0xffu);
	reg_wr(base, 0x1050u, 0xffu); reg_wr(base, 0x1054u, 0xffu);
	udelay_cam(100u);
	reg_wr(base, 0x1000u, 0x0eu);
	udelay_cam(3048u);
	return reg_rd(base, 0x1014u) == 0x2au && reg_rd(base, 0x1000u) == 0x0eu;
}

void dada_cam_probe_stream_test(void) {
	say("=== OVX9100 LIVE RAW10 DMA STREAM TEST (5 frames) ===\n");
	if (!dada_cam_stream_start()) {
		say("stream_start FAILED\n");
		return;
	}
	const uint8_t *raw = NULL;
	uint32_t seq = 0;
	uint64_t ts = 0, first_ts = 0;
	int got = 0;
	for (int i = 0; i < 5; i++) {
		if (!dada_cam_stream_grab(&raw, &seq, &ts)) {
			say("grab frame %d FAILED\n", i + 1);
			break;
		}
		if (got == 0) first_ts = ts;
		got++;
		uint32_t minv = 1023u, maxv = 0u, nonzero = 0u, samples = 0u;
		uint64_t sum = 0;
		for (uint32_t y = 240; y < DADA_CAM_HEIGHT - 240; y += 32) {
			const uint8_t *row = raw + (size_t)y * DADA_CAM_STRIDE;
			for (uint32_t x = 0; x < DADA_CAM_WIDTH; x += 16) {
				uint32_t bi = (x >> 2) * 5u;
				uint32_t p0 = ((uint32_t)row[bi] << 2) | (row[bi + 4u] & 3u);
				if (p0 < minv) minv = p0;
				if (p0 > maxv) maxv = p0;
				if (p0 != 0) nonzero++;
				sum += p0;
				samples++;
			}
		}
		uint32_t mean = samples ? (uint32_t)(sum / samples) : 0u;
		say("FRAME #%u OK (+%llu ms): min=%u mean=%u max=%u nz=%u/%u b[0..3]=%02x %02x %02x %02x\n",
		    seq, (unsigned long long)((ts - first_ts) / 1000ULL),
		    minv, mean, maxv, nonzero, samples, raw[0], raw[1], raw[2], raw[3]);
	}
	dada_cam_stream_stop();
	say("=== STREAM TEST DONE: %d/5 frames captured ===\n", got);
}
