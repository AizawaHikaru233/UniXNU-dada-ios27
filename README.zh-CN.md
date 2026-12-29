<p align="center">
  <a href="README.md">English</a> | 简体中文
</p>

# UniXNU dada-ios27

小米 15（`dada`，高通 SM8750）的 [UniXNU](https://github.com/UniXNU/UniXNU) 板级仓库，目标系统为基于 **iOS 27.0.1（`24A446`，`V57AP` / `iPhone18,3`）** 的 `arm64e` 4 KiB 页表启动适配。

> **上游声明：** UniXNU 不分发受版权保护的 Apple IPSW、kernelcache、磁盘镜像、trust cache、Data 种子或厂商私有固件。请勿分发或销售包含私有镜像的预编译包。详见 [CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md) 与 [Private blobs](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md#private-blobs)。
>
> **厂商私有固件说明：** 本仓库不携带高通 Adreno 830 原厂固件（`gen80000_*.{bin,fw,mbn}`）。请从本机 `vendor_a/firmware_mnt` 提取并对照 `proprietary-files.txt` 中的 SHA-256 哈希放置到 `.cache/firmware/` 目录（或通过 `UNIXNU_FIRMWARE_DIR` 指定路径）。

## 目标配置摘要

| 项目 | 取值 |
| --- | --- |
| 板级名称（`board.name`） | `dada-ios27` |
| 设备 | 小米 15（`dada`） |
| SoC | 高通 SM8750（`soc/sm8750`，本地源覆盖） |
| OS 配置 | `ios-27.0.1-24A446-v57ap`（Darwin `25.5.0`，XNU `12377.121.6`，`arm64e`） |
| 源 IPSW | `iPhone18,3_27.0.1_24A446_Restore.ipsw`（`v57ap`，`chip_id = 33104`，`board_id = 8`） |
| 页表大小 | 4 KiB（`CONFIG_XNU_ARM64_16K_PAGES=n`，`CONFIG_XNU_NATIVE_CS_HASH_CACHE=y`） |
| Defconfig | `configs/dada_ios27_defconfig` |
| 板级包（Kit） | `package/`（构建树中挂载为 `kits/dada-ios27`） |
| Payload 卷标 | `DADA27ESP`（224 MiB，`loader = "firmware"`） |
| Userdata | 128 GiB 双系统 `unixnu` GPT 分区（`lba_bytes = 4096`） |

## 子系统状态（iOS 27.0.1 / 24A446）

下表反映本仓库当前源码与提交记录。结构化子系统记录见 [`porting.toml`](porting.toml)（目前标为 `implemented` / `planned`，待补充固定提交的公开构建/真机日志后升级）。

| 功能 | 仓库内实现 | 说明 |
| --- | --- | --- |
| 存储与根卷 | `drivers/ShengUfs`、`package/SourceStorage.cpp`、`scripts/prepare-fuxi-root-policies.py`、`scripts/prepare-fuxi-data-seed.py` | SM8750 UFS LUN 0（`unixnu` GPT 分区）、`SHNGROOT` v2 校验根卷（`OS.vroot` / `SystemOS.vroot`）、持久化 APFS Data 卷（默认 96 GiB） |
| CPU 与调频 | `ArmCpu`、`package/DadaCpuFreq.cpp`、`package/QcomRpmh.c` | 4 KiB `arm64e`，启动参数 `dadacpu=2 dadacpumax=2800` |
| 显示 | `package/DadaDpu12Backend.cpp`、`package/LegacyDisplayProbe.cpp`、`package/DadaDpuSurvey.cpp` | SM8750 DPU 12.0 扫描输出（`dpu=2 dpu-scanout=2 vsync=120 ca-triple-buffer=1`）、MIPI DSI0 DCS 背光/锁屏控制（`0x51`/`0x28`/`0x29`）与按需命令模式同步 |
| GPU 与 Metal | `drivers/TurnipAdreno830`、`drivers/Adreno830`、`package/PaganiGpuBoard.cpp`、`scripts/build-dada-turnip830.py`、`scripts/build-dada-a830-metal.py` | Adreno 830（`0x44050001`），GMU DCVS 最高 734 MHz，TurnipMetal / `NativeAdrenoMetal.bundle`（`gpu.addon` + `owner-trust.bundle`） |
| 触控与按键 | `package/DadaSynapticsTouch.cpp`、`drivers/ShengHidInput`、`package/DadaButtonProbe.cpp`、`package/DadaHidButtons.cpp` | Synaptics S3910P TouchComm SPI 触控（`1200x2670`）、PMIC 按键（`hold`、`voldown`、`volup`），接入 V57AP `IOHIDFamily` |
| USB | `package/DadaUsbDwc3.cpp`、`package/DadaUsbProbe.cpp`、`scripts/build-dada-usb-27.py` | SM8750 DWC3 USB 从模式（`AppleUSBXDCI` + `AppleUSBDeviceMux` / `usbmuxd`） |
| Wi-Fi | `drivers/DadaWifi` | WCN7860（`17cb:110e`）PCIe0 + SMMU + MHI/QMI/WMI，BSD `en0`（`IO80211Interface`），内核态 WPA/WPA2-Personal 握手与 IPv4 DHCP（`sm8750-wifi=8`） |
| 电池与温控 | `package/DadaBatteryThermal.cpp` | TI BQ27Z561 电量计（I2C `0x55`，GPIO 52/53）发布 `AppleSmartBattery` + 高通 TSENS0..3 v2 温度监控 |
| KeyStore 与 Apple 服务 | `package/KeyStoreProbe.cpp`、`patches/xnu/dada-apple-auth-inject.patch`、`patches/xnu/dada-staged-apps-union.patch` | `AppleKeyStoreState`（`aks-data-identity=2`）、`AppleAuthStore` 48 守护进程注入（`unixnu-anisetted`）、`/Applications` 联合挂载（`staged-apps=1`） |
| 蓝牙 / 音频 / 基带 | 尚未实现 | 仅存在 `package/BluetoothFirmware.{c,h}` 固件辅助代码；音频与蜂窝基带尚未适配 |

## 选用的组件

在 `board.toml` `[components] include` 中声明（均已存在于 `UniXNU/components.toml`）：

- `ArmDTPlatform`
- `ArmCpu`
- `SoftwareAES`（通过 `scripts/build-dada-legacy-display-27.py` 内嵌）
- `XnuPrelink`
- `DarwinBoot`
- `ShengUfs`
- `VerifiedRoot`
- `RamBlock`（传递依赖 `VirtioMmioBlock`）
- `GopFramebuffer`
- `AppleKeyStoreState`
- `AdrenoPM4`

## 仓库结构

```text
UniXNU-dada-ios27/
  .github/workflows/
    build-ios27-kernel.yml       # macOS Xcode 26 内核与 Phase 2 镜像工作流
    build-a830-metal.yml         # NativeAdrenoMetal.bundle / gpu.addon / owner-trust 工作流
    porting-record.yml           # 上游 porting.toml 校验 CI 工作流
  AGENTS.md                      # 与上游文档对齐的协作/Agent 指南
  LICENSE                        # BSD-2-Clause-Patent 许可证
  board.toml                     # Format 2 板级配置
  porting.toml                   # 覆盖 13 个领域的结构化移植记录
  proprietary-files.txt          # 原厂固件清单与 SHA-256 哈希
  feeds.toml                     # SM8750 SoC 本地源配置
  local.toml.example             # 本机路径覆盖模板（local.toml 被忽略）
  unixnu.lock                    # `unixnu fetch` 生成的上游提交锁定文件
  configs/
    dada_ios27_defconfig         # 4 KiB arm64e 内核 defconfig
  dts/
    dada.dts                     # 板级设备树源码
  soc/sm8750/                    # 内嵌 SM8750 SoC 配置（soc.toml、configs、dts、patches）
  os-profiles/
    ios-27.0.1-24A446-v57ap/     # 内嵌 iOS 27.0.1 V57AP OS 配置
  drivers/
    Adreno830/                   # Adreno 830 内核驱动源码
    AdrenoMetal/                 # 旧版占位/集成目录
    DadaWifi/                    # WCN7860 Wi-Fi 驱动
    ShengHidInput/               # HID 输入驱动适配
    ShengUfs/                    # SM8750 UFS 驱动适配
    TurnipAdreno830/             # TurnipMetal + Sm8750Gpu Adreno 830 内核集成
  package/                       # 板级包（DPU 12、触控、按键、USB、电池/温控、启动探针）
  patches/xnu/                   # 按顺序应用的板级 XNU 补丁序列（`series`）
  scripts/                       # 归档构建脚本、根卷/Data 种子脚本、ABI JSON 锁定文件
  tools/dada-mtlprobe/           # Metal 用户态探测工具
  firmware/dada-gpu/             # 注意：私有 GPU 固件（需移出仓库并放入 .cache/firmware）
```

## 环境依赖

- 运行 **Xcode 26** 的 macOS 主机（需要 iPhoneOS SDK 构建 `arm64e` iOS 27.0.1 内核）。
- 宿主机工具：`cmake`、`ninja`、`llvm`（含 `llvm-objcopy`）、`unifdef` 与 Python 3。
- Phase 2 根卷/Data 种子生成需要：`blacktop/tap/ipsw`（`brew install blacktop/tap/ipsw`）。
- 构建 `NativeAdrenoMetal.bundle`（`gpu.addon`）需要：`ninja`、`bison`、`llvm`（可选 `llvm@17`）、Rust `nightly` + `rust-src`，以及 [chashaochang/NativeMetal-Adreno830](https://github.com/chashaochang/NativeMetal-Adreno830)。
- 使用 `--recurse-submodules` 克隆的 [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) 主仓库。
- 设备 UEFI 仓库（`uefi-dada`，需包含 `board.toml` `[firmware]` 指定的 `Platforms/Xiaomi/dadaPkg/dada.dsc`）。

## 本地构建

将本机路径覆盖写入被 `.gitignore` 忽略的 `local.toml`（详见[设备仓库 — 本地开发](https://unixnu.com/zh/porting/device-repository#local-development)）：

```toml
# UniXNU-dada-ios27/local.toml
[[source]]
name = "sm8750"
kind = "soc"
local = "/absolute/path/to/UniXNU-dada-ios27/soc/sm8750"
```

在 `UniXNU` 主仓库目录下执行（假设本仓库位于 `../UniXNU-dada-ios27`）：

```sh
DEVICE_DIR=../UniXNU-dada-ios27
DEFCONFIG=dada_ios27_defconfig

./unixnu defconfig "$DEFCONFIG" -D "$DEVICE_DIR"
./unixnu fetch -D "$DEVICE_DIR"
./unixnu status --json -D "$DEVICE_DIR"
./unixnu ipsw fetch -D "$DEVICE_DIR"
./unixnu build kernel -D "$DEVICE_DIR" -j "$(sysctl -n hw.ncpu)"
```

构建 payload 与启动镜像（需要 `uefi-dada` 源码与编译后的 DTB）：

```sh
./unixnu build payload -D "$DEVICE_DIR"
./unixnu bootimg -D "$DEVICE_DIR" --uefi ../uefi-dada --dtb <board>.dtb
```

### Phase 2 镜像（校验根卷与持久化 Data）

在本仓库根目录执行（与 `.github/workflows/build-ios27-kernel.yml` 一致）：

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

### Adreno 830 Metal 驱动包（`gpu.addon`）

```sh
python3 scripts/build-dada-a830-metal.py \
  --unixnu ../UniXNU \
  --a830-patches ../NativeMetal-Adreno830 \
  --trustcache ../UniXNU/out/a830-metal/trustcache.bin \
  --work work-a830-metal \
  --out out-a830-metal \
  -j "$(sysctl -n hw.ncpu)"
```

## GitHub Actions 工作流

- `.github/workflows/build-ios27-kernel.yml`（`workflow_dispatch`，`macos-26`）：构建 `arm64e` iOS 27.0.1 内核，并可选生成校验 `.vroot` 表、持久化 APFS Data 种子（默认 `96` GiB）、TrustCache 包与 `userdata-root-sparse.img`。
- `.github/workflows/build-a830-metal.yml`（`workflow_dispatch`，`macos-26`）：构建 `NativeAdrenoMetal.bundle`、`gpu.addon` 与 `owner-trust.bundle`。

## 与上游提交规范的待补齐项

在提交至上游 [UniXNU 设备目录](https://unixnu.com/zh/porting/records#publishing-and-reuse) 前，仍需完成以下涉及核心文件或远端仓库的步骤：

1. 将 `firmware/dada-gpu/` 下的私有固件从仓库与 Git 历史中移除，存至 `.cache/firmware`，并同步修改 `scripts/data/dada-gpu-firmware.json` 及固件加载脚本（哈希已登记在 `proprietary-files.txt`）。
2. 在确定 `uefi-dada` 仓库地址与固件提取流程后，补齐 `scripts/package.sh` 与 `.github/workflows/package.yml`。
3. 将 `feeds.toml` 中的 `local = "soc/sm8750"` 替换为固定提交的共享 SoC 仓库（`UniXNU-<soc>-common`），并确认 `unixnu.lock` 完整。
4. 在 `porting.toml` 中补充绑定 40 位 commit 的公开构建/真机验证日志，将相应领域升级为 `host-verified` / `device-verified`。
5. 提交推送后，为 GitHub 仓库添加 `unixnu` topic（`gh repo edit <OWNER>/<REPO> --add-topic unixnu`）。

## 参考文档

- [UniXNU 文档](https://unixnu.com/zh/)
- [设备移植指南](https://unixnu.com/zh/porting/)
- [设备仓库说明](https://unixnu.com/zh/porting/device-repository)
- [设备移植记录](https://unixnu.com/zh/porting/records)
- [构建与启动](https://unixnu.com/zh/building)
- [双系统分区指南](https://unixnu.com/zh/porting/dual-system-partition)
- [调试指南](https://unixnu.com/zh/guide/debugging)
- [组件目录](https://unixnu.com/zh/reference/components)
