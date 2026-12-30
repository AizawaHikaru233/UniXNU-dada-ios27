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
| SoC | 高通 SM8750（`feeds.toml` 固定至 [`AizawaHikaru233/UniXNU-sm8750-common`](https://github.com/AizawaHikaru233/UniXNU-sm8750-common) `da9bf12b`） |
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
| CPU 与调频 | `ArmCpu`、`package/DadaCpuFreq.cpp`、`package/QcomRpmh.c`、`soc/sm8750/dts/sm8750.dtsi` | 4 KiB `arm64e`，SM8750 Oryon 6E（3.53 GHz）+ 2P（4.32 GHz）拓扑与 12 MiB L2，25 ms 动态负载调频 + 触控提频 + DDR/LLCC 满带宽 RPMh BCM 投票（`dadacpu=2 dadacpumax=4400`） |
| 显示 | `package/DadaDpu12Backend.cpp`、`package/LegacyDisplayProbe.cpp`、`package/DadaDpuSurvey.cpp` | SM8750 DPU 12.0 扫描输出（`dpu=2 dpu-scanout=2 vsync=120 ca-triple-buffer=1`），MDSS SPI 83 硬件 VBlank（`TEAR_RD_PTR`）中断、TE 对齐流水线提交、按表面 GPU fence 同步与 MIPI DSI0 DCS 背光/锁屏控制（`0x51`/`0x28`/`0x29`） |
| GPU 与 Metal | `drivers/TurnipAdreno830`、`drivers/Adreno830`、`package/PaganiGpuBoard.cpp`、`scripts/build-dada-turnip830.py`、`scripts/build-dada-a830-metal.py` | Adreno 830（`0x44050001`），GMU DCVS（`pagani-gpu-dcvs=1 pagani-gpu-dcvs-min=525`）按帧负载调频、IRQ 显示唤醒、按表面非阻塞 fence 查询，TurnipMetal / `NativeAdrenoMetal.bundle`（`gpu.addon` + `owner-trust.bundle`） |
| 触控与按键 | `package/DadaSynapticsTouch.cpp`、`drivers/ShengHidInput`、`package/DadaButtonProbe.cpp`、`package/DadaHidButtons.cpp` | Synaptics S3910P TouchComm SPI 触控（`1200x2670`）含 CPU 触控提频、PMIC 按键（`hold`、`voldown`、`volup`），接入 V57AP `IOHIDFamily` |
| USB 与远控 | `package/DadaUsbDwc3.cpp`、`package/DadaUsbProbe.cpp`、`scripts/build-dada-usb-27.py`、`tools/dadaremote/` | SM8750 DWC3 USB 从模式（`AppleUSBXDCI` + `usbmuxd`）含热插拔自恢复看门狗（`usb-hotplug=1`），以及 `dada-remoted`（`K90M` v1 实时扫描输出投屏、HID 触控、root 终端、文件传输、一键进 fastboot） |
| Wi-Fi | `drivers/DadaWifi` | WCN7860（`17cb:110e`）PCIe0 + SMMU + MHI/QMI/WMI，BSD `en0`（`IO80211Interface`，默认 MTU `1460` / 支持 `SIOCSIFMTU`），内核态 WPA/WPA2-Personal 握手与 IPv4 DHCP（`sm8750-wifi=8`） |
| 电池、充电与温控 | `package/DadaBatteryThermal.cpp`、`drivers/DadaBaseband/DadaAdspCharger.cpp` | TI BQ27Z561 电量计（I2C `0x55`，GPIO 52/53）+ USB VBUS 外接电源状态发布 `AppleSmartBattery` + 高通 TSENS0..3 v2 温度监控，以及实验性 ADSP（`adsp_dtb` PAS 36 + `adsp` PAS 1）+ 小米 MCA（`0x800a`）Buck/PD/PPS/QC 充电驱动（开发中，`dada-baseband=1`） |
| KeyStore 与 Apple 服务 | `package/KeyStoreProbe.cpp`、`patches/xnu/dada-apple-auth-inject.patch`、`patches/xnu/dada-staged-apps-union.patch`、`patches/xnu/sheng-appsync-user-trust.patch` | `AppleKeyStoreState`（`aks-data-identity=2`）、`AppleAuthStore` 48 守护进程注入（`unixnu-anisetted` + `unixnu-sapd`）、`/Applications` 联合挂载（`staged-apps=1`）与用户 `.app` 自签名信任（`appsync=1`） |
| 蜂窝基带（开发中） | `drivers/DadaBaseband/`、`scripts/build-dada-baseband-27.py`、`docs/BASEBAND-SM8750.md` | SM8750 X80 MPSS + IPA v5.5 / GSI 3.0 硬件映射、双分区 UFS（`modemfirmware_a/b` + `modem_a/b`）与纯内存影子 RMTFS 适配器，对接 `QcomSdx70Baseband`（`Mav25` / 双卡 DSDS，`dada-baseband=1` 可选开启） |
| 蓝牙 / 音频 | 尚未实现 | 仅存在 `package/BluetoothFirmware.{c,h}` 固件辅助代码；音频尚未适配 |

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
  feeds.toml                     # 固定提交的 SM8750 SoC 源（`AizawaHikaru233/UniXNU-sm8750-common`）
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
    DadaBaseband/                # SM8750 X80 MPSS/IPA/RMTFS/QTEE 与 ADSP MCA 充电驱动
    DadaWifi/                    # WCN7860 Wi-Fi 驱动
    ShengHidInput/               # HID 输入驱动适配
    ShengUfs/                    # SM8750 UFS 驱动适配
    TurnipAdreno830/             # TurnipMetal + Sm8750Gpu Adreno 830 内核集成
  package/                       # 板级包（DPU 12、触控、按键、USB、电池/温控、启动探针）
  patches/xnu/                   # 按顺序应用的板级 XNU 补丁序列（`series`）
  scripts/                       # 归档构建脚本、根卷/Data 种子脚本、ABI JSON 锁定文件
  tools/dada-mtlprobe/           # Metal 用户态探测工具
```

## 环境依赖

- 运行 **Xcode 26** 的 macOS 主机（需要 iPhoneOS SDK 构建 `arm64e` iOS 27.0.1 内核）。
- 宿主机工具：`cmake`、`ninja`、`llvm`（含 `llvm-objcopy`）、`unifdef` 与 Python 3。
- Phase 2 根卷/Data 种子生成需要：`blacktop/tap/ipsw`（`brew install blacktop/tap/ipsw`）。
- 构建 `NativeAdrenoMetal.bundle`（`gpu.addon`）需要：`ninja`、`bison`、`llvm`（可选 `llvm@17`）、Rust `nightly` + `rust-src`，以及 [chashaochang/NativeMetal-Adreno830](https://github.com/chashaochang/NativeMetal-Adreno830)。
- 使用 `--recurse-submodules` 克隆的 [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) 主仓库。
- 设备 UEFI 仓库（`uefi-dada`，需包含 `board.toml` `[firmware]` 指定的 `Platforms/Xiaomi/dadaPkg/dada.dsc`）。
- 从自有设备提取的高通 Adreno 830 原厂固件（`vendor_a/firmware_mnt`），匹配 [`proprietary-files.txt`](proprietary-files.txt) 中的 SHA-256 哈希，放入 `.cache/firmware/`（或通过 `UNIXNU_FIRMWARE_DIR` 指定路径）。

## 本地构建

`feeds.toml` 已固定共享 SoC 仓库 [`AizawaHikaru233/UniXNU-sm8750-common`](https://github.com/AizawaHikaru233/UniXNU-sm8750-common)。如需测试本地 SoC 改动，可将 `local.toml.example` 复制为被 `.gitignore` 忽略的 `local.toml` 进行覆盖（详见[设备仓库 — 本地开发](https://unixnu.com/zh/porting/device-repository#local-development)）：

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
- `.github/workflows/porting-record.yml`（`push`、`pull_request`）：调用上游 `UniXNU/UniXNU` 工作流校验 `porting.toml`。

## 上游收录状态与后续事项

本仓库已公开、已添加 `unixnu` GitHub topic、已移除仓库内的私有厂商固件（改为在 `proprietary-files.txt` 登记并从 `.cache/firmware/` 或 `UNIXNU_FIRMWARE_DIR` 读取）、`feeds.toml` 已固定共享仓库 [`AizawaHikaru233/UniXNU-sm8750-common`](https://github.com/AizawaHikaru233/UniXNU-sm8750-common)，并已包含通过校验的 `porting.toml` 与 `.github/workflows/porting-record.yml`。

后续可选/待完善项：

1. 在确定 `uefi-dada` 仓库地址与固件提取流程后，补齐上游模板的 `scripts/package.sh` 与 `.github/workflows/package.yml`（当前构建使用 `build-ios27-kernel.yml` 与 `build-a830-metal.yml`）。
2. 在 `porting.toml` 中补充绑定 40 位 commit 的公开构建/真机验证日志，将相应领域升级为 `host-verified` / `device-verified`。
3. 确认上游 [`sync-devices.yml`](https://github.com/UniXNU/UniXNU/actions/workflows/sync-devices.yml)（每天 `00:00` 与 `12:00 UTC` 自动扫描）完成收录。

## 参考文档

- [UniXNU 文档](https://unixnu.com/zh/)
- [设备移植指南](https://unixnu.com/zh/porting/)
- [设备仓库说明](https://unixnu.com/zh/porting/device-repository)
- [设备移植记录](https://unixnu.com/zh/porting/records)
- [构建与启动](https://unixnu.com/zh/building)
- [双系统分区指南](https://unixnu.com/zh/porting/dual-system-partition)
- [调试指南](https://unixnu.com/zh/guide/debugging)
- [组件目录](https://unixnu.com/zh/reference/components)
