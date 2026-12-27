// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) board glue for the Adreno 830 kernel GPU driver.
// Fills Adreno830Board from verified SM8750 device-tree constants (PaganiGpuInputs.h)
// and Xiaomi 15 stock firmware pins (PaganiGpuFirmwarePins.h), bridges ArmCpu SPI
// enable/disable and lock-free bring-up trace capture into XNU printf/FXUFSLOG,
// parses pagani-gpu-* boot arguments, and runs adreno830_start().
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "Adreno830Board.h"
#include "Adreno830Status.h"
#include "PaganiGpuInputs.h"
#include "PaganiGpuFirmwarePins.h"

extern "C" const uint8_t native_adreno_firmware_image[],native_adreno_sqe_firmware_image[],
    native_adreno_aqe_firmware_image[],native_adreno_zap_image[];
extern "C" const uint64_t native_adreno_firmware_image_size,native_adreno_sqe_firmware_image_size,
    native_adreno_aqe_firmware_image_size,native_adreno_zap_image_size;

// Upstream UniXNU ArmCpu exports armcpu_spi_mask(intid, masked); bridge Adreno830's
// armcpu_spi_disable / armcpu_spi_enable expectations cleanly with strong definitions.
extern "C" IOReturn armcpu_spi_mask(uint32_t intid,bool masked);
extern "C" IOReturn armcpu_spi_disable(uint32_t intid) {return armcpu_spi_mask(intid,true);}
extern "C" IOReturn armcpu_spi_enable(uint32_t intid) {return armcpu_spi_mask(intid,false);}

// Shared diagnostic globals exported by LegacyDisplaySupport27.cpp / LegacyDisplayProbe.cpp.
extern "C" char boot_progress_ext[8][48];
extern "C" volatile uint32_t native_gpu_power_stage,native_gpu_metal_stage,native_gpu_probe_done;

namespace {
Adreno830Board board;
bool started;

// Lock-free, IRQ-safe trace ring buffer for A830Trace (boot_progress_trace is called
// while Adreno830Start holds its TraceLock with interrupts disabled).
constexpr unsigned kTraceSlots=256;
constexpr unsigned kTraceLineBytes=128;
char traceRing[kTraceSlots][kTraceLineBytes];
uint32_t traceWriteSeq=0;
char lastRow0[Adreno830StatusRowBytes];

static_assert(PAGANI_GPU_IRQ_SMMU_CB_COUNT==4 && PAGANI_GPU_DDR_KBPS_COUNT<=255 && PAGANI_GPU_CNOC_LEVELS_COUNT==2 &&
              PAGANI_GPU_GMU_KHZ_COUNT==2 && PAGANI_GPU_GMU_VLVL_COUNT==2 && PAGANI_GPU_BIN_COUNT==Adreno830BinCount &&
              PAGANI_GPU_WINDOW_LLCC_COUNT==Adreno830LlccWindows,"generated table sizes match Adreno830Board");
static_assert(PAGANI_GPU_BIN0_COUNT<=Adreno830LevelMax && PAGANI_GPU_BIN1_COUNT<=Adreno830LevelMax &&
              PAGANI_GPU_BIN2_COUNT<=Adreno830LevelMax && PAGANI_GPU_BIN3_COUNT<=Adreno830LevelMax &&
              PAGANI_GPU_BIN4_COUNT<=Adreno830LevelMax && PAGANI_GPU_BIN5_COUNT<=Adreno830LevelMax &&
              PAGANI_GPU_COMMON_LEVEL_COUNT<=PAGANI_GPU_BIN0_COUNT,"power-level bins fit the driver's tables");
const uint32_t ddrKbps[]=PAGANI_GPU_DDR_KBPS;
const Adreno830Level bin0[]=PAGANI_GPU_BIN0_LEVELS,bin1[]=PAGANI_GPU_BIN1_LEVELS,bin2[]=PAGANI_GPU_BIN2_LEVELS,
    bin3[]=PAGANI_GPU_BIN3_LEVELS,bin4[]=PAGANI_GPU_BIN4_LEVELS,bin5[]=PAGANI_GPU_BIN5_LEVELS;
const Adreno830Level *const binLevels[Adreno830BinCount]={bin0,bin1,bin2,bin3,bin4,bin5};
const uint8_t binCounts[Adreno830BinCount]={PAGANI_GPU_BIN0_COUNT,PAGANI_GPU_BIN1_COUNT,PAGANI_GPU_BIN2_COUNT,
    PAGANI_GPU_BIN3_COUNT,PAGANI_GPU_BIN4_COUNT,PAGANI_GPU_BIN5_COUNT};

Adreno830Firmware image(const uint8_t *bytes,uint64_t length,const uint8_t (&pin)[32])
{
    Adreno830Firmware firmware={bytes,length,{}};
    for(unsigned i=0;i<32;++i)firmware.sha256[i]=pin[i];
    return firmware;
}

void fillBoard(Adreno830Board *b)
{
    *b={};
    b->magic=Adreno830BoardMagic;b->version=Adreno830BoardVersion;
    b->gpu=PAGANI_GPU_WINDOW_GPU;b->rscc=PAGANI_GPU_WINDOW_RSCC;b->cx_dbgc=PAGANI_GPU_WINDOW_CX_DBGC;
    b->cx_misc=PAGANI_GPU_WINDOW_CX_MISC;b->gmu=PAGANI_GPU_WINDOW_GMU;b->gmu_ao=PAGANI_GPU_WINDOW_GMU_AO;
    b->gpucc=PAGANI_GPU_WINDOW_GPUCC;b->gcc=PAGANI_GPU_WINDOW_GCC;b->smmu=PAGANI_GPU_WINDOW_SMMU;
    b->cmd_db=PAGANI_GPU_WINDOW_CMD_DB;b->smem=PAGANI_GPU_WINDOW_SMEM;b->zap=PAGANI_GPU_WINDOW_ZAP;
    b->qfprom=PAGANI_GPU_WINDOW_QFPROM;b->rsc_drv2=PAGANI_GPU_WINDOW_RSC_DRV2;
    b->aoss_msgram=PAGANI_GPU_WINDOW_AOSS_MSGRAM;b->ipcc=PAGANI_GPU_WINDOW_IPCC;b->tsens_tm=PAGANI_GPU_WINDOW_TSENS_TM;
    const Adreno830Window llcc[]=PAGANI_GPU_WINDOW_LLCC;
    for(unsigned i=0;i<Adreno830LlccWindows;++i)b->llcc[i]=llcc[i];
    b->chip_id=PAGANI_GPU_CHIP_ID;
    b->soc_id=PAGANI_GPU_SOC_ID;   // Xiaomi 15 SM8750 live soc_id=618 verified
    b->irq_gpu=PAGANI_GPU_IRQ_GPU;b->irq_cx_host=PAGANI_GPU_IRQ_CX_HOST;b->irq_hfi=PAGANI_GPU_IRQ_HFI;b->irq_gmu=PAGANI_GPU_IRQ_GMU;
    b->irq_smmu_global=PAGANI_GPU_IRQ_SMMU_GLOBAL;
    const uint32_t banks[]=PAGANI_GPU_IRQ_SMMU_CB;
    for(unsigned i=0;i<4;++i)b->irq_smmu_cb[i]=banks[i];
    b->irq_scm_waitq=PAGANI_GPU_IRQ_SCM_WAITQ;
    b->sid_gpu=PAGANI_GPU_SID_GPU;b->sid_lpac=PAGANI_GPU_SID_LPAC;b->sid_gmu=PAGANI_GPU_SID_GMU;
    b->slot_gpu=0;b->slot_lpac=3;b->slot_gmu=1;b->cb_gpu=0;b->cb_gmu=2;
    b->smmu_actlr=0x303;
    b->pool_mib=256;   // Sized for 2 GiB owned_memory_size on dada iOS 27 bring-up
    b->qfprom_speedbin_offset=PAGANI_GPU_QFPROM_SPEEDBIN_OFFSET;b->speedbin_bits=PAGANI_GPU_SPEEDBIN_BITS;
    const uint32_t speed[]=PAGANI_GPU_BIN_SPEED,skuCount[]=PAGANI_GPU_BIN_SKU_COUNT,sku[][Adreno830BinSkus]=PAGANI_GPU_BIN_SKU,
        initial[]=PAGANI_GPU_BIN_INITIAL;
    for(unsigned i=0;i<Adreno830BinCount;++i) {
        b->levels[i]=binLevels[i];b->level_count[i]=binCounts[i];b->initial_level[i]=uint8_t(initial[i]);
        b->bin_speed[i]=speed[i];b->bin_sku_count[i]=skuCount[i];
        for(unsigned k=0;k<Adreno830BinSkus;++k)b->bin_sku[i][k]=sku[i][k];
    }
    b->common_level_count=PAGANI_GPU_COMMON_LEVEL_COUNT;
    b->ddr_kbps=ddrKbps;b->ddr_levels=uint8_t(PAGANI_GPU_DDR_KBPS_COUNT);
    const uint32_t cnoc[]=PAGANI_GPU_CNOC_LEVELS,gmuKhz[]=PAGANI_GPU_GMU_KHZ,gmuVlvl[]=PAGANI_GPU_GMU_VLVL;
    for(unsigned i=0;i<2;++i) {b->cnoc_levels[i]=cnoc[i];b->gmu_khz[i]=gmuKhz[i];b->gmu_vlvl[i]=gmuVlvl[i];}
    b->ubwc_mode=PAGANI_GPU_UBWC_MODE;b->min_access_length=PAGANI_GPU_MIN_ACCESS_LENGTH;
    b->highest_bank_bit=16;
    b->gmu_fw=image(native_adreno_firmware_image,native_adreno_firmware_image_size,PAGANI_GPU_FW_GMU_SHA256);
    b->sqe_fw=image(native_adreno_sqe_firmware_image,native_adreno_sqe_firmware_image_size,PAGANI_GPU_FW_SQE_SHA256);
    b->aqe_fw=image(native_adreno_aqe_firmware_image,native_adreno_aqe_firmware_image_size,PAGANI_GPU_FW_AQE_SHA256);
    b->zap_fw=image(native_adreno_zap_image,native_adreno_zap_image_size,PAGANI_GPU_FW_ZAP_SHA256);
}

bool bootArgument(void *,const char *name,uint32_t *value)
{
    return PE_parse_boot_argn(name,value,sizeof *value);
}

void parseKnobs(Adreno830Board *b) {Adreno830ParseKnobs(b,bootArgument,nullptr);}

void dumpStatusAndTrace(IOReturn result)
{
    const Adreno830Status &st=adreno830_status;
    printf("[a830] done ior=0x%x stage=%u state=%u step=0x%x reason=%u boot_ms=%u soc=%u feat=0x%x sbin=%u "
           "reg=0x%llx val=0x%llx exp=0x%llx irq_off=0x%x sticky=[0x%x,0x%x,0x%x,0x%x] qmp=%u coh=%u\n",
           (unsigned)result,(unsigned)st.stage,(unsigned)st.state,(unsigned)st.step,(unsigned)st.reason,
           (unsigned)st.boot_ms,(unsigned)st.soc_id,(unsigned)st.feature_code,(unsigned)st.speed_bin,
           (unsigned long long)st.reg,(unsigned long long)st.value,(unsigned long long)st.expect,
           (unsigned)st.irq_off,(unsigned)st.sticky[0],(unsigned)st.sticky[1],(unsigned)st.sticky[2],
           (unsigned)st.sticky[3],(unsigned)st.qmp,(unsigned)st.coh_limit);
    for(unsigned i=0;i<Adreno830StatusRows;++i) {
        if(st.rows[i][0])printf("[a830-row%u] %s\n",i,st.rows[i]);
    }
    const uint32_t total=__atomic_load_n(&traceWriteSeq,__ATOMIC_ACQUIRE);
    const uint32_t count=total<kTraceSlots?total:kTraceSlots;
    const uint32_t start=total-count;
    const uint32_t maxPrint=128;
    const uint32_t begin=count>maxPrint?(total-maxPrint):start;
    printf("[a830-trace] total=%u showing=%u..%u\n",(unsigned)total,(unsigned)begin,(unsigned)total);
    for(uint32_t seq=begin;seq<total;++seq) {
        const char *line=traceRing[seq%kTraceSlots];
        if(line[0])printf("[a830-tr] %s\n",line);
    }
}

void runStart()
{
    const IOReturn r=adreno830_start(&board);
    const Adreno830Status &st=adreno830_status;
    __atomic_store_n(&native_gpu_power_stage,uint32_t(st.stage),__ATOMIC_RELEASE);
    const uint32_t metal=(st.stage>=A830SMetal && st.state!=A830Failed && r==kIOReturnSuccess)?5u:0u;
    __atomic_store_n(&native_gpu_metal_stage,metal,__ATOMIC_RELEASE);
    __atomic_store_n(&native_gpu_probe_done,1u,__ATOMIC_RELEASE);
    dumpStatusAndTrace(r);
}

void runAsync(void *,wait_result_t) {runStart();}
}

// Strong BootProgress hooks overriding Adreno830Status.cpp's weak no-ops.
extern "C" int boot_progress_trace_enabled(void) {return 1;}

extern "C" void boot_progress_trace(const char *line)
{
    if(!line || !line[0])return;
    const uint32_t seq=__atomic_fetch_add(&traceWriteSeq,1u,__ATOMIC_RELAXED);
    char *dst=traceRing[seq%kTraceSlots];
    unsigned i=0;
    for(;i+1<kTraceLineBytes && line[i];++i)dst[i]=line[i];
    dst[i]=0;
}

extern "C" void boot_progress_gpu_rows(const char (*rows)[Adreno830StatusRowBytes],unsigned count)
{
    if(!rows || !count)return;
    const unsigned n=count<Adreno830StatusRows?count:Adreno830StatusRows;
    for(unsigned i=0;i<n;++i) {
        char *dst=boot_progress_ext[2+i];
        unsigned k=0;
        for(;k<47 && rows[i][k];++k)dst[k]=rows[i][k];
        dst[k]=0;
    }
    if(!ml_at_interrupt_context() && strncmp(lastRow0,rows[0],sizeof(lastRow0))!=0) {
        strlcpy(lastRow0,rows[0],sizeof(lastRow0));
        printf("[a830-st] %s\n",rows[0]);
    }
}

extern "C" void boot_progress_display_status(const char *detail,uint64_t value)
{
    if(!ml_at_interrupt_context() && detail)
        printf("[a830-disp] %s (0x%llx)\n",detail,(unsigned long long)value);
}

extern "C" void pagani_gpu_start(void)
{
    if(__atomic_exchange_n(&started,true,__ATOMIC_ACQ_REL))return;
    uint32_t enable=0;
    if(!PE_parse_boot_argn("pagani-gpu",&enable,sizeof enable) || enable==0) {
        __atomic_store_n(&native_gpu_probe_done,1u,__ATOMIC_RELEASE);
        printf("[a830] skipped (pagani-gpu=%u)\n",(unsigned)enable);
        return;
    }
    printf("[a830] starting SM8750 Adreno 830 bring-up (pool=%u MiB)\n",256u);
    fillBoard(&board);
    parseKnobs(&board);
    if(board.knobs.async==1) {
        thread_t thread=nullptr;
        if(kernel_thread_start(runAsync,nullptr,&thread)==KERN_SUCCESS) {thread_deallocate(thread);return;}
    }
    runStart();
}
