# Xiaomi 15 (dada / SM8750) baseband reference

This page records the SM8750 hardware values and software interfaces used by the
baseband and ADSP bring-up. The values come from the Xiaomi 15 HyperOS
`OS4.0.4.0.XOCCNXM` `vendor_boot.img` (`sm8750_base.dtb`), `NON-HLOS.bin`, and
`MODEM-FW.bin`. The implementation adapts `QcomSdx70Baseband` from SM8550
(Snapdragon X70) to SM8750 (Snapdragon X80 MPSS with IPA v5.5 and GSI 3.0) on
iOS 27.0.1 (`V57AP` / `Mav25`).

## Hardware map

| Subsystem | SM8550 (`QcomSdx70Baseband`) | SM8750 (`dada` stock DTS) | Notes |
| --- | --- | --- | --- |
| CommCenter chip ID | `0x001FE0E1` (Mav23) | `0x001F30E1` (Mav25 / V57AP) | Supported through `-DCBS_CHIP_ID=0x001F30E1u` |
| SMEM | `0x81D00000` (`0x200000`) | `0x81D00000` (`0x200000`) | Same address; `hwlocks = <tcsr_mutex 3>` |
| AOP CMD DB | `0x81C60000` (`0x20000`) | `0x81C60000` (`0x20000`) | Same address |
| AOSS QMP | `0x0C300000` (`0x400`) | `0x0C300000` (`0x400`) | Same address |
| APPS SMMU | `0x15000000` (`0x100000`) | `0x15000000` (`0x100000`) | `qcom,qsmmu-v500` |
| MPSS DTB (PAS `0x26`) | `0x9B000000` (`0x80000`) | `0x9B000000` (`0x80000`) | Same address |
| IPA firmware (PAS `0x0F`) | `0x9B080000` (`0x10000`) | `0x9B080000` (`0x10000`) | `ipa_fws.mdt` and `fw_ipa_gsi_5.5_p.elf` |
| IPA GSI | `0x9B090000` (`0xA000`) | `0x9B090000` (`0xA000`) | Same address |
| IPA SMMU SID / IOVA | `0x04A0` / `0x20000000` | `0x04A0` / `0x20000000` | Same values |
| GLINK / SMP2P | PID `1`, SMEM `0x1B3`/`0x1AC` | PID `1`, SMEM `0x1B3`/`0x1AC` | `IPCRTR`, IPCC client `2`, signal `0`/`2` |
| MPSS image (PAS 4) | `0x8A800000` (`0x10800000`) | `0x8BA00000` (`0x0F600000`) | 246 MiB, ending at `0x9B000000` |
| DSM partitions | `0xD4D00000` | `0x84A00000` (`0x4900000`) and `0x89300000` (`0xA80000`) | Assign both with `HLOS -> MSS_MSA` through `MP_ASSIGN` |
| IPCC MPROC | `0x00408000` | `0x00406000` (SPI `0xE5`) | Offset `-0x2000` |
| APPS RSC | SM8550 RSC | `0x16500000` (driver `drv@2` at `0x16520000`, `tcs=0xD00/0x2A0`) | Proxy vote for `cx` and `mx` during MPSS boot |
| IPA MMIO / GSI | `0x01E00000` | `0x03E00000` (GSI `0x03E04000`, `cfg=0x140000`, `hw-ver=0x18`) | `ipa-irq` SPI `0x28F`, `gsi-irq` SPI `0x1B0` |
| IPA IMEM / Q6 SMEM | `0x146A8000` / `0xB000` | `0x14683000` (`0x2000`) / `0xD800` | Identity-mapped in `ipa_smmu_ap` |
| RMTFS shared memory | `0x9C900000` (`0x280000`) | `0x400000` (`qcom,rmtfs_sharedmem@0`) | RAM shadow only; never write back to flash EFS |

## Firmware partitions

The Xiaomi 15 `OS4.0.4.0.XOCCNXM` fastboot package uses these modem inputs:

- `NON-HLOS.bin` on `modem_a`/`modem_b` (4 KiB-sector FAT16) contains `/image/ipa_fws.mdt`, `/image/fw_ipa_gsi_5.5_p.elf`, `adsp.mdt`, `cdsp.mdt`, and WCN7860 Wi-Fi firmware.
- `MODEM-FW.bin` on `modem_fw_a`/`modem_fw_b` carries MPSS `modem.mdt`, `modem_dtb.mdt`, and carrier MBN configuration files.
- EFS/NV partitions (`modemst1`, `modemst2`, `fsc`, and `fsg`) are read into the RAM shadow for RMTFS at `0x400000`. The adapter never writes them back to UFS flash.

## Implementation

### Control plane and dual SIM

- `DadaBasebandMap.h` parameterizes the SM8750 addresses: `LOW_META_BASE=0xD0000000`, `RMTFS=0xD0400000`, dual DSM assignment, and the V57AP `IODeviceTree:/baseband` node with lowercase `mav25` chipset.
- UFS mounts `modemfirmware_a/b` and `modem_a/b` through `fat_mount_prefix`. RMTFS serves `modemst1/2`, `fsc`, and `fsg` from the RAM shadow while flash remains read-only.
- Both physical SIM slots reach `USIM READY` and register LTE (`CS+PS` through VoPS domain promotion). The UI displays dual-SIM signal bars and receives SMS and voice calls.

### Smart Transmit license bridge

- `drivers/DadaBaseband/DadaQtee.cpp` and `drivers/DadaBaseband/DadaQteels.cpp` implement QTEE `ShmBridge`, `SMCInvoke`, and QSEE listeners: RPMB `0x2000` through `ShengUfs`, read-only `persist` ext4 (`FS 0x0a`), `TIME 0x0b`, `CPFM` (UID 119), and QRTR `qteels_v01` (`0x423` / `1059`).
- The worker starts after MPSS GLINK is available. This order avoids the `PAS_INIT_IMAGE` `EBUSY` SMC race and the 217-second `rtsar_framework.c:3546` assertion seen during bring-up.

### IPA data plane and launchd integration

- `patches/xnu/dada-xpc-launchd-mount.patch` overlays `/private/var/ngpu/xpc` onto `/System/Library/xpc`, so PID 1 `launchd` starts `org.unixnu.qcom.cellular` in the root system bootstrap namespace.
- `qcom-cellular` stages `Mav25-2.10.04.Release.bbfw` into `/private/preboot/` and publishes `pdp_ip0` IPv4 and carrier DNS through `SCDynamicStore` (`primary=1 dns_match=1`). Bring-up traffic passed through the interface with no errors.

### Shared ADSP transport

- `drivers/DadaBaseband/DadaAdspCharger.cpp` boots `adsp_dtb` (PAS 36) and `adsp` (PAS 1) from `modem_a/image`, waits for the ADSP SMP2P ready signal, and opens GLINK channels `PMIC_RTR_ADSP_APPS`, `IPCRTR`, and `adsp_apps`.
- The charger path uses Xiaomi MCA (`0x800a`) for PD, PPS, and QC negotiation, probes SC8585, and publishes `ChargerData` and `BatteryData` through `AppleSmartBattery`. `dada_baseband_probe()` starts `dada_adsp_charger_probe()`; `dada-baseband=1` enables the MPSS and CommCenter path.
- The `adsp_apps` channel is shared with the working-tree audio bring-up in `drivers/DadaAudio`. Audio playback and hardware validation are tracked in the Audio area of [`porting.toml`](../porting.toml).

## Host checks

Run from the repository root:

```sh
clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  drivers/DadaBaseband/test_dada_baseband_map.c -o /tmp/test_dada_bb && /tmp/test_dada_bb
clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -Idrivers/DadaBaseband drivers/DadaBaseband/test_dada_qteels.c -o /tmp/test_dada_qteels && /tmp/test_dada_qteels
```

## Current limits

- The record remains at `implemented` pending public host and device logs pinned to a full source revision.
- Audio playback validation is pending, and sleep/resume remains disabled in `board.toml`.
- The cellular and CommCenter path is enabled only with `dada-baseband=1`; the ADSP charger probe runs independently.

## Related files

- [`porting.toml`](../porting.toml)
- [`README.md`](../README.md)
- [`drivers/DadaBaseband/DadaBasebandBoard.cpp`](../drivers/DadaBaseband/DadaBasebandBoard.cpp)
- [`drivers/DadaBaseband/DadaBasebandMap.h`](../drivers/DadaBaseband/DadaBasebandMap.h)
- [`drivers/DadaBaseband/DadaQteels.cpp`](../drivers/DadaBaseband/DadaQteels.cpp)
- [`drivers/DadaBaseband/DadaAdspCharger.cpp`](../drivers/DadaBaseband/DadaAdspCharger.cpp)
- [`drivers/DadaBaseband/test_dada_baseband_map.c`](../drivers/DadaBaseband/test_dada_baseband_map.c)
- [`patches/xnu/dada-xpc-launchd-mount.patch`](../patches/xnu/dada-xpc-launchd-mount.patch)
