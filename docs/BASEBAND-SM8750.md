# Xiaomi 15 (`dada` / SM8750) Baseband & Dual-SIM Bring-Up Reference

Hardware parameters verified from Xiaomi 15 HyperOS (`OS4.0.4.0.XOCCNXM`) `vendor_boot.img` (`sm8750_base.dtb`) and `NON-HLOS.bin` (4 KiB-sector FAT16) for adapting `UniXNU/drivers/QcomSdx70Baseband` (SM8550 / X70) to **SM8750 (Snapdragon X80 integrated MPSS + IPA v5.5 / GSI 3.0)** on **iOS 27.0.1 (`V57AP` / `Mav25`)**.

## 1. Verified SM8550 vs SM8750 (`dada`) Delta Table

| Subsystem | SM8550 (`QcomSdx70Baseband`) | SM8750 (`dada` stock DTS) | Notes |
| --- | --- | --- | --- |
| CommCenter ChipId | `0x001FE0E1` (Mav23) | `0x001F30E1` (**Mav25 / V57AP**) | Already supported via `-DCBS_CHIP_ID=0x001F30E1u` |
| SMEM | `0x81D00000` (`0x200000`) | `0x81D00000` (`0x200000`) | Identical (`hwlocks = <tcsr_mutex 3>`) |
| AOP CMD DB | `0x81C60000` (`0x20000`) | `0x81C60000` (`0x20000`) | Identical |
| AOSS QMP | `0x0C300000` (`0x400`) | `0x0C300000` (`0x400`) | Identical |
| APPS SMMU | `0x15000000` (`0x100000`) | `0x15000000` (`0x100000`) | Identical (`qcom,qsmmu-v500`) |
| MPSS DTB (`PAS 0x26`) | `0x9B000000` (`0x80000`) | `0x9B000000` (`0x80000`) | Identical |
| IPA FW (`PAS 0x0F`) | `0x9B080000` (`0x10000`) | `0x9B080000` (`0x10000`) | Identical (`ipa_fws.mdt` + `fw_ipa_gsi_5.5_p.elf`) |
| IPA GSI | `0x9B090000` (`0xA000`) | `0x9B090000` (`0xA000`) | Identical |
| IPA SMMU SID / IOVA | `0x04A0` / `0x20000000` | `0x04A0` / `0x20000000` | Identical |
| GLINK / SMP2P | PID `1`, SMEM `0x1B3`/`0x1AC` | PID `1`, SMEM `0x1B3`/`0x1AC` | Identical (`IPCRTR`, IPCC client `2`, sig `0`/`2`) |
| **MPSS Image (`PAS 4`)** | `0x8A800000` (`0x10800000`) | **`0x8BA00000` (`0x0F600000`)** | 246 MiB, ends right at `0x9B000000` |
| **DSM Partitions** | `0xD4D00000` | **`0x84A00000` (`0x4900000`) + `0x89300000` (`0xA80000`)** | Assign both `HLOS -> MSS_MSA` via `MP_ASSIGN` |
| **IPCC MPROC** | `0x00408000` | **`0x00406000`** (`SPI 0xE5`) | Offset `-0x2000` |
| **APPS RSC** | SM8550 RSC | **`0x16500000`** (`drv@2 @ 0x16520000`, `tcs=0xD00/0x2A0`) | Proxy vote for `cx`/`mx` during MPSS boot |
| **IPA MMIO / GSI** | `0x01E00000` | **`0x03E00000`** (`GSI @ 0x03E04000`, `cfg=0x140000`, `hw-ver=0x18`) | `ipa-irq SPI 0x28F`, `gsi-irq SPI 0x1B0` |
| **IPA IMEM / Q6 SMEM** | `0x146A8000` / `0xB000` | **`0x14683000` (`0x2000`) / `0xD800`** | Identity-mapped in `ipa_smmu_ap` |
| **RMTFS Shared Mem** | `0x9C900000` (`0x280000`) | **`0x400000`** (`qcom,rmtfs_sharedmem@0`) | RAM shadow only — never write back to flash EFS |

## 2. Firmware Partition Split on Xiaomi 15 (`dada`)

Verified from `dada_images_OS4.0.4.0.XOCCNXM` fastboot package:
- **`NON-HLOS.bin` (`modem_a`/`modem_b`, 4 KiB-sector FAT16)**: contains `/image/ipa_fws.mdt`, `/image/fw_ipa_gsi_5.5_p.elf`, `adsp.mdt`, `cdsp.mdt`, and WCN7860 Wi-Fi firmware.
- **`MODEM-FW.bin` (`modem_fw_a`/`modem_fw_b`)**: separate partition carrying MPSS `modem.mdt`, `modem_dtb.mdt`, and carrier MBN configs.
- **EFS/NV (`modemst1`/`modemst2`/`fsc`/`fsg`)**: read into RAM shadow for RMTFS (`0x400000`); never written back to UFS flash.

## 3. Verified Bring-Up Status on Xiaomi 15 Hardware

1. **Control Plane + Dual-SIM Recognition (VERIFIED)**:
   - Parameterized SM8750 addresses via `DadaBasebandMap.h` (`LOW_META_BASE=0xD0000000`, `RMTFS=0xD0400000`, dual DSM assign, `V57AP` `IODeviceTree:/baseband` + lowercase `"mav25"`).
   - Dual-partition UFS mount (`modemfirmware_a/b` + `modem_a/b` via `fat_mount_prefix`) with strictly RAM-shadowed RMTFS (`modemst1/2/fsc/fsg` read-only on flash).
   - Both physical SIM slots (`Unicom_cn` + `ChinaTelecom_USIM_cn`) reach `USIM READY` and register LTE (`CS+PS` via VoPS domain promotion), displaying live dual-SIM signal bars and receiving SMS / voice calls.
2. **Smart Transmit License Bridge (VERIFIED >635s uptime, `mpss_crash=none`)**:
   - `drivers/DadaBaseband/DadaQtee.cpp` + `DadaQteels.cpp`: implements QTEE `ShmBridge` + `SMCInvoke` + QSEE listeners (`RPMB 0x2000` via `ShengUfs`, read-only `persist` ext4 `FS 0x0a`, `TIME 0x0b`) + `CPFM (UID 119)` + QRTR `qteels_v01` (`0x423 / 1059`).
   - Worker starts after MPSS GLINK comes up (avoiding `PAS_INIT_IMAGE` `EBUSY` SMC race), eliminating the 217-second `rtsar_framework.c:3546` assertion.
3. **IPA v5.5 Data Plane & Native `launchd` `qcom-cellular` (VERIFIED)**:
   - `patches/xnu/dada-xpc-launchd-mount.patch` overlays `/private/var/ngpu/xpc` onto `/System/Library/xpc` so PID 1 `launchd` starts `org.unixnu.qcom.cellular` in the root system bootstrap namespace.
   - `qcom-cellular` stages `Mav25-2.10.04.Release.bbfw` into `/private/preboot/` and publishes `pdp_ip0` IPv4 + carrier DNS into `SCDynamicStore` (`primary=1 dns_match=1`), verified with Safari & App Store over cellular (`3408+` RX / `2911+` TX packets, `0` errors).

## 4. Host Verification

```sh
clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  drivers/DadaBaseband/test_dada_baseband_map.c -o /tmp/test_dada_bb && /tmp/test_dada_bb
clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -Idrivers/DadaBaseband drivers/DadaBaseband/test_dada_qteels.c -o /tmp/test_dada_qteels && /tmp/test_dada_qteels
```
