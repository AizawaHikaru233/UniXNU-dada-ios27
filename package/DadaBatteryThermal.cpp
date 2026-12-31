// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) Real Battery Fuel Gauge (TI BQ27Z561 @ I2C 0x55) & TSENS v2 Thermal Driver.
// Hardware facts grounded in Xiaomi 15 stock DTB (out/dada-stock.dts):
//   - TI BQ27Z561 master fuel gauge @ 0x55 on qupv3_se5_i2c (0x00a94000):
//       TLMM (0x0f100000) GPIO 52 = SDA, GPIO 53 = SCL (pull-up, 2 mA), design capacity 5300 mAh (0x14b4).
//   - Qualcomm TSENS v2 controllers:
//       tsens0 @ 0x0c228000 (15ch), tsens1 @ 0x0c229000 (7ch),
//       tsens2 @ 0x0c22a000 (16ch, CPU/GPU), tsens3 @ 0x0c22b000 (9ch).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>

extern "C" {
void sheng_thermal_probe(void);
void sheng_thermal_level_probe(void);
unsigned sheng_thermal_row(unsigned index, char *row, unsigned size);
volatile uint32_t sheng_thermal_pressure_level = 0;
volatile int32_t dada_tsens_c0_dc = 300;
volatile int32_t dada_tsens_c1_dc = 300;
volatile int32_t dada_batt_temp_cc = 3000;
volatile int32_t native_charger_stats[16] = {};
bool dada_usb_is_plugged(void);
}

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)
public:
    void setNumProp(const char *key, int64_t val, unsigned bits = 32) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(val), bits);
        if (sym && n) setPSProperty(sym, n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(sym);
    }
    void setBoolProp(const char *key, bool val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) setPSProperty(sym, val ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(sym);
    }
    void setStrProp(const char *key, const char *val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSString *s = OSString::withCString(val);
        if (sym && s) setPSProperty(sym, s);
        OSSafeReleaseNULL(s);
        OSSafeReleaseNULL(sym);
    }
    void publishAdapter(bool online, uint32_t mv, int32_t ma) {
        OSDictionary *d = OSDictionary::withCapacity(6);
        if (!d) return;
        auto add32 = [&](const char *k, uint32_t v) {
            if (OSNumber *n = OSNumber::withNumber(v, 32)) {
                d->setObject(k, n);
                n->release();
            }
        };
        if (online) {
            const uint32_t vbusMv = (native_charger_stats[0] != 0 && native_charger_stats[4] >= 4000)
                                    ? uint32_t(native_charger_stats[4]) : (mv > 0 ? mv : 5000u);
            const uint32_t ibusMa = (native_charger_stats[0] != 0 && native_charger_stats[3] >= 500)
                                    ? uint32_t(native_charger_stats[3])
                                    : (native_charger_stats[0] != 0 && native_charger_stats[5] > 100
                                       ? uint32_t(native_charger_stats[5])
                                       : (ma > 0 ? uint32_t(ma) : 500u));
            const uint32_t watts = uint32_t((uint64_t(vbusMv) * uint64_t(ibusMa) + 500000ULL) / 1000000ULL);
            add32(kIOPMPSAdapterDetailsFamilyKey,
                  vbusMv >= 7500u ? uint32_t(kIOPSFamilyCodeUSBAdapter) : uint32_t(kIOPSFamilyCodeUSBHost));
            add32(kIOPMPSAdapterDetailsVoltage, vbusMv);
            add32(kIOPMPSAdapterDetailsAmperageKey, ibusMa);
            add32(kIOPMPSAdapterDetailsWattsKey, watts > 0 ? watts : 5u);
            d->setObject("IsWireless", kOSBooleanFalse);
        } else {
            add32(kIOPMPSAdapterDetailsFamilyKey, uint32_t(kIOPSFamilyCodeDisconnected));
        }
        const OSSymbol *sym = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
        if (sym) {
            setPSProperty(sym, d);
            sym->release();
        }
        d->release();
    }
    void publishState(bool external, bool charging, uint32_t soc, uint32_t mv, int32_t ma,
                      int32_t tempCc, uint32_t remMah, uint32_t fccMah, uint32_t designMah, uint32_t cycles) {
        setBatteryInstalled(true);
        setExternalConnected(external);
        setExternalChargeCapable(external);
        setBoolProp("AppleRawExternalConnected", external);
        setIsCharging(charging);
        setBoolProp("FullyCharged", external && soc >= 100u);
        setCurrentCapacity(soc);
        setMaxCapacity(100u);
        setVoltage(mv);
        setAmperage(ma);
        setCycleCount(cycles);
        setNumProp("AppleRawCurrentCapacity", remMah);
        setNumProp("AppleRawMaxCapacity", fccMah);
        setNumProp("DesignCapacity", designMah);
        setNumProp("NominalChargeCapacity", fccMah);
        setNumProp("InstantAmperage", ma);
        setNumProp("Temperature", tempCc);
        setNumProp("TimeRemaining", charging ? 60 : 600);
        setBoolProp("AtCriticalLevel", soc <= 3u);
        setBoolProp("AtWarnLevel", soc <= 10u);
        setStrProp("DeviceName", "BQ27Z561-dada");
        setStrProp("Serial", "DADA2700C987EFE8");
        publishAdapter(external, mv, ma);
        // Publish ChargerData + BatteryData so iOS 27 powerd/SpringBoard refreshes status bar SOC & charging UI.
        if (OSDictionary *cd = OSDictionary::withCapacity(3)) {
            cd->setObject("IsCharging", charging ? kOSBooleanTrue : kOSBooleanFalse);
            if (OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(0), 64)) { cd->setObject("NotChargingReason", n); n->release(); }
            if (OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(0), 32)) { cd->setObject("SlowChargingReason", n); n->release(); }
            if (const OSSymbol *sym = OSSymbol::withCString("ChargerData")) {
                setPSProperty(sym, cd);
                sym->release();
            }
            cd->release();
        }
        if (OSDictionary *bd = OSDictionary::withCapacity(5)) {
            if (OSString *s = OSString::withCString("DADA2700C987EFE8")) { bd->setObject("Serial", s); s->release(); }
            if (OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(soc), 32)) { bd->setObject("StateOfCharge", n); n->release(); }
            if (OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(designMah), 32)) { bd->setObject("DesignCapacity", n); n->release(); }
            if (OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(cycles), 32)) { bd->setObject("CycleCount", n); n->release(); }
            if (OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(mv), 32)) { bd->setObject("Voltage", n); n->release(); }
            if (const OSSymbol *sym = OSSymbol::withCString("BatteryData")) {
                setPSProperty(sym, bd);
                sym->release();
            }
            bd->release();
        }
    }
};
OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

namespace {

struct MmioWin {
    IOMemoryMap *map = nullptr;
    vm_offset_t va = 0;
};

static bool mapMmio(MmioWin &w, uint64_t phys, uint64_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? w.map->getVirtualAddress() : 0;
    return w.va != 0;
}

static inline uint32_t rd32(vm_offset_t a) { return *reinterpret_cast<volatile uint32_t *>(a); }
static inline void wr32(vm_offset_t a, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(a) = v; }

// ---- SM8750 TLMM Open-Drain Bitbang I2C for BQ27Z561 @ 0x55 (GPIO 52 SDA, GPIO 53 SCL) ----
constexpr uint64_t kTlmmPhys = 0x0f100000ULL, kTlmmSize = 0x102000ULL;
constexpr unsigned kPinSda = 52u, kPinScl = 53u;
constexpr uint8_t kBqAddr = 0x55u;

struct TsensDesc {
    uint64_t phys;
    uint32_t sensors;
    MmioWin win;
    int32_t maxDc;
};

static TsensDesc gTsens[4] = {
    {0x0c228000ULL, 15u, {}, 300},
    {0x0c229000ULL,  7u, {}, 300},
    {0x0c22a000ULL, 16u, {}, 300},
    {0x0c22b000ULL,  9u, {}, 300},
};

struct DadaPowerCtx {
    bool started = false;
    MmioWin tlmm;
    AppleSmartBattery *batt = nullptr;
    thread_call_t pollCall = nullptr;
    IOLock *lock = nullptr;

    // Last good battery reading (defaults safe if I2C NACKs before bus ready)
    bool haveGauge = false;
    bool cpProbed = false;
    uint8_t cpAddr = 0;
    uint8_t cpId = 0;
    uint32_t i2cOk = 0;
    uint32_t i2cFail = 0;
    uint32_t soc = 75u;
    uint32_t mv = 4000u;
    int32_t ma = 0;
    int32_t tempCc = 3000;       // centi-Celsius (30.00 C)
    uint32_t remMah = 3975u;
    uint32_t fccMah = 5300u;
    uint32_t designMah = 5300u;
    uint32_t cycles = 1u;
    uint16_t flags = 0x0040u;    // DSG bit set initially
    bool external = false;
    bool charging = false;

    // Thermal telemetry
    int32_t maxSocDc = 320;      // deci-Celsius (32.0 C)
    uint32_t validSensors = 0;
    char thermalRow[128] = "tsens=init";
};

static DadaPowerCtx gPwr;

static inline vm_offset_t gpioCfg(unsigned pin) { return gPwr.tlmm.va + 0x1000UL * pin; }
static inline vm_offset_t gpioIo(unsigned pin) { return gPwr.tlmm.va + 0x1000UL * pin + 4UL; }

// Open-drain helpers: pull-up = 3, func = 0, drive = 2mA (0 << 6).
static inline void odRelease(unsigned pin) {
    wr32(gpioCfg(pin), 3u); // input with internal pull-up
}
static inline void odLow(unsigned pin) {
    wr32(gpioIo(pin), 0u);
    wr32(gpioCfg(pin), 3u | (1u << 9)); // output driving 0
}
static inline bool odRead(unsigned pin) {
    return (rd32(gpioIo(pin)) & 1u) != 0;
}

static bool sclHighWait() {
    odRelease(kPinScl);
    for (unsigned i = 0; i < 400u; ++i) {
        if (odRead(kPinScl)) return true;
        IODelay(5);
    }
    return odRead(kPinScl);
}

static void i2cStart() {
    odRelease(kPinSda);
    (void)sclHighWait();
    IODelay(5);
    odLow(kPinSda);
    IODelay(5);
    odLow(kPinScl);
    IODelay(5);
}

static void i2cStop() {
    odLow(kPinSda);
    IODelay(5);
    (void)sclHighWait();
    IODelay(5);
    odRelease(kPinSda);
    IODelay(5);
}

static bool i2cWriteByte(uint8_t byte) {
    for (int bit = 7; bit >= 0; --bit) {
        if (byte & (1u << bit)) odRelease(kPinSda);
        else odLow(kPinSda);
        IODelay(4);
        if (!sclHighWait()) return false;
        IODelay(5);
        odLow(kPinScl);
        IODelay(4);
    }
    odRelease(kPinSda);
    IODelay(4);
    if (!sclHighWait()) return false;
    IODelay(4);
    const bool ack = !odRead(kPinSda);
    odLow(kPinScl);
    IODelay(4);
    return ack;
}

static uint8_t i2cReadByte(bool sendAck) {
    uint8_t val = 0;
    odRelease(kPinSda);
    for (int bit = 7; bit >= 0; --bit) {
        IODelay(4);
        (void)sclHighWait();
        IODelay(4);
        if (odRead(kPinSda)) val |= uint8_t(1u << bit);
        odLow(kPinScl);
        IODelay(4);
    }
    if (sendAck) odLow(kPinSda);
    else odRelease(kPinSda);
    IODelay(4);
    (void)sclHighWait();
    IODelay(5);
    odLow(kPinScl);
    odRelease(kPinSda);
    IODelay(4);
    return val;
}

static bool i2cReadReg8(uint8_t addr, uint8_t reg, uint8_t &out) {
    if (!gPwr.tlmm.va) return false;
    i2cStart();
    if (!i2cWriteByte(uint8_t((addr << 1) | 0u))) { i2cStop(); return false; }
    if (!i2cWriteByte(reg)) { i2cStop(); return false; }
    odRelease(kPinSda);
    IODelay(4);
    if (!sclHighWait()) { i2cStop(); return false; }
    IODelay(5);
    odLow(kPinSda);
    IODelay(5);
    odLow(kPinScl);
    IODelay(5);
    if (!i2cWriteByte(uint8_t((addr << 1) | 1u))) { i2cStop(); return false; }
    out = i2cReadByte(false);
    i2cStop();
    return true;
}

static bool bqRead16(uint8_t cmd, uint16_t &out) {
    if (!gPwr.tlmm.va) return false;
    i2cStart();
    if (!i2cWriteByte(uint8_t((kBqAddr << 1) | 0u))) { i2cStop(); return false; }
    if (!i2cWriteByte(cmd)) { i2cStop(); return false; }
    // Repeated START
    odRelease(kPinSda);
    IODelay(4);
    if (!sclHighWait()) { i2cStop(); return false; }
    IODelay(5);
    odLow(kPinSda);
    IODelay(5);
    odLow(kPinScl);
    IODelay(5);
    if (!i2cWriteByte(uint8_t((kBqAddr << 1) | 1u))) { i2cStop(); return false; }
    const uint8_t lo = i2cReadByte(true);
    const uint8_t hi = i2cReadByte(false);
    i2cStop();
    out = uint16_t(lo | (uint16_t(hi) << 8));
    return true;
}

static void pollTsens() {
    int32_t maxDc = -1000;
    uint32_t validCount = 0;
    for (unsigned c = 0; c < 4u; ++c) {
        int32_t cMax = -1000;
        if (gTsens[c].win.va) {
            for (unsigned s = 0; s < gTsens[c].sensors; ++s) {
                const uint32_t v = rd32(gTsens[c].win.va + 0x00a0UL + 4UL * s);
                if (!(v & (1u << 21))) continue; // VALID bit
                int32_t raw = int32_t(v & 0xfffu);
                if (raw & 0x800) raw |= ~0xfff;  // sign-extend 12-bit decidegrees C
                if (raw < -400 || raw > 1400) continue;
                ++validCount;
                if (raw > cMax) cMax = raw;
                if (raw > maxDc) maxDc = raw;
            }
        }
        if (cMax > -1000) gTsens[c].maxDc = cMax;
    }
    if (validCount > 0 && maxDc > -1000) {
        gPwr.maxSocDc = maxDc;
        gPwr.validSensors = validCount;
        __atomic_store_n(&dada_tsens_c0_dc, gTsens[0].maxDc, __ATOMIC_RELEASE);
        __atomic_store_n(&dada_tsens_c1_dc, gTsens[1].maxDc, __ATOMIC_RELEASE);
        uint32_t level = 0;
        if (maxDc >= 960) level = 3;
        else if (maxDc >= 900) level = 2;
        else if (maxDc >= 750) level = 1;
        __atomic_store_n(&sheng_thermal_pressure_level, level, __ATOMIC_RELEASE);
        snprintf(gPwr.thermalRow, sizeof(gPwr.thermalRow),
                 "max=%d.%dC(lv=%u n=%u) t0=%d.%d t1=%d.%d t2=%d.%d t3=%d.%d",
                 maxDc / 10, (maxDc >= 0 ? maxDc : -maxDc) % 10, level, validCount,
                 gTsens[0].maxDc / 10, (gTsens[0].maxDc >= 0 ? gTsens[0].maxDc : -gTsens[0].maxDc) % 10,
                 gTsens[1].maxDc / 10, (gTsens[1].maxDc >= 0 ? gTsens[1].maxDc : -gTsens[1].maxDc) % 10,
                 gTsens[2].maxDc / 10, (gTsens[2].maxDc >= 0 ? gTsens[2].maxDc : -gTsens[2].maxDc) % 10,
                 gTsens[3].maxDc / 10, (gTsens[3].maxDc >= 0 ? gTsens[3].maxDc : -gTsens[3].maxDc) % 10);
    }
}

static void pollBatteryAndPublish() {
    uint16_t rawMv = 0, rawSoc = 0, rawTemp = 0, rawCur = 0, rawFlags = 0, rawRem = 0, rawFcc = 0, rawCyc = 0;
    const bool okMv = bqRead16(0x08u, rawMv);
    const bool okSoc = okMv && bqRead16(0x2cu, rawSoc);
    if (okMv && okSoc && rawMv >= 2500u && rawMv <= 5000u && rawSoc <= 100u) {
        gPwr.haveGauge = true;
        ++gPwr.i2cOk;
        gPwr.mv = rawMv;
        gPwr.soc = rawSoc;
        if (bqRead16(0x0cu, rawCur)) gPwr.ma = int16_t(rawCur);
        if (bqRead16(0x0au, rawFlags)) gPwr.flags = rawFlags;
        if (bqRead16(0x06u, rawTemp) && rawTemp >= 2530u && rawTemp <= 3630u) {
            gPwr.tempCc = int32_t(rawTemp) * 10 - 27315;
        }
        if (bqRead16(0x10u, rawRem) && rawRem <= 10000u) gPwr.remMah = rawRem;
        if (bqRead16(0x12u, rawFcc) && rawFcc >= 1000u && rawFcc <= 10000u) gPwr.fccMah = rawFcc;
        if (bqRead16(0x2au, rawCyc) && rawCyc <= 10000u) gPwr.cycles = rawCyc;
        const bool usbPlugged = dada_usb_is_plugged() || (native_charger_stats[0] != 0);
        const bool isChargingHw = (gPwr.ma > 20) || ((gPwr.flags & 0x0040u) == 0);
        gPwr.external = isChargingHw || usbPlugged;
        gPwr.charging = (isChargingHw || usbPlugged) && (gPwr.soc < 100u || gPwr.ma > 20);
    } else {
        ++gPwr.i2cFail;
    }

    if (!gPwr.cpProbed && gPwr.tlmm.va) {
        gPwr.cpProbed = true;
        uint8_t id = 0;
        if (i2cReadReg8(0x6eu, 0x6eu, id)) {
            gPwr.cpAddr = 0x6eu;
            gPwr.cpId = id;
        } else if (i2cReadReg8(0x6fu, 0x6eu, id)) {
            gPwr.cpAddr = 0x6fu;
            gPwr.cpId = id;
        }
        printf("[dada-cp] probe addr=%#x id=%#x\n", gPwr.cpAddr, gPwr.cpId);
    }

    native_charger_stats[6] = int32_t(gPwr.soc);
    native_charger_stats[7] = gPwr.ma;
    __atomic_store_n(&dada_batt_temp_cc, gPwr.tempCc, __ATOMIC_RELEASE);

    if (gPwr.batt) {
        AppleSmartBattery *b = gPwr.batt;
        b->publishState(gPwr.external, gPwr.charging, gPwr.soc, gPwr.mv, gPwr.ma,
                        gPwr.tempCc, gPwr.remMah, gPwr.fccMah, gPwr.designMah, gPwr.cycles);

        char bdiag[180];
        snprintf(bdiag, sizeof(bdiag),
                 "gauge=%u(ok=%u fail=%u) soc=%u%% mv=%u ma=%d temp=%d.%02dC rem=%u/%u cyc=%u ext=%u chg=%u cp=%#x/%#x",
                 gPwr.haveGauge ? 1u : 0u, gPwr.i2cOk, gPwr.i2cFail, gPwr.soc, gPwr.mv, gPwr.ma,
                 gPwr.tempCc / 100, (gPwr.tempCc >= 0 ? gPwr.tempCc : -gPwr.tempCc) % 100,
                 gPwr.remMah, gPwr.fccMah, gPwr.cycles, gPwr.external ? 1u : 0u, gPwr.charging ? 1u : 0u,
                 gPwr.cpAddr, gPwr.cpId);
        b->setProperty("dada-battery-diag", bdiag);
        b->setProperty("dada-thermal-diag", gPwr.thermalRow);
        b->updateStatus();
    }
}

static void powerPollTimer(thread_call_param_t, thread_call_param_t) {
    pollTsens();
    pollBatteryAndPublish();
    uint64_t deadline = 0;
    clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
    thread_call_enter_delayed(gPwr.pollCall, deadline);
}

} // namespace

extern "C" unsigned sheng_thermal_row(unsigned index, char *row, unsigned size) {
    if (index != 0 || !row || size == 0) return 0;
    strlcpy(row, gPwr.thermalRow, size);
    return unsigned(strlen(row));
}

extern "C" void sheng_thermal_level_probe(void) {}

extern "C" void sheng_thermal_probe(void) {
    if (gPwr.started) return;
    gPwr.started = true;
    gPwr.lock = IOLockAlloc();
    gPwr.pollCall = thread_call_allocate(powerPollTimer, nullptr);
    (void)mapMmio(gPwr.tlmm, kTlmmPhys, kTlmmSize);
    for (unsigned c = 0; c < 4u; ++c) {
        (void)mapMmio(gTsens[c].win, gTsens[c].phys, 0x1000ULL);
    }

    IOService *platform = IOService::getPlatform();
    AppleSmartBattery *batt = OSTypeAlloc(AppleSmartBattery);
    if (platform && batt && batt->init() && batt->attach(platform)) {
        batt->setName("AppleSmartBattery");
        if (batt->start(platform)) {
            batt->registerService();
            gPwr.batt = batt;
        } else {
            batt->detach(platform);
            batt->release();
        }
    } else {
        OSSafeReleaseNULL(batt);
    }

    pollTsens();
    pollBatteryAndPublish();
    printf("[dada-power] AppleSmartBattery + TSENS0..3 started (gauge=%u soc=%u%% mv=%u ma=%d %s)\n",
           gPwr.haveGauge ? 1u : 0u, gPwr.soc, gPwr.mv, gPwr.ma, gPwr.thermalRow);

    if (gPwr.pollCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(gPwr.pollCall, deadline);
    }
}
