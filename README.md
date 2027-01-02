<p align="center">
  English | <a href="README.zh-CN.md">简体中文</a>
</p>

# UniXNU dada-ios27

Xiaomi 15 (`dada`, Qualcomm SM8750) board repository for [UniXNU](https://github.com/UniXNU/UniXNU). The port targets iOS 27.0.1 (`24A446`, `V57AP` / `iPhone18,3` donor) on `arm64e` with 4 KiB kernel pages.

> **Private blobs:** UniXNU does not redistribute Apple IPSWs, kernelcaches, disk images, trust caches, Data seeds, or proprietary vendor firmware. Do not redistribute or sell prebuilt packages that contain proprietary images. See [CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md) and [Private blobs](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md#private-blobs).
>
> **Vendor firmware:** Stock Qualcomm Adreno 830 firmware (`gen80000_*.{bin,fw,mbn}`) is not stored in this repository. Extract it from the device's `vendor_a/firmware_mnt`, verify the SHA-256 hashes in [`proprietary-files.txt`](proprietary-files.txt), and place it in `.cache/firmware/` or set `UNIXNU_FIRMWARE_DIR`.

## Target

| Field | Value |
| --- | --- |
| Board (`board.name`) | `dada-ios27` |
| Device | Xiaomi 15 (`dada`) |
| SoC | Qualcomm SM8750 (`feeds.toml` pins [`AizawaHikaru233/UniXNU-sm8750-common`](https://github.com/AizawaHikaru233/UniXNU-sm8750-common) at `da9bf12b`) |
| OS profile | `ios-27.0.1-24A446-v57ap` (Darwin `25.5.0`, XNU `12377.121.6`, `arm64e`) |
| Donor IPSW | `iPhone18,3_27.0.1_24A446_Restore.ipsw` (`v57ap`, `chip_id = 33104`, `board_id = 8`) |
| CPU pages | 4 KiB (`CONFIG_XNU_ARM64_16K_PAGES=n`, `CONFIG_XNU_NATIVE_CS_HASH_CACHE=y`) with 16 KiB userland VM patches |
| Defconfig | [`configs/dada_ios27_defconfig`](configs/dada_ios27_defconfig) |
| Kit and package | [`package/`](package/) staged as `kits/dada-ios27` |
| Payload volume | `DADA27ESP`, 224 MiB, `loader = "firmware"` |
| Userdata | Dedicated 128 GiB dual-boot `unixnu` GPT partition with 4096-byte LBAs |

## Current status

This table describes the current source tree. The authoritative structured record, limits, and evidence are in [`porting.toml`](porting.toml). Areas stay at `implemented` until public commit-pinned host or device logs support a higher completion level.

| Area | Implementation |
| --- | --- |
| Storage and root | `drivers/ShengUfs`, `package/SourceStorage.cpp`, and `scripts/prepare-fuxi-*.py`: SM8750 UFS LUN 0, `SHNGROOT` v2 verified root (`OS.vroot` and `SystemOS.vroot`), persistent APFS Data seed (96 GiB default), and persistent oops log. |
| CPU, memory, and scheduling | `package/DadaCpuFreq.cpp`, `package/QcomRpmh.c`, and the XNU patch series: Oryon 6E+2P topology, 15 ms load-based DVFS, 160 ms Race-to-Idle launch pulse, touch boost, dynamic DDR/LLCC BCM votes, Prime-first scheduling, PSCI C4 retention, 16-bit ASIDs, ARM PFZ, 64 KiB mTHP (`dada-vm-mthp64k=3`), ARMv8.4 Range TLBI, 16 KiB userland VM support, and 13.83 GiB usable managed RAM. |
| Display | `package/DadaDpu12Backend.cpp`, `package/LegacyDisplayProbe.cpp`, and `package/DadaDpuSurvey.cpp`: SM8750 DPU 12.0 scanout (`dpu=2 dpu-scanout=2`), MDSS SPI 83 hardware VBlank IRQ (`TEAR_RD_PTR`), TE-aligned pipelined latch, per-surface GPU fence sync, and MIPI DSI0 DCS backlight and panel power control (`0x51`, `0x28`, `0x29`). |
| GPU and Metal | `drivers/Adreno830`, `drivers/TurnipAdreno830`, `package/PaganiGpuBoard.cpp`, and build scripts: Adreno 830 (`0x44050001`), GMU DCVS and thermal tuning, 3 GiB VRAM, LLCC GPU slices, 64 KiB contiguous GPU SMMU PTEs, sandbox grant, TurnipMetal, and `NativeAdrenoMetal.bundle` (`gpu.addon` and `owner-trust.bundle`). Archived Mesa ir3 patches are in `patches/turnip-metal/`. |
| Video | `drivers/DadaVideo` and `scripts/build-dada-video-27.py`: SM8750 Iris VPU 3.5 `Sm8750Video` and `AppleVideoToolboxParavirtualizationDriver` / `UserClient` ported to the iOS 27 `24A446` IOSurface ABI. A nonzero `sm8750-video` boot argument starts the driver; `sm8750-video-vt=1` publishes the VideoToolbox service. |
| Camera | `package/DadaCamera.c`, `package/DadaCameraH16Backend.cpp`, and `package/h16/`: OmniVision OVX9100 rear wide camera on `AppleH16CamIn` with BGGR ISP, AK7316 VAF, and RAW10 DMA streaming (2560x1920 at 30 fps during bring-up). Other camera sensors are not implemented. |
| Input | `package/DadaSynapticsTouch.cpp`, `drivers/ShengHidInput`, `package/DadaButtonProbe.cpp`, and `package/DadaHidButtons.cpp`: Synaptics S3910P TouchComm touch with CPU boost and adaptive idle polling backoff (`4 ms` active, `12 ms` after 1 s idle, `25 ms` after 10 s idle), plus PMIC buttons through the V57AP `IOHIDFamily` stack. |
| USB and remote control | `package/DadaUsbDwc3.cpp`, `package/DadaUsbProbe.cpp`, and `tools/dadaremote/`: DWC3 device mode (`AppleUSBXDCI` and `usbmuxd`) with opt-in `usb-hotplug=1` watchdog, and `dada-remoted` for live scanout mirroring, HID input, root console, CRC32 file transfer, and fastboot reboot over USB. |
| Wi-Fi and Bluetooth | `drivers/DadaWifi`: WCN7860 (`17cb:110e`) PCIe0 with SMMU and MHI/QMI/WMI, BSD `en0` (`IO80211Interface`) with default MTU 1460 and `SIOCSIFMTU`, WPA/WPA2-Personal association, and IPv4 DHCP (`sm8750-wifi=8`). Bluetooth is not implemented beyond `package/BluetoothFirmware.{c,h}` helpers. |
| Cellular baseband | `drivers/DadaBaseband`, `scripts/build-dada-baseband-27.py`, and [`docs/BASEBAND-SM8750.md`](docs/BASEBAND-SM8750.md): SM8750 X80 MPSS and IPA v5.5/GSI 3.0, Mav25 dual-SIM, dual-partition UFS with RAM-shadowed RMTFS, QTEE/SMCInvoke/RPMB `qteels_v01` Smart Transmit bridge, and launchd `qcom-cellular` with PDP IPv4. Enabled with kernel boot argument `dada-baseband=1`. |
| Power, charging, and thermal | `package/DadaBatteryThermal.cpp` and `drivers/DadaBaseband/DadaAdspCharger.cpp`: TI BQ27Z561 fuel gauge, USB VBUS reporting through `AppleSmartBattery`, TSENS0..3 v2 monitoring, and the ADSP charger path (PAS 36/1, GLINK, Xiaomi MCA `0x800a`, SC8585 probe, PD/PPS/QC negotiation, `ChargerData` and `BatteryData` updates). `dada_baseband_probe()` starts the ADSP charger probe; `dada-baseband=1` gates the MPSS and CommCenter path. Sleep and resume remain disabled (`sleep-disabled=1`). |
| Audio | Work in progress in the current tree: `drivers/DadaAudio`, `scripts/build-dada-audio-27.py`, and `NativeIOA2Audio` use the ADSP AudioReach GPR and secondary MI2S path with a 64 KiB SMMU-backed DMA buffer and dual Cirrus Logic CS35L43 amplifiers. Hardware playback validation is pending. |
| KeyStore and Apple services | `package/KeyStoreProbe.cpp` and XNU patches: `AppleKeyStoreState` (`aks-data-identity=2`), AppleAuthStore 48-daemon injection (`unixnu-anisetted` and `unixnu-sapd`), `/Applications` union mount (`staged-apps=1`), ad-hoc user `.app` trust (`appsync=1`), and the WebKit WebGPU `kern.hv_vmm_present` filter. |

## Components

Declared in `board.toml` `[components] include` and resolved from `UniXNU/components.toml`:

- `ArmDTPlatform`
- `ArmCpu`
- `SoftwareAES` (embedded through `scripts/build-dada-legacy-display-27.py`)
- `XnuPrelink`
- `DarwinBoot`
- `ShengUfs`
- `VerifiedRoot`
- `RamBlock` (pulls `VirtioMmioBlock` transitively)
- `GopFramebuffer`
- `AppleKeyStoreState`
- `AdrenoPM4`
- `NativeIOA2Audio` (working-tree audio integration)

## Repository layout

```text
UniXNU-dada-ios27/
  AGENTS.md                         # Agent and contributor guide
  README.md, README.zh-CN.md        # Bilingual repository overview
  board.toml                        # Format 2 board configuration
  porting.toml                      # Structured device record
  feeds.toml, unixnu.lock           # Source pins
  local.toml.example                # Template for ignored local overrides
  proprietary-files.txt             # Firmware manifest and SHA-256 pins
  configs/dada_ios27_defconfig      # iOS 27.0.1 defconfig
  dts/dada.dts                      # Board device tree
  docs/BASEBAND-SM8750.md           # SM8750 baseband reference
  drivers/                          # Adreno830, TurnipAdreno830, DadaBaseband, DadaWifi, DadaVideo, DadaAudio, ShengUfs, ShengHidInput
  kits/ArmSmmu4K/                   # Vendored 4 KiB SMMU kit
  os-profiles/                      # iOS 27.0.1 V57AP profile
  package/                          # Board kit and package/h16 camera backend
  patches/xnu/, patches/turnip-metal/ # XNU and TurnipMetal patch archives
  scripts/                          # Archive builders, image scripts, ABI pins
  soc/sm8750/                       # Embedded SM8750 profile for local overrides
  tools/                            # dada-mtlprobe and dadaremote
  .github/workflows/                # Kernel, Metal bundle, and porting record workflows
```

## Prerequisites

- macOS host with Xcode 26 for `arm64e` iOS 27.0.1 kernel builds.
- Host tools: `cmake`, `ninja`, `llvm` with `llvm-objcopy`, `unifdef`, and Python 3.
- `blacktop/tap/ipsw` (`brew install blacktop/tap/ipsw`) for IPSW extraction and Phase 2 image generation.
- Rust `nightly` with `rust-src`, `ninja`, `bison`, and [chashaochang/NativeMetal-Adreno830](https://github.com/chashaochang/NativeMetal-Adreno830) for `NativeAdrenoMetal.bundle`.
- A [UniXNU](https://github.com/UniXNU/UniXNU) checkout cloned with `--recurse-submodules`.
- A `uefi-dada` checkout containing `Platforms/Xiaomi/dadaPkg/dada.dsc`.
- Stock Adreno 830 firmware extracted from the device and verified against [`proprietary-files.txt`](proprietary-files.txt) in `.cache/firmware/` or under `UNIXNU_FIRMWARE_DIR`.

## Local build

[`feeds.toml`](feeds.toml) pins the shared SM8750 SoC repository. The checked-in `soc/sm8750` tree is used through an ignored `local.toml` override; start from [`local.toml.example`](local.toml.example) when testing local SoC changes. See [Local development](https://unixnu.com/porting/device-repository#local-development).

```toml
# UniXNU-dada-ios27/local.toml
[[source]]
name = "sm8750"
kind = "soc"
local = "/absolute/path/to/UniXNU-dada-ios27/soc/sm8750"
```

From the `UniXNU` checkout with this repository at `../UniXNU-dada-ios27`:

```sh
DEVICE_DIR=../UniXNU-dada-ios27
DEFCONFIG=dada_ios27_defconfig

./unixnu defconfig "$DEFCONFIG" -D "$DEVICE_DIR"
./unixnu fetch -D "$DEVICE_DIR"
./unixnu status --json -D "$DEVICE_DIR"
./unixnu ipsw fetch -D "$DEVICE_DIR"
./unixnu build kernel -D "$DEVICE_DIR" -j "$(sysctl -n hw.ncpu)"
```

Build the payload and boot image with the `uefi-dada` checkout and a compiled DTB. See [Build and boot](https://unixnu.com/building) for the full procedure:

```sh
./unixnu build payload -D "$DEVICE_DIR"
./unixnu bootimg -D "$DEVICE_DIR" --uefi ../uefi-dada --dtb <compiled-board.dtb>
```

### Phase 2 images

From this repository root, matching `.github/workflows/build-ios27-kernel.yml`:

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

### Adreno 830 Metal bundle

```sh
python3 scripts/build-dada-a830-metal.py \
  --unixnu ../UniXNU \
  --a830-patches ../NativeMetal-Adreno830 \
  --trustcache ../UniXNU/out/a830-metal/trustcache.bin \
  --work work-a830-metal \
  --out out-a830-metal \
  -j "$(sysctl -n hw.ncpu)"
```

## GitHub Actions workflows

- `.github/workflows/build-ios27-kernel.yml` (`workflow_dispatch`, `macos-26`): builds the `arm64e` kernel and optionally generates `.vroot` tables, the persistent APFS Data seed, TrustCache bundle, and `userdata-root-sparse.img`.
- `.github/workflows/build-a830-metal.yml` (`workflow_dispatch`, `macos-26`): builds `NativeAdrenoMetal.bundle`, `gpu.addon`, and `owner-trust.bundle`.
- `.github/workflows/porting-record.yml` (`push`, `pull_request`): runs the upstream `UniXNU/UniXNU` porting record check.

## Porting record and contributing

[`porting.toml`](porting.toml) is the authoritative device record. Update the affected areas' findings or evidence with each code change. Completion levels and publication rules are in the [record guide](https://unixnu.com/porting/records).

Repository-wide contribution rules, repository scope, private blob policy, and commit prefixes are defined in the upstream [CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md). Use `feat(<area>)`, `fix(<area>)`, `docs`, `build(<area>)`, or `chore` for new commits. Commit messages describe changes; documentation describes current behavior.

Keep `README.md` and `README.zh-CN.md` in sync. Documentation site sources and generated device pages are maintained in [UniXNU](https://github.com/UniXNU/UniXNU), not in this device repository. Follow the [documentation rules](https://unixnu.com/contributing/documentation#writing-rules) for authored pages in `docs/`.

## Open items

1. Add `scripts/package.sh` and `.github/workflows/package.yml` when `uefi-dada` checkout coordinates and firmware extraction are finalized.
2. Attach public commit-pinned host and device logs to `porting.toml` before promoting areas to `host-verified` or `device-verified`.
3. Validate the audio speaker path on hardware and publish the result.
4. Confirm pickup by the upstream `sync-devices.yml` catalog workflow.

## References

- [UniXNU documentation](https://unixnu.com)
- [Port a device](https://unixnu.com/porting/)
- [Device repository reference](https://unixnu.com/porting/device-repository)
- [Device porting records](https://unixnu.com/porting/records)
- [Building and booting](https://unixnu.com/building)
- [Dual-system partition guide](https://unixnu.com/porting/dual-system-partition)
- [Component catalog](https://unixnu.com/reference/components)
- [SM8750 baseband reference](docs/BASEBAND-SM8750.md)
- [DadaRemote tool](tools/dadaremote/README.md)

## License

BSD-2-Clause-Patent. See [LICENSE](LICENSE). The macOS 27/iOS 27 profile builds on kernel and Data seed work from [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM).
