// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure XNU BSD en0 (IFNET_SUBFAMILY_WIFI) + Apple80211 (SIOC[SG]A80211) bridge for Xiaomi 15 (dada) iOS 27.
// Connects stock iOS 27 wifid / Settings -> Wi-Fi directly to Sm8750Wifi Level 8 without IONetworkingFamily.
#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <sys/proc.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/copyio.h>
#include <libkern/libkern.h>
extern "C" {
#include <net/bpf.h>
}
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <net/net_kev.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/sockio.h>

#include "Sm8750WifiNet.h"
#include "Sm8750WifiRadio.h"
#include "WifiApple80211.h"

class IONetworkController : public IOService { OSDeclareDefaultStructors(IONetworkController) };
OSDefineMetaClassAndStructors(IONetworkController, IOService)
class IOEthernetController : public IONetworkController { OSDeclareDefaultStructors(IOEthernetController) };
OSDefineMetaClassAndStructors(IOEthernetController, IONetworkController)
class IO80211Controller : public IOEthernetController {
    OSDeclareDefaultStructors(IO80211Controller)
public:
    using IOService::newUserClient;
    IOReturn newUserClient(task_t owningTask, void *security, UInt32 type, OSDictionary *props, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(IO80211Controller, IOEthernetController)

class IONetworkInterface : public IOService { OSDeclareDefaultStructors(IONetworkInterface) };
OSDefineMetaClassAndStructors(IONetworkInterface, IOService)
class IOEthernetInterface : public IONetworkInterface { OSDeclareDefaultStructors(IOEthernetInterface) };
OSDefineMetaClassAndStructors(IOEthernetInterface, IONetworkInterface)
class IO80211Interface : public IOEthernetInterface {
    OSDeclareDefaultStructors(IO80211Interface)
public:
    using IOService::newUserClient;
    IOReturn newUserClient(task_t owningTask, void *security, UInt32 type, OSDictionary *props, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(IO80211Interface, IOEthernetInterface)

extern "C" {
int sm8750_kev_post_msg(struct kev_msg *) __asm__("_kev_post_msg");
errno_t ifnet_set_link_quality(ifnet_t interface, int quality);
void dada_wifi_net_start(IOService *wifiService);
extern volatile int native_staged_apps_stage, native_staged_apps_files, native_staged_apps_error;
extern volatile int native_staged_union_stage, native_staged_union_status, native_lib_union_status, native_ls_store_status;
extern volatile int dada_auth_inject_ok, dada_auth_inject_err, dada_auth_inject_last_err, dada_auth_amfi90_ok;
extern char dada_auth_inject_procs[128];
}

namespace {

using namespace sm8750wifi::a80211;

static const Identity kDadaId = {
    "en0",
    "Sm8750Wifi-dada-WCN7860",
    "Qualcomm WCN7860 Wi-Fi 7",
};

struct DadaWifiNetCtx {
    IOService *wifi = nullptr;
    IOService *ifaceSvc = nullptr;
    ifnet_t ifp = nullptr;
    IOLock *lock = nullptr;
    thread_call_t pollCall = nullptr;
    State *state = nullptr;
    uint8_t *scratch = nullptr;
    uint8_t mac[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01};
    bool linkUp = false;
    bool attached = false;
    int lastDriverAvail = -1;
    uint32_t lastScanDone = 0;
    uint32_t lastAssocGen = 0;
    uint32_t lastAssocDoneGen = 0;
    uint32_t lastAssocState = 0;
    uint32_t lastAssocResult = 0;
    int32_t lastValidRssi = -55;
    uint32_t ioctlCount = 0;
    uint32_t otherIoctlCount = 0;
    uint32_t txCount = 0;
    uint32_t rxCount = 0;
    uint32_t v4TxLog = 0;
    uint32_t v4RxLog = 0;
    uint32_t dhcpTxLog = 0;
    uint32_t dhcpRxLog = 0;
    bool stagedReported = false;
    char diagLog[4096] = {};
    uint32_t diagPos = 0;
};

static DadaWifiNetCtx gNet;

static void netDiagLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void netDiagLog(const char *fmt, ...) {
    char line[192];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    const size_t len = strlen(line);
    if (gNet.diagPos + len + 2 < sizeof(gNet.diagLog)) {
        memcpy(gNet.diagLog + gNet.diagPos, line, len);
        gNet.diagPos += uint32_t(len);
        gNet.diagLog[gNet.diagPos++] = '\n';
        gNet.diagLog[gNet.diagPos] = '\0';
        if (gNet.ifaceSvc) gNet.ifaceSvc->setProperty("dada-wifi-net-log", gNet.diagLog);
    }
}

static int userCopyIn(void *, uint64_t addr, void *to, uint32_t n) {
    return copyin(user_addr_t(addr), to, n);
}
static int userCopyOut(void *, const void *from, uint64_t addr, uint32_t n) {
    return copyout(from, user_addr_t(addr), n);
}

static void postApple80211Event(uint32_t eventCode, const LinkEvent &link = {}) {
    if (!gNet.ifp || !gNet.state) return;
    if (eventCode == kEvLinkChanged && gNet.lock) {
        IOLockLock(gNet.lock);
        gNet.state->linkEvent = link;
        IOLockUnlock(gNet.lock);
    }
    char name[kBsdEventNameSize] = {};
    strlcpy(name, "en0", sizeof(name));
    Power power = {};
    if (eventCode == kEvPowerChanged) {
        power.version = 1;
        power.radios = 1;
        power.state[0] = gNet.state->power ? 1 : 0;
    }
    DriverAvailability avail = {};
    if (eventCode == kEvDriverAvailable) {
        avail.available = sm8750_wifi_assoc_radio_usable() ? 1u : 0u;
    }
    uint8_t assocDoneBuf[540] = {};
    uint8_t bssidEvBuf[28] = {};
    const void *payloadPtr = nullptr;
    uint32_t payloadLen = 0;
    if (eventCode == kEvAssocDone) {
        // iOS 27 (24A446) IO80211 async ASSOC_DONE payload: 540 bytes.
        // Live wifid trace proved +0x214 == 0 yields _dispatchAsyncAssocEvent:-3902 (fail),
        // while +0x214 == 1 (+0x218 == 1) completes Apple80211AssociateAsync with success!
        const int32_t res = gNet.state->association.authorized ? 1
                          : (gNet.state->association.result == 9u ? -3905 : -3924);
        const uint32_t valid = 1u;
        memcpy(assocDoneBuf + 0x214, &res, sizeof(res));
        memcpy(assocDoneBuf + 0x218, &valid, sizeof(valid));
        payloadPtr = assocDoneBuf;
        payloadLen = sizeof(assocDoneBuf);
    } else if (eventCode == kEvBssidChanged) {
        // CoreWiFi expects 28-byte payload for APPLE80211_M_BSSID_CHANGED.
        const uint32_t ver = 1u;
        memcpy(bssidEvBuf, &ver, sizeof(ver));
        if (gNet.state->association.associated) {
            memcpy(bssidEvBuf + 4, gNet.state->association.bssid, 6);
        }
        payloadPtr = bssidEvBuf;
        payloadLen = sizeof(bssidEvBuf);
    } else {
        const auto payload = bsdEventPayload(eventCode, link, false,
                                             eventCode == kEvPowerChanged ? &power : nullptr,
                                             eventCode == kEvDriverAvailable ? &avail : nullptr);
        payloadPtr = payload.data;
        payloadLen = payload.size;
    }
    struct kev_msg ev = {};
    ev.vendor_code = KEV_VENDOR_APPLE;
    ev.kev_class = kEventClass;
    ev.kev_subclass = kEventSubclass;
    ev.event_code = eventCode;
    ev.dv[0].data_ptr = name;
    ev.dv[0].data_length = sizeof(name);
    ev.dv[1].data_ptr = const_cast<void *>(payloadPtr);
    ev.dv[1].data_length = payloadLen;
    (void)sm8750_kev_post_msg(&ev);
}

static void postDlLinkEvent(bool up) {
    if (!gNet.ifp) return;
    struct kev_msg ev = {};
    struct net_event_data nd = {};
    ev.vendor_code = KEV_VENDOR_APPLE;
    ev.kev_class = KEV_NETWORK_CLASS;
    ev.kev_subclass = KEV_DL_SUBCLASS;
    ev.event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
    nd.if_family = IFNET_FAMILY_ETHERNET;
    nd.if_unit = 0;
    strlcpy(nd.if_name, "en", sizeof(nd.if_name));
    ev.dv[0].data_ptr = &nd;
    ev.dv[0].data_length = sizeof(nd);
    (void)sm8750_kev_post_msg(&ev);
}

static void refreshScanLocked() {
    if (!gNet.wifi || !gNet.state) return;
    OSObject *prop = gNet.wifi->copyProperty("sm8750-wifi-scan");
    OSArray *arr = OSDynamicCast(OSArray, prop);
    if (!arr) {
        OSSafeReleaseNULL(prop);
        return;
    }
    ScanSnapshot &snap = gNet.state->scan;
    snap.count = 0;
    const unsigned n = arr->getCount();
    for (unsigned i = 0; i < n && snap.count < sm8750wifi::kScanEntriesMax; ++i) {
        OSDictionary *d = OSDynamicCast(OSDictionary, arr->getObject(i));
        if (!d) continue;
        Bss &b = snap.bss[snap.count];
        memset(&b, 0, sizeof(b));
        OSString *bssid = OSDynamicCast(OSString, d->getObject("bssid"));
        if (!bssid || !parseBssid(bssid->getCStringNoCopy(), b.bssid)) continue;
        if (OSData *sraw = OSDynamicCast(OSData, d->getObject("ssid-raw"))) {
            b.ssidLength = uint8_t(sraw->getLength() <= sm8750wifi::kSsidMax ? sraw->getLength() : sm8750wifi::kSsidMax);
            if (b.ssidLength && sraw->getBytesNoCopy()) memcpy(b.ssid, sraw->getBytesNoCopy(), b.ssidLength);
        } else if (OSString *ssid = OSDynamicCast(OSString, d->getObject("ssid"))) {
            b.ssidLength = uint8_t(ssid->getLength() <= sm8750wifi::kSsidMax ? ssid->getLength() : sm8750wifi::kSsidMax);
            if (b.ssidLength) memcpy(b.ssid, ssid->getCStringNoCopy(), b.ssidLength);
        }
        auto num = [d](const char *key) -> uint32_t {
            OSNumber *v = OSDynamicCast(OSNumber, d->getObject(key));
            return v ? v->unsigned32BitValue() : 0u;
        };
        b.channel = uint16_t(num("channel"));
        b.freq = num("freq");
        b.rssi = int32_t(num("rssi"));
        b.capability = uint16_t(num("capability"));
        b.beaconInterval = uint16_t(num("beacon-interval"));
        if (OSData *rates = OSDynamicCast(OSData, d->getObject("rates"))) {
            b.rateCount = uint8_t(rates->getLength() <= sizeof(b.rates) ? rates->getLength() : sizeof(b.rates));
            if (b.rateCount && rates->getBytesNoCopy()) memcpy(b.rates, rates->getBytesNoCopy(), b.rateCount);
        }
        if (OSData *rsn = OSDynamicCast(OSData, d->getObject("rsn"))) {
            b.rsnLength = uint8_t(rsn->getLength() <= sizeof(b.rsn) ? rsn->getLength() : 0u);
            if (b.rsnLength && rsn->getBytesNoCopy()) memcpy(b.rsn, rsn->getBytesNoCopy(), b.rsnLength);
        }
        if (OSData *rsnxe = OSDynamicCast(OSData, d->getObject("rsnxe"))) {
            b.rsnxeLength = uint8_t(rsnxe->getLength() <= sizeof(b.rsnxe) ? rsnxe->getLength() : 0u);
            if (b.rsnxeLength && rsnxe->getBytesNoCopy()) memcpy(b.rsnxe, rsnxe->getBytesNoCopy(), b.rsnxeLength);
        }
        b.hidden = (d->getObject("hidden") == kOSBooleanTrue);
        ++snap.count;
    }
    OSSafeReleaseNULL(prop);
}

static void syncAssociation(bool notify) {
    if (!gNet.state || !gNet.lock) return;
    struct sm8750_wifi_assoc_snapshot raw = {};
    if (sm8750_wifi_assoc_snapshot(&raw) != 0 || raw.version != SM8750_WIFI_ASSOC_SNAPSHOT_VERSION) return;

    Association next = {};
    next.associated = (raw.associated != 0);
    next.authorized = (raw.authorized != 0);
    next.ssidLength = raw.ssid_length <= sm8750wifi::kSsidMax ? raw.ssid_length : sm8750wifi::kSsidMax;
    memcpy(next.ssid, raw.ssid, next.ssidLength);
    memcpy(next.bssid, raw.bssid, sizeof(next.bssid));
    next.channel = raw.channel;
    next.frequency = raw.frequency_mhz;
    if (raw.rssi_dbm < -5 && raw.rssi_dbm > -110) {
        gNet.lastValidRssi = raw.rssi_dbm;
    }
    next.rssi = next.associated ? ((raw.rssi_dbm < -5 && raw.rssi_dbm > -110) ? raw.rssi_dbm : gNet.lastValidRssi) : 0;
    next.noise = raw.noise_dbm ? raw.noise_dbm : -95;
    next.rate = raw.rate_mbps;
    next.authType = raw.auth_type;
    next.cipher = raw.cipher;
    next.opMode = raw.op_mode ? raw.op_mode : kOpModeStation;
    next.result = raw.associate_result;
    next.generation = raw.join_generation;
    next.linkGeneration = raw.link_generation;
    next.state = raw.state;
    next.phyKind = raw.phy_kind;
    next.bandwidthMhz = raw.bandwidth_mhz ? raw.bandwidth_mhz : 20;
    next.ht40Above = raw.ht40_above;
    next.nss = raw.nss ? raw.nss : 1;
    next.mcs = raw.mcs;
    next.guardIntervalNs = raw.guard_interval_ns ? raw.guard_interval_ns : 800;

    IOLockLock(gNet.lock);
    const Association old = observeAssociation(*gNet.state, next, raw.power != 0, notify);
    const bool changed = (old.associated != next.associated ||
                          old.authorized != next.authorized ||
                          old.result != next.result ||
                          old.generation != next.generation ||
                          old.state != next.state ||
                          memcmp(old.bssid, next.bssid, 6) != 0 ||
                          old.ssidLength != next.ssidLength ||
                          memcmp(old.ssid, next.ssid, sm8750wifi::kSsidMax) != 0);
    if (changed) {
        gNet.lastAssocGen = raw.join_generation;
        gNet.lastAssocState = raw.state;
        gNet.lastAssocResult = raw.associate_result;
    }
    IOLockUnlock(gNet.lock);

    if (notify && changed) {
        LinkEvent le = {};
        le.down = next.authorized ? 0 : 1;
        le.rssi = next.rssi;
        le.noise = uint16_t(next.noise);
        le.involuntary = raw.user_stop ? 0 : 1;
        // Reset completion latch when a new attempt or rearm() starts (res=0).
        if (next.result == 0u && !next.authorized) {
            gNet.lastAssocDoneGen = 0u;
        }
        // Always emit ASSOC_DONE(0) on newlyAuthorized (even after a rearm() on the same generation);
        // only emit failure ASSOC_DONE once per generation attempt.
        const bool newlyAuthorized = next.authorized && (!old.authorized || old.generation != next.generation);
        const bool joinFailed = !next.authorized && next.generation != 0 && next.result >= 2u && !raw.user_stop;
        const bool emitAssocDone = newlyAuthorized ||
                                   (joinFailed && next.generation != gNet.lastAssocDoneGen);
        const bool linkDown = (old.authorized && !next.authorized) || joinFailed;
        if (emitAssocDone && next.generation != 0u) gNet.lastAssocDoneGen = next.generation;
        netDiagLog("assoc gen=%u st=%u ass=%u auth=%u res=%u done=%u dn=%u",
                   next.generation, next.state, next.associated ? 1u : 0u,
                   next.authorized ? 1u : 0u, next.result, emitAssocDone ? 1u : 0u, linkDown ? 1u : 0u);
        printf("[dada-wifi-net] assoc gen=%u st=%u ass=%u auth=%u res=%u ustop=%u done=%u dn=%u\n",
               next.generation, next.state, next.associated ? 1u : 0u,
               next.authorized ? 1u : 0u, next.result, raw.user_stop ? 1u : 0u,
               emitAssocDone ? 1u : 0u, linkDown ? 1u : 0u);
        if (emitAssocDone) postApple80211Event(kEvAssocDone, le);
        if (newlyAuthorized || linkDown) {
            postApple80211Event(kEvLinkChanged, le);
            postApple80211Event(kEvSsidChanged, le);
            postApple80211Event(kEvBssidChanged, le);
        }
    }
}

static void pollTimer(thread_call_param_t, thread_call_param_t) {
    if (!gNet.ifp || !gNet.state) return;
    if (!gNet.stagedReported && gNet.ifaceSvc && (native_staged_union_stage != 0 || native_staged_apps_stage != 0)) {
        gNet.stagedReported = true;
        char stbuf[128];
        snprintf(stbuf, sizeof(stbuf), "apps=%d(f=%d,e=%d) union=%d/%d ls=%d",
                 native_staged_apps_stage, native_staged_apps_files, native_staged_apps_error,
                 native_staged_union_stage, native_staged_union_status, native_ls_store_status);
        gNet.ifaceSvc->setProperty("dada-staged-apps", stbuf);
    }
    if (gNet.ifaceSvc) {
        static int lastAuthSig = -1;
        const int sig = (dada_auth_inject_ok << 16) ^ (dada_auth_inject_err << 8) ^ dada_auth_amfi90_ok;
        if (sig != lastAuthSig) {
            lastAuthSig = sig;
            char abuf[224];
            snprintf(abuf, sizeof(abuf), "libmnt=%d inj=%d/%d(e=%d) amfi90=%d procs=%s",
                     native_lib_union_status, dada_auth_inject_ok, dada_auth_inject_err,
                     dada_auth_inject_last_err, dada_auth_amfi90_ok, dada_auth_inject_procs);
            gNet.ifaceSvc->setProperty("dada-auth-diag", abuf);
        }
    }
    const int avail = sm8750_wifi_assoc_radio_usable() ? 1 : 0;
    if (avail != gNet.lastDriverAvail) {
        gNet.lastDriverAvail = avail;
        netDiagLog("driver_available -> %d", avail);
        postApple80211Event(kEvDriverAvailable);
        if (avail) {
            postApple80211Event(kEvPowerChanged);
            IOLockLock(gNet.lock);
            refreshScanLocked();
            IOLockUnlock(gNet.lock);
            postApple80211Event(kEvScanDone);
        }
    }
    int scanRes = 0;
    uint32_t published = 0;
    const uint32_t doneSeq = sm8750_wifi_scan_done(&scanRes, &published);
    if (doneSeq != gNet.lastScanDone) {
        gNet.lastScanDone = doneSeq;
        IOLockLock(gNet.lock);
        refreshScanLocked();
        IOLockUnlock(gNet.lock);
        postApple80211Event(kEvScanDone);
    }
    syncAssociation(true);

    uint64_t deadline = 0;
    clock_interval_to_deadline(250, kMillisecondScale, &deadline);
    thread_call_enter_delayed(gNet.pollCall, deadline);
}

// ----------------------------------------------------------------------------- Sm8750Wifi TX/RX callbacks
static void wifiNetInput(void *, const uint8_t *frame, uint32_t length, uint32_t) {
    if (!gNet.ifp || !frame || length < ETHER_HDR_LEN || length > SM8750_WIFI_NET_FRAME_MAX) return;
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, length, nullptr, &m) != 0 || !m) return;
    if (mbuf_copyback(m, 0, length, frame, MBUF_DONTWAIT) != 0) {
        mbuf_freem(m);
        return;
    }
    mbuf_pkthdr_setlen(m, length);
    mbuf_pkthdr_setrcvif(m, gNet.ifp);
    // Tap full Ethernet frame for BPF (DHCP/IPConfiguration) before stripping the 14-byte header for ether_demux.
    bpf_tap_in(gNet.ifp, DLT_EN10MB, m, nullptr, 0);
    mbuf_pkthdr_setheader(m, mbuf_data(m));
    mbuf_adj(m, ETHER_HDR_LEN);
    struct ifnet_stat_increment_param st = {};
    st.packets_in = 1;
    st.bytes_in = length;
    if (ifnet_input(gNet.ifp, m, &st) == 0) {
        const uint32_t rx = ++gNet.rxCount;
        const uint16_t eth = (uint16_t(frame[12]) << 8) | frame[13];
        const bool isDhcp = (eth == 0x0800u && length >= 42u && frame[23] == 17u &&
                             ((uint16_t(frame[36]) << 8) | frame[37]) == 68u);
        if (isDhcp && gNet.dhcpRxLog < 6u) {
            ++gNet.dhcpRxLog;
            netDiagLog("DHCP-RX #%u len=%u dst=%02x:%02x:%02x:%02x:%02x:%02x",
                       rx, length, frame[0], frame[1], frame[2], frame[3], frame[4], frame[5]);
        } else if (rx == 1u || rx == 10u || (eth == 0x0800u && gNet.v4RxLog < 4u)) {
            if (eth == 0x0800u) ++gNet.v4RxLog;
            netDiagLog("rx #%u len=%u eth=0x%04x dst=%02x:%02x:%02x:%02x:%02x:%02x",
                       rx, length, eth, frame[0], frame[1], frame[2], frame[3], frame[4], frame[5]);
        }
    } else {
        mbuf_freem(m);
    }
}

static void wifiNetFlush(void *) {}

static void wifiNetLink(void *, int state, const uint8_t *mac, uint32_t rateMbps) {
    const bool up = (state == SM8750_WIFI_LINK_DATA);
    if (mac) {
        memcpy(gNet.mac, mac, 6);
        if (gNet.ifp) (void)ifnet_set_lladdr(gNet.ifp, mac, 6);
    }
    gNet.linkUp = up;
    if (gNet.ifp) {
        (void)ifnet_set_flags(gNet.ifp, up ? IFF_RUNNING : 0, IFF_RUNNING);
        (void)ifnet_set_link_quality(gNet.ifp, up ? IFNET_LQM_THRESH_GOOD : IFNET_LQM_THRESH_OFF);
    }
    printf("[dada-wifi-net] en0 link %s (rate=%u Mbps)\n", up ? "UP" : "DOWN", rateMbps);
    postDlLinkEvent(up);
    syncAssociation(true);
}

// ----------------------------------------------------------------------------- BSD ifnet callbacks
static errno_t wifiIfOutput(ifnet_t ifp, mbuf_t m) {
    if (!m) return 0;
    const size_t len = mbuf_pkthdr_len(m);
    if (!gNet.linkUp || len < 14u || len > SM8750_WIFI_NET_FRAME_MAX) {
        mbuf_freem(m);
        return gNet.linkUp ? EMSGSIZE : ENETDOWN;
    }
    uint8_t eh[42] = {};
    const size_t copyHdr = len < sizeof(eh) ? len : sizeof(eh);
    (void)mbuf_copydata(m, 0, copyHdr, eh);
    const uint16_t eth = (uint16_t(eh[12]) << 8) | eh[13];
    const bool isDhcp = (eth == 0x0800u && len >= 42u && eh[23] == 17u &&
                         ((uint16_t(eh[36]) << 8) | eh[37]) == 67u);
    bpf_tap_out(ifp, DLT_EN10MB, m, nullptr, 0);
    const int err = sm8750_wifi_net_send_mbuf(&gNet, m, uint32_t(len), 0, 0);
    mbuf_freem(m);
    if (isDhcp && gNet.dhcpTxLog < 6u) {
        ++gNet.dhcpTxLog;
        netDiagLog("DHCP-TX len=%u err=%d dst=%02x:%02x:%02x:%02x:%02x:%02x src=%02x:%02x:%02x:%02x:%02x:%02x",
                   uint32_t(len), err, eh[0], eh[1], eh[2], eh[3], eh[4], eh[5],
                   eh[6], eh[7], eh[8], eh[9], eh[10], eh[11]);
    }
    if (err == 0) {
        const uint32_t tx = ++gNet.txCount;
        if (!isDhcp && (tx == 1u || tx == 10u || (eth == 0x0800u && gNet.v4TxLog < 4u))) {
            if (eth == 0x0800u) ++gNet.v4TxLog;
            netDiagLog("tx #%u len=%u eth=0x%04x src=%02x:%02x:%02x:%02x:%02x:%02x",
                       tx, uint32_t(len), eth, eh[6], eh[7], eh[8], eh[9], eh[10], eh[11]);
        }
        struct ifnet_stat_increment_param st = {};
        st.packets_out = 1;
        st.bytes_out = uint32_t(len);
        (void)ifnet_stat_increment(ifp, &st);
    }
    return err;
}

static errno_t wifiIfIoctl(ifnet_t ifp, unsigned long cmd, void *data) {
    if (cmd == kSiocSA80211 || cmd == kSiocGA80211) {
        if (!data || !gNet.state || !gNet.scratch || !gNet.lock) return ENXIO;
        const bool set = (cmd == kSiocSA80211);
        Req rq = {};
        memcpy(&rq, data, sizeof(rq));
        const UserIo io = {nullptr, userCopyIn, userCopyOut};
        const bool scanSet = set && (rq.type == kScanReq || rq.type == kScanReqMultiple);

        struct sm8750_wifi_reg_channels regCh = {};
        const bool haveReg = (sm8750_wifi_reg_channels(&regCh) == 0);

        IOLockLock(gNet.lock);
        if (scanSet || (!set && rq.type == kScanResult && gNet.state->scan.count == 0)) {
            refreshScanLocked();
        }
        uint64_t nowNs = 0;
        absolutetime_to_nanoseconds(mach_continuous_time(), &nowNs);
        gNet.state->nowNs = nowNs;
        Answer a = handle(*gNet.state, kDadaId, set, rq, io, gNet.scratch, haveReg ? &regCh : nullptr);
        const uint32_t n = ++gNet.ioctlCount;
        IOLockUnlock(gNet.lock);

        if (n <= 12u || (set && (rq.type == kAssociate || rq.type == kPower))) {
            char pname[24] = {};
            proc_selfname(pname, sizeof(pname));
            netDiagLog("80211 #%u [%s] %s %s(%d) len=%u -> err=%d eff=0x%x",
                       n, pname, set ? "SET" : "GET", requestName(rq.type), int(rq.type), rq.length, a.error, a.effects);
        }

        if (set && rq.type == kAssociate) {
            if (a.associationProfile) {
                const uint32_t sec = a.associationProfileData.security;
                const uint32_t pskLen = a.associationProfileData.psk_len;
                const uint32_t ssidLen = a.associationProfileData.ssid_len;
                const int e = sm8750_wifi_net_menu_join_profile(&a.associationProfileData);
                sm8750_wifi_profile_wipe(&a.associationProfileData);
                netDiagLog("menu_join ssid=%u sec=%u psk=%u -> e=%d", ssidLen, sec, pskLen, e);
                printf("[dada-wifi-net] SET20 menu_join ssid=%u sec=%u psk=%u -> e=%d\n", ssidLen, sec, pskLen, e);
                if (e) {
                    a.error = e;
                } else {
                    // Wait synchronously for the station to authorize or fail (matching Sm8750Wifi80211::waitAssociationOutcome)
                    // so iOS wifid observes the live association immediately instead of cutting the join and retrying 9x.
                    struct sm8750_wifi_assoc_snapshot raw = {};
                    uint32_t gen = 0;
                    if (sm8750_wifi_assoc_snapshot(&raw) == 0 && raw.version == SM8750_WIFI_ASSOC_SNAPSHOT_VERSION) {
                        gen = raw.join_generation;
                    }
                    uint64_t start = 0, now = 0, elapsedNs = 0;
                    clock_get_uptime(&start);
                    const uint64_t budgetNs = (sm8750_wifi_assoc_radio_usable() ? 10000ULL : 20000ULL) * 1000000ULL;
                    const char *outcome = "timeout";
                    for (;;) {
                        IOSleep(50);
                        memset(&raw, 0, sizeof(raw));
                        if (sm8750_wifi_assoc_snapshot(&raw) != 0 || raw.version != SM8750_WIFI_ASSOC_SNAPSHOT_VERSION) {
                            outcome = "no_snap";
                            break;
                        }
                        clock_get_uptime(&now);
                        absolutetime_to_nanoseconds(now - start, &elapsedNs);
                        if (gen != 0 && raw.join_generation != gen) { outcome = "superseded"; break; }
                        if (!raw.power) { outcome = "power_off"; break; }
                        if (raw.authorized) { outcome = "authorized"; break; }
                        if (raw.associate_result == 2u || raw.associate_result == 9u) {
                            outcome = (raw.associate_result == 9u) ? "timed_out" : "failed";
                            break;
                        }
                        if (elapsedNs >= budgetNs) { outcome = raw.associated ? "assoc_no_auth" : "timeout"; break; }
                    }
                    netDiagLog("wait gen=%u: %s (%llums)", gen, outcome, (unsigned long long)(elapsedNs / 1000000ULL));
                    printf("[dada-wifi-net] SET20 wait gen=%u: %s (%llums)\n", gen, outcome, (unsigned long long)(elapsedNs / 1000000ULL));
                    syncAssociation(true);
                    if (!raw.authorized) {
                        a.error = (raw.associate_result == 9u) ? ETIMEDOUT : EIO;
                    }
                }
            } else {
                netDiagLog("assoc rejected prob=%u len=%u h8=0x%x hC=0x%x kl=%u kc=%u",
                           a.associationProblem, a.associationLayout,
                           a.associationHeader8, a.associationHeaderC,
                           a.associationCredentialLength, a.associationCredentialCipher);
                printf("[dada-wifi-net] SET20 rejected prob=%u len=%u h8=0x%x hC=0x%x kl=%u kc=%u\n",
                       a.associationProblem, a.associationLayout,
                       a.associationHeader8, a.associationHeaderC,
                       a.associationCredentialLength, a.associationCredentialCipher);
            }
        }
        if (scanSet && !a.error) {
            uint32_t serial = 0;
            (void)sm8750_wifi_scan(nullptr, nullptr, 0, &serial);
            postApple80211Event(kEvScanDone);
        }
        if (a.effects & kDoPowerChanged) {
            (void)sm8750_wifi_user_control(a.powerOn ? SM8750_WIFI_USER_ON : SM8750_WIFI_USER_OFF);
            IOLockLock(gNet.lock);
            gNet.state->power = a.powerOn;
            IOLockUnlock(gNet.lock);
            postApple80211Event(kEvPowerChanged);
        }
        if (a.effects & kDoDisassociate) {
            (void)sm8750_wifi_user_control(SM8750_WIFI_USER_LEAVE);
            syncAssociation(true);
        }
        memcpy(data, &rq, sizeof(rq));
        return a.error;
    }

    if (cmd == SIOCGIFMEDIA || cmd == SIOCGIFXMEDIA) {
        auto *ifmr = static_cast<struct ifmediareq *>(data);
        if (!ifmr) return EINVAL;
        const int origCount = ifmr->ifm_count;
        ifmr->ifm_current = IFM_IEEE80211 | IFM_AUTO;
        ifmr->ifm_mask = 0;
        ifmr->ifm_active = IFM_IEEE80211 | IFM_AUTO;
        ifmr->ifm_status = IFM_AVALID | (gNet.linkUp ? IFM_ACTIVE : 0);
        ifmr->ifm_count = 1;
        if (ifmr->ifm_ulist && origCount > 0) {
            int media = IFM_IEEE80211 | IFM_AUTO;
            (void)copyout(&media, user_addr_t(ifmr->ifm_ulist), sizeof(media));
        }
        return 0;
    }

    if (cmd == SIOCSIFFLAGS) {
        const uint16_t flags = ifnet_flags(ifp);
        (void)ifnet_set_flags(ifp, (flags & IFF_UP) && gNet.linkUp ? IFF_RUNNING : 0, IFF_RUNNING);
        return 0;
    }

    if (cmd == SIOCADDMULTI || cmd == SIOCDELMULTI) {
        return 0;
    }

    if (cmd == SIOCGIFDEVMTU) {
        auto *ifr = static_cast<struct ifreq *>(data);
        if (!ifr) return EINVAL;
        ifr->ifr_devmtu.ifdm_current = int(ifnet_mtu(ifp));
        ifr->ifr_devmtu.ifdm_min = 68;
        ifr->ifr_devmtu.ifdm_max = 1500;
        return 0;
    }

    if (cmd == SIOCSIFMTU) {
        auto *ifr = static_cast<struct ifreq *>(data);
        if (!ifr) return EINVAL;
        if (ifr->ifr_mtu < 68 || ifr->ifr_mtu > 1500) return EINVAL;
        (void)ifnet_set_mtu(ifp, uint32_t(ifr->ifr_mtu));
        return 0;
    }

    const uint32_t on = ++gNet.otherIoctlCount;
    if (on <= 12u) {
        netDiagLog("other ioctl #%u cmd=0x%lx", on, cmd);
    }
    return ether_ioctl(ifp, uint32_t(cmd), data);
}

static void wifiIfDetached(ifnet_t) {}

} // namespace

IOReturn IO80211Controller::newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) {
    return kIOReturnUnsupported;
}

IOReturn IO80211Interface::newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) {
    return kIOReturnUnsupported;
}

extern "C" void dada_wifi_net_start(IOService *wifiService) {
    if (gNet.attached || !wifiService) return;
    gNet.wifi = wifiService;
    gNet.lock = IOLockAlloc();
    gNet.state = static_cast<State *>(IOMallocData(sizeof(State)));
    gNet.scratch = static_cast<uint8_t *>(IOMallocData(kScratchBytes));
    gNet.pollCall = thread_call_allocate(pollTimer, nullptr);
    if (!gNet.lock || !gNet.state || !gNet.scratch || !gNet.pollCall) {
        printf("[dada-wifi-net] alloc failed\n");
        return;
    }
    memset(gNet.state, 0, sizeof(State));
    gNet.state->power = true;
    gNet.state->sheng = 0x100u; // enable association snapshot answers for iOS 27 wifid
    gNet.state->accept = 0x03u; // kAcceptInfraEnumerated | kAcceptUnknownSets (refuse GET 96/97 virtual-if probes!)
    gNet.state->gaps = 0x03u;   // enable CHANNELS_INFO(207) + COUNTRY_CODE(51)
    strlcpy(gNet.state->country, "CN", sizeof(gNet.state->country));

    if (OSObject *mObj = wifiService->copyProperty("local-mac-address")) {
        if (OSData *md = OSDynamicCast(OSData, mObj)) {
            if (md->getLength() == 6 && md->getBytesNoCopy()) {
                memcpy(gNet.mac, md->getBytesNoCopy(), 6);
            }
        }
        mObj->release();
    }

    struct ifnet_init_eparams ep = {};
    ep.ver = IFNET_INIT_CURRENT_VERSION;
    ep.len = sizeof(ep);
    ep.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
    ep.uniqueid = "dada-wcn7860-en0";
    ep.uniqueid_len = uint32_t(strlen("dada-wcn7860-en0"));
    ep.name = "en";
    ep.unit = 0;
    ep.family = IFNET_FAMILY_ETHERNET;
    ep.subfamily = IFNET_SUBFAMILY_WIFI;
    ep.type = IFT_ETHER;
    ep.output = wifiIfOutput;
    ep.demux = ether_demux;
    ep.add_proto = ether_add_proto;
    ep.del_proto = ether_del_proto;
    ep.check_multi = ether_check_multi;
    ep.framer = ether_frameout;
    ep.ioctl = wifiIfIoctl;
    ep.set_bpf_tap = nullptr;
    ep.detach = wifiIfDetached;
    ep.softc = &gNet;
    ep.broadcast_addr = "\xff\xff\xff\xff\xff\xff";
    ep.broadcast_len = 6;

    errno_t err = ifnet_allocate_extended(&ep, &gNet.ifp);
    if (err != 0 || !gNet.ifp) {
        printf("[dada-wifi-net] ifnet_allocate_extended failed: %d\n", err);
        return;
    }
    unsigned wifiMtu = 1460u;
    PE_parse_boot_argn("wifi-mtu", &wifiMtu, sizeof(wifiMtu));
    if (wifiMtu < 576u || wifiMtu > 1500u) wifiMtu = 1460u;
    (void)ifnet_set_mtu(gNet.ifp, wifiMtu);
    (void)ifnet_set_addrlen(gNet.ifp, 6);
    (void)ifnet_set_hdrlen(gNet.ifp, 14);
    (void)ifnet_set_flags(gNet.ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST | IFF_UP, 0xffff);
    (void)ifnet_set_baudrate(gNet.ifp, 866000000ULL);

    struct sockaddr_dl sdl = {};
    sdl.sdl_len = sizeof(sdl);
    sdl.sdl_family = AF_LINK;
    sdl.sdl_type = IFT_ETHER;
    sdl.sdl_nlen = 3;
    sdl.sdl_alen = 6;
    memcpy(sdl.sdl_data, "en0", 3);
    memcpy(sdl.sdl_data + 3, gNet.mac, 6);

    err = ifnet_attach(gNet.ifp, &sdl);
    if (err != 0) {
        printf("[dada-wifi-net] ifnet_attach en0 failed: %d\n", err);
        ifnet_release(gNet.ifp);
        gNet.ifp = nullptr;
        return;
    }
    bpfattach(gNet.ifp, DLT_EN10MB, 14);
    gNet.attached = true;

    // Publish IO80211Controller -> IO80211Interface (en0) in IORegistry so configd/wifid discover en0.
    IO80211Controller *ctl = OSTypeAlloc(IO80211Controller);
    IO80211Interface *iface = OSTypeAlloc(IO80211Interface);
    if (ctl && iface && ctl->init() && ctl->attach(wifiService) && ctl->start(wifiService)) {
        ctl->setName("IO80211Controller");
        ctl->setProperty("IOInterfaceName", "en0");
        ctl->setProperty("IOInterfaceNamePrefix", "en");
        ctl->setProperty("IO80211InterfaceRole", "Infrastructure");
        ctl->setProperty("IOBuiltin", kOSBooleanTrue);
        ctl->setProperty("NativeSandboxGrantProcess", "wifid,configd,Preferences,SpringBoard,sharingd,wifip2pd");
        if (OSData *macData = OSData::withBytes(gNet.mac, 6)) {
            ctl->setProperty("IOMACAddress", macData);
            macData->release();
        }
        ctl->registerService();
        if (iface->init() && iface->attach(ctl) && iface->start(ctl)) {
            iface->setName("en0");
            iface->setProperty(kIOBSDNameKey, "en0");
            iface->setProperty("IOBSDName", "en0");
            iface->setProperty("IOInterfaceName", "en0");
            iface->setProperty("IOInterfaceNamePrefix", "en");
            iface->setProperty("IOInterfaceUnit", 0ULL, 32);
            iface->setProperty("IOInterfaceType", 6ULL, 32);
            iface->setProperty("IOInterfaceFlags", 0x8863ULL, 32);
            iface->setProperty("IOInterfaceState", 3ULL, 32);
            iface->setProperty("IOMaxTransferUnit", 1500ULL, 32);
            iface->setProperty("IOBuiltin", kOSBooleanTrue);
            iface->setProperty("IOPrimaryInterface", kOSBooleanTrue);
            iface->setProperty("IO80211InterfaceRole", "Infrastructure");
            iface->setProperty("NativeSandboxGrantProcess", "wifid,configd,Preferences,SpringBoard,sharingd,wifip2pd");
            if (OSData *macData = OSData::withBytes(gNet.mac, 6)) {
                iface->setProperty("IOMACAddress", macData);
                macData->release();
            }
            iface->registerService();
            gNet.ifaceSvc = iface;
            char stbuf[128];
            snprintf(stbuf, sizeof(stbuf), "apps=%d(f=%d,e=%d) union=%d/%d ls=%d",
                     native_staged_apps_stage, native_staged_apps_files, native_staged_apps_error,
                     native_staged_union_stage, native_staged_union_status, native_ls_store_status);
            iface->setProperty("dada-staged-apps", stbuf);
            netDiagLog("en0 attached + IO80211Interface registered (BSD Name=en0)");
        } else {
            iface->release();
        }
    } else {
        OSSafeReleaseNULL(iface);
        OSSafeReleaseNULL(ctl);
    }

    struct sm8750_wifi_net_client client = {};
    client.version = SM8750_WIFI_NET_VERSION;
    client.ctx = &gNet;
    client.input = wifiNetInput;
    client.flush = wifiNetFlush;
    client.link = wifiNetLink;
    const int aerr = sm8750_wifi_net_attach(&client);
    printf("[dada-wifi-net] en0 (IFNET_SUBFAMILY_WIFI) attached! net_attach=%d mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           aerr, gNet.mac[0], gNet.mac[1], gNet.mac[2], gNet.mac[3], gNet.mac[4], gNet.mac[5]);

    postApple80211Event(kEvPowerChanged);
    postApple80211Event(kEvDriverAvailable);
    uint64_t deadline = 0;
    clock_interval_to_deadline(500, kMillisecondScale, &deadline);
    thread_call_enter_delayed(gNet.pollCall, deadline);
}
