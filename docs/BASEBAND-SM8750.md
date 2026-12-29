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

## 3. Bring-Up Phases

1. **Phase 1 (Control Plane + Dual-SIM Recognition)**:
   - Parameterize SM8750 addresses in `QcomSdx70Mpss.cpp` using `DadaBasebandMap.h`.
   - Wire `qcom_sdx70_fw_ops` + `qcom_sdx70_rmtfs_ops` + `qcom_sdx70_tftp_ops` onto `ShengUfs` (`modem_a`/`modem_b` + RAM-shadowed `modemst1/2/fsc/fsg`).
   - Boot `PAS 0x26` (`modem_dtb.mdt`) + `PAS 4` (`modem.mdt`) -> bring up GLINK `IPCRTR` -> QRTR -> ServReg + RMTFS + TFTP -> publish `V57AP` `Mav25` CommCenter bridge (`pdp_ip0..3` + DSDS SIM1/SIM2).
2. **Phase 2 (IPA v5.5 Data Plane)**:
   - Boot `PAS 0x0F` (`ipa_fws.mdt`), map `SID 0x4A0` on `apps_smmu@15000000`, complete QMI `0x31` handshake, and start `QcomCellularAgent` (`SCDynamicStore` routing for `pdp_ip0`).

## 3. Host Verification

```sh
clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  drivers/DadaBaseband/test_dada_baseband_map.c -o /tmp/test_dada_bb && /tmp/test_dada_bb
```
