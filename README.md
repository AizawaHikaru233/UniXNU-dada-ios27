<p align="center">
  English | <a href="README.zh-CN.md">简体中文</a>
</p>

# UniXNU dada-ios27

Xiaomi 15 (`dada`, Qualcomm SM8750) board repository for [UniXNU](https://github.com/UniXNU/UniXNU), targeting **iOS 27.0.1 (`24A446`, `V57AP` / `iPhone18,3` donor)** on `arm64e` with 4 KiB pages.

> **Upstream notice:** UniXNU does not redistribute copyrighted Apple IPSWs, kernelcaches, disk images, trust caches, Data seeds, or proprietary vendor firmware. Do not redistribute or sell prebuilt packages containing proprietary images. See [CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md) and [Private blobs](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md#private-blobs).
>
> **Vendor firmware:** Stock Qualcomm Adreno 830 firmware files (`gen80000_*.{bin,fw,mbn}`) are not stored in this repository. Extract them from your device's `vendor_a/firmware_mnt` matching the SHA-256 hashes in `proprietary-files.txt` and place them in `.cache/firmware/` (or set `UNIXNU_FIRMWARE_DIR`).

## Target Summary

| Field | Value |
| --- | --- |
| Board (`board.name`) | `dada-ios27` |
| Device | Xiaomi 15 (`dada`) |
| SoC | Qualcomm SM8750 (`feeds.toml` pinned to [`AizawaHikaru233/UniXNU-sm8750-common`](https://github.com/AizawaHikaru233/UniXNU-sm8750-common) `da9bf12b`) |
| OS Profile | `ios-27.0.1-24A446-v57ap` (Darwin `25.5.0`, XNU `12377.121.6`, `arm64e`) |
| Donor IPSW | `iPhone18,3_27.0.1_24A446_Restore.ipsw` (`v57ap`, `chip_id = 33104`, `board_id = 8`) |
| Page Size | 4 KiB (`CONFIG_XNU_ARM64_16K_PAGES=n`, `CONFIG_XNU_NATIVE_CS_HASH_CACHE=y`) |
| Defconfig | `configs/dada_ios27_defconfig` |
| Kit / Package | `package/` (staged as `kits/dada-ios27`) |
| Payload Volume | `DADA27ESP` (224 MiB, `loader = "firmware"`) |
| Userdata | Dedicated 128 GiB dual-boot `unixnu` GPT partition (`lba_bytes = 4096`) |

## Subsystem Status (iOS 27.0.1 / 24A446)

Status reflects the current source tree and commit history in this repository. See [`porting.toml`](porting.toml) for the structured subsystem record (currently `implemented` / `planned`, pending commit-pinned public host/device verification logs).

| Feature | Implementation in repo | Notes |
| --- | --- | --- |
| Storage & Root | `drivers/ShengUfs`, `package/SourceStorage.cpp`, `scripts/prepare-fuxi-root-policies.py`, `scripts/prepare-fuxi-data-seed.py` | SM8750 UFS LUN 0 (`unixnu` GPT partition), `SHNGROOT` v2 verified root (`OS.vroot` / `SystemOS.vroot`), persistent APFS Data volume (default 96 GiB) |
| CPU & DVFS | `ArmCpu`, `package/DadaCpuFreq.cpp`, `package/QcomRpmh.c`, `soc/sm8750/dts/sm8750.dtsi` | 4 KiB `arm64e`, SM8750 Oryon 6E (3.53 GHz) + 2P (4.32 GHz) topology with 12 MiB L2, 25 ms load-based DVFS governor + touch boost + max DDR/LLCC RPMh BCM votes (`dadacpu=2 dadacpumax=4400`) |
| Display | `package/DadaDpu12Backend.cpp`, `package/LegacyDisplayProbe.cpp`, `package/DadaDpuSurvey.cpp` | SM8750 DPU 12.0 scanout (`dpu=2 dpu-scanout=2 vsync=120 ca-triple-buffer=1`), MDSS SPI 83 hardware VBlank (`TEAR_RD_PTR`) IRQ, TE-aligned pipelined latch, per-surface GPU fence sync, and MIPI DSI0 DCS backlight/power (`0x51`/`0x28`/`0x29`) |
| GPU & Metal | `drivers/TurnipAdreno830`, `drivers/Adreno830`, `package/PaganiGpuBoard.cpp`, `scripts/build-dada-turnip830.py`, `scripts/build-dada-a830-metal.py` | Adreno 830 (`0x44050001`), GMU DCVS (`pagani-gpu-dcvs=1 pagani-gpu-dcvs-min=525`) with per-frame load tracking, IRQ display-wake, per-surface non-blocking fence query, and TurnipMetal / `NativeAdrenoMetal.bundle` (`gpu.addon` + `owner-trust.bundle`) |
| Touch & Buttons | `package/DadaSynapticsTouch.cpp`, `drivers/ShengHidInput`, `package/DadaButtonProbe.cpp`, `package/DadaHidButtons.cpp` | Synaptics S3910P TouchComm SPI digitizer (`1200x2670`) with CPU touch boost, PMIC buttons (`hold`, `voldown`, `volup`) via V57AP `IOHIDFamily` |
| USB & Remote | `package/DadaUsbDwc3.cpp`, `package/DadaUsbProbe.cpp`, `scripts/build-dada-usb-27.py`, `tools/dadaremote/` | SM8750 DWC3 USB Device Mode (`AppleUSBXDCI` + `usbmuxd`) with hot-replug watchdog (`usb-hotplug=1`), plus `dada-remoted` (`K90M` v1 live scanout mirror, HID touch, root console, file transfer, 1-click fastboot) |
| Wi-Fi | `drivers/DadaWifi` | WCN7860 (`17cb:110e`) PCIe0 + SMMU + MHI/QMI/WMI, BSD `en0` (`IO80211Interface`, default MTU `1460` / `SIOCSIFMTU`), in-kernel WPA/WPA2-Personal handshake and IPv4 DHCP (`sm8750-wifi=8`) |
| Battery, Charging & Thermal | `package/DadaBatteryThermal.cpp`, `drivers/DadaBaseband/DadaAdspCharger.cpp` | TI BQ27Z561 fuel gauge (I2C `0x55`, GPIO 52/53) + USB VBUS status publishing `AppleSmartBattery`, Qualcomm TSENS0..3 v2 thermal monitor, plus experimental ADSP (`adsp_dtb` PAS 36 + `adsp` PAS 1) + Xiaomi MCA (`0x800a`) Buck/PD/PPS/QC charger driver (WIP, `dada-baseband=1`) |
| KeyStore & Apple Services | `package/KeyStoreProbe.cpp`, `patches/xnu/dada-apple-auth-inject.patch`, `patches/xnu/dada-staged-apps-union.patch`, `patches/xnu/sheng-appsync-user-trust.patch` | `AppleKeyStoreState` (`aks-data-identity=2`), `AppleAuthStore` 48-daemon injection (`unixnu-anisetted` + `unixnu-sapd`), `/Applications` union mount (`staged-apps=1`), and user `.app` ad-hoc trust (`appsync=1`) |
| Cellular Baseband (WIP) | `drivers/DadaBaseband/`, `scripts/build-dada-baseband-27.py`, `docs/BASEBAND-SM8750.md` | SM8750 X80 MPSS + IPA v5.5 / GSI 3.0 hardware map, dual-partition UFS (`modemfirmware_a/b` + `modem_a/b`) & RAM-shadowed RMTFS adapter for `QcomSdx70Baseband` (`Mav25` / DSDS, opt-in `dada-baseband=1`) |
| Bluetooth / Audio | Not implemented | `package/BluetoothFirmware.{c,h}` exists as firmware helper only; audio bring-up is not implemented |

## Components

Declared in `board.toml` `[components] include` (all present in `UniXNU/components.toml`):

- `ArmDTPlatform`
- `ArmCpu`
- `SoftwareAES` (embedded via `scripts/build-dada-legacy-display-27.py`)
- `XnuPrelink`
- `DarwinBoot`
- `ShengUfs`
- `VerifiedRoot`
- `RamBlock` (transitively pulls `VirtioMmioBlock`)
- `GopFramebuffer`
- `AppleKeyStoreState`
- `AdrenoPM4`

## Repository Layout

```text
UniXNU-dada-ios27/
  .github/workflows/
    build-ios27-kernel.yml       # macOS Xcode 26 kernel & Phase 2 root-image workflow
    build-a830-metal.yml         # NativeAdrenoMetal.bundle / gpu.addon / owner-trust workflow
    porting-record.yml           # Upstream porting.toml validation CI workflow
  AGENTS.md                      # Agent/contributor guide aligned with UniXNU docs
  LICENSE                        # BSD-2-Clause-Patent license
  board.toml                     # Format 2 board configuration
  porting.toml                   # Structured 13-area porting record
  proprietary-files.txt          # Stock firmware manifest & SHA-256 pins
  feeds.toml                     # Pinned SM8750 SoC feed (`AizawaHikaru233/UniXNU-sm8750-common`)
  local.toml.example             # Template for ignored machine-local overrides
  unixnu.lock                    # Pinned upstream git revisions written by `unixnu fetch`
  configs/
    dada_ios27_defconfig         # 4 KiB arm64e kernel defconfig
  dts/
    dada.dts                     # Board device tree source
  soc/sm8750/                    # Embedded SM8750 SoC profile (soc.toml, configs, dts, patches)
  os-profiles/
    ios-27.0.1-24A446-v57ap/     # Embedded iOS 27.0.1 V57AP OS profile
  drivers/
    Adreno830/                   # Adreno 830 kernel driver sources
    AdrenoMetal/                 # Legacy placeholder/integration directory
    DadaBaseband/                # SM8750 X80 MPSS/IPA/RMTFS/QTEE + ADSP MCA charger driver
    DadaWifi/                    # WCN7860 Wi-Fi driver
    ShengHidInput/               # HID input driver adaptation
    ShengUfs/                    # SM8750 UFS driver adaptation
    TurnipAdreno830/             # TurnipMetal + Sm8750Gpu Adreno 830 kernel integration
  package/                       # Board kit (DPU 12, touch, buttons, USB, battery/thermal, boot probes)
  patches/xnu/                   # Ordered board XNU patch series (`series`)
  scripts/                       # Archive builders, root/Data seed scripts, ABI JSON pins
  tools/dada-mtlprobe/           # Metal userspace probe utility
```

## Prerequisites

- macOS host with **Xcode 26** (iPhoneOS SDK for `arm64e` iOS 27.0.1 kernel builds).
- Host tools: `cmake`, `ninja`, `llvm` (with `llvm-objcopy`), `unifdef`, and Python 3.
- For Phase 2 root/Data image generation: `blacktop/tap/ipsw` (`brew install blacktop/tap/ipsw`).
- For building `NativeAdrenoMetal.bundle` (`gpu.addon`): `ninja`, `bison`, `llvm` (optional `llvm@17`), Rust `nightly` with `rust-src`, and [chashaochang/NativeMetal-Adreno830](https://github.com/chashaochang/NativeMetal-Adreno830).
- A checkout of [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) cloned with `--recurse-submodules`.
- Device UEFI repository (`uefi-dada`, configured with `Platforms/Xiaomi/dadaPkg/dada.dsc` as listed in `board.toml` `[firmware]`).
- Stock Qualcomm Adreno 830 firmware extracted from your own device (`vendor_a/firmware_mnt`), matching the SHA-256 hashes in [`proprietary-files.txt`](proprietary-files.txt), placed in `.cache/firmware/` (or overridden via `UNIXNU_FIRMWARE_DIR`).

## Local Build

`feeds.toml` already pins the shared [`AizawaHikaru233/UniXNU-sm8750-common`](https://github.com/AizawaHikaru233/UniXNU-sm8750-common) SoC repository. To test local SoC changes instead, copy `local.toml.example` to the ignored `local.toml` (see [Device repository — Local development](https://unixnu.com/porting/device-repository#local-development)):

```toml
# UniXNU-dada-ios27/local.toml
[[source]]
name = "sm8750"
kind = "soc"
local = "/absolute/path/to/UniXNU-dada-ios27/soc/sm8750"
```

From the `UniXNU` checkout (with this repository at `../UniXNU-dada-ios27`):

```sh
DEVICE_DIR=../UniXNU-dada-ios27
DEFCONFIG=dada_ios27_defconfig

./unixnu defconfig "$DEFCONFIG" -D "$DEVICE_DIR"
./unixnu fetch -D "$DEVICE_DIR"
./unixnu status --json -D "$DEVICE_DIR"
./unixnu ipsw fetch -D "$DEVICE_DIR"
./unixnu build kernel -D "$DEVICE_DIR" -j "$(sysctl -n hw.ncpu)"
```

Build the payload and boot image (requires the `uefi-dada` checkout and compiled DTB):

```sh
./unixnu build payload -D "$DEVICE_DIR"
./unixnu bootimg -D "$DEVICE_DIR" --uefi ../uefi-dada --dtb <board>.dtb
```

### Phase 2 Images (Verified Root & Persistent Data)

From this repository directory (mirrors `.github/workflows/build-ios27-kernel.yml`):

```sh
WORK=../UniXNU/out/dada-ios27/ios-27.0.1-24A446-v57ap/dada_ios27
mkdir -p "$WORK/runtime" "$WORK/userdata"

python3 scripts/prepare-fuxi-root-policies.py --os ios-27.0.1-24A446-v57ap --build-tables --keep-dmg
python3 scripts/prepare-fuxi-data-seed.py \
  --os ios-27.0.1-24A446-v57ap \
  --gib 96 \
  --skip-setup \
  --keep-dmg \
  --update-defconfig configs/dada_ios27_defconfig \
  --output "$WORK/runtime/data.dbr" \
  --report "$WORK/runtime/data.dbr.json"

(cd ../UniXNU && ./unixnu build userdata -D ../UniXNU-dada-ios27 \
  --object "OS.vroot=$WORK/fuxi-root/OS.vroot" \
  --object "SystemOS.vroot=$WORK/fuxi-root/SystemOS.vroot")

python3 scripts/make-sparse-root-image.py \
  "$WORK/userdata/userdata-root.img" \
  "$WORK/userdata/userdata-root-sparse.img"
```

### Adreno 830 Metal Bundle (`gpu.addon`)

```sh
python3 scripts/build-dada-a830-metal.py \
  --unixnu ../UniXNU \
  --a830-patches ../NativeMetal-Adreno830 \
  --trustcache ../UniXNU/out/a830-metal/trustcache.bin \
  --work work-a830-metal \
  --out out-a830-metal \
  -j "$(sysctl -n hw.ncpu)"
```

## GitHub Actions Workflows

- `.github/workflows/build-ios27-kernel.yml` (`workflow_dispatch`, `macos-26`): builds the `arm64e` iOS 27.0.1 kernel and optionally generates verified `.vroot` tables, the persistent APFS Data seed (default `96` GiB), TrustCache bundle, and `userdata-root-sparse.img`.
- `.github/workflows/build-a830-metal.yml` (`workflow_dispatch`, `macos-26`): builds `NativeAdrenoMetal.bundle`, `gpu.addon`, and `owner-trust.bundle`.
- `.github/workflows/porting-record.yml` (`push`, `pull_request`): validates `porting.toml` via the upstream `UniXNU/UniXNU` workflow.

## Upstream Status & Remaining Items

This repository is public, carries the `unixnu` GitHub topic, excludes proprietary vendor firmware binaries (documented in `proprietary-files.txt` and loaded from `.cache/firmware/` or `UNIXNU_FIRMWARE_DIR`), pins [`AizawaHikaru233/UniXNU-sm8750-common`](https://github.com/AizawaHikaru233/UniXNU-sm8750-common) in `feeds.toml`, and includes a validated `porting.toml` with `.github/workflows/porting-record.yml`.

Remaining follow-up items:

1. Add `scripts/package.sh` and `.github/workflows/package.yml` once `uefi-dada` checkout coordinates and firmware extraction are finalized (builds currently use `build-ios27-kernel.yml` and `build-a830-metal.yml`).
2. Attach commit-pinned public host/device logs to `porting.toml` to upgrade areas from `implemented` to `host-verified` / `device-verified`.
3. Confirm pickup by the upstream [`sync-devices.yml`](https://github.com/UniXNU/UniXNU/actions/workflows/sync-devices.yml) catalog workflow (runs at `00:00` and `12:00 UTC`).

## References

- [UniXNU Documentation](https://unixnu.com)
- [Port a device](https://unixnu.com/porting/)
- [Device repository reference](https://unixnu.com/porting/device-repository)
- [Device porting records](https://unixnu.com/porting/records)
- [Building and booting](https://unixnu.com/building)
- [Dual-system partition guide](https://unixnu.com/porting/dual-system-partition)
- [Debugging guide](https://unixnu.com/guide/debugging)
- [Component catalog](https://unixnu.com/reference/components)
