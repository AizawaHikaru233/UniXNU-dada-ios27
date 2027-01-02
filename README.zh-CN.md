<p align="center">
  <a href="README.md">English</a> | 简体中文
</p>

# UniXNU dada-ios27

小米 15（`dada`，高通 SM8750）的 [UniXNU](https://github.com/UniXNU/UniXNU) 板级仓库。目标系统为 iOS 27.0.1（`24A446`，`V57AP` / `iPhone18,3` 来源），运行于 `arm64e` 4 KiB 内核页配置。

> **私有二进制声明：** UniXNU 不分发 Apple IPSW、kernelcache、磁盘镜像、trust cache、Data 种子或厂商私有固件。请勿分发或销售包含私有镜像的预编译包。详见 [CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md) 与 [Private blobs](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md#private-blobs)。
>
> **厂商固件说明：** 本仓库不保存高通 Adreno 830 原厂固件（`gen80000_*.{bin,fw,mbn}`）。请从设备的 `vendor_a/firmware_mnt` 提取，对照 [`proprietary-files.txt`](proprietary-files.txt) 校验 SHA-256 后放入 `.cache/firmware/`，或设置 `UNIXNU_FIRMWARE_DIR`。

## 目标配置

| 项目 | 取值 |
| --- | --- |
| 板级名称（`board.name`） | `dada-ios27` |
| 设备 | 小米 15（`dada`） |
| SoC | 高通 SM8750（`feeds.toml` 固定 [`AizawaHikaru233/UniXNU-sm8750-common`](https://github.com/AizawaHikaru233/UniXNU-sm8750-common) 于 `da9bf12b`） |
| OS 配置 | `ios-27.0.1-24A446-v57ap`（Darwin `25.5.0`，XNU `12377.121.6`，`arm64e`） |
| 源 IPSW | `iPhone18,3_27.0.1_24A446_Restore.ipsw`（`v57ap`，`chip_id = 33104`，`board_id = 8`） |
| CPU 页表 | 4 KiB（`CONFIG_XNU_ARM64_16K_PAGES=n`，`CONFIG_XNU_NATIVE_CS_HASH_CACHE=y`），并包含 16 KiB 用户态 VM 补丁 |
| Defconfig | [`configs/dada_ios27_defconfig`](configs/dada_ios27_defconfig) |
| 板级包 | [`package/`](package/)，构建树中挂载为 `kits/dada-ios27` |
| Payload 卷 | `DADA27ESP`，224 MiB，`loader = "firmware"` |
| Userdata | 专用 128 GiB 双系统 `unixnu` GPT 分区，逻辑块大小 4096 字节 |

## 当前状态

下表描述当前源码树的行为。结构化记录、限制与证据以 [`porting.toml`](porting.toml) 为准。在补充绑定公开提交的构建或真机日志前，各领域保持 `implemented` 状态。

| 领域 | 当前实现 |
| --- | --- |
| 存储与根卷 | `drivers/ShengUfs`、`package/SourceStorage.cpp` 与 `scripts/prepare-fuxi-*.py`：SM8750 UFS LUN 0、`SHNGROOT` v2 校验根卷（`OS.vroot` 与 `SystemOS.vroot`）、持久化 APFS Data 种子（默认 96 GiB）以及持久化 oops 日志。 |
| CPU、内存与调度 | `package/DadaCpuFreq.cpp`、`package/QcomRpmh.c` 与 XNU 补丁序列：Oryon 6E+2P 拓扑、15 ms 动态负载调频、160 ms Race-to-Idle 启动脉冲、触控提频、动态 DDR/LLCC BCM 投票、Prime-first 调度、PSCI C4 保持、16 位 ASID、ARM PFZ、64 KiB mTHP（`dada-vm-mthp64k=3`）、ARMv8.4 Range TLBI、16 KiB 用户态 VM 支持以及 13.83 GiB 可用托管内存。 |
| 显示 | `package/DadaDpu12Backend.cpp`、`package/LegacyDisplayProbe.cpp` 与 `package/DadaDpuSurvey.cpp`：SM8750 DPU 12.0 扫描输出（`dpu=2 dpu-scanout=2`）、MDSS SPI 83 硬件 VBlank 中断（`TEAR_RD_PTR`）、TE 对齐流水线提交、按表面 GPU fence 同步，以及 MIPI DSI0 DCS 背光和面板电源控制（`0x51`、`0x28`、`0x29`）。 |
| GPU 与 Metal | `drivers/Adreno830`、`drivers/TurnipAdreno830`、`package/PaganiGpuBoard.cpp` 与构建脚本：Adreno 830（`0x44050001`）、GMU DCVS 与温控、3 GiB VRAM、LLCC GPU 切片、64 KiB 连续 GPU SMMU PTE、sandbox 授权、TurnipMetal 以及 `NativeAdrenoMetal.bundle`（`gpu.addon` 与 `owner-trust.bundle`）。Mesa ir3 归档补丁位于 `patches/turnip-metal/`。 |
| 视频 | `drivers/DadaVideo` 与 `scripts/build-dada-video-27.py`：SM8750 Iris VPU 3.5 `Sm8750Video` 与 `AppleVideoToolboxParavirtualizationDriver` / `UserClient` 已移植到 iOS 27 `24A446` IOSurface ABI。非零 `sm8750-video` 启动参数用于启动驱动，`sm8750-video-vt=1` 用于发布 VideoToolbox 服务。 |
| 相机 | `package/DadaCamera.c`、`package/DadaCameraH16Backend.cpp` 与 `package/h16/`：OmniVision OVX9100 后置广角相机接入 `AppleH16CamIn`，包含 BGGR ISP、AK7316 对焦驱动与 RAW10 DMA 流（启动验证阶段为 2560x1920、30 fps）。其他相机传感器尚未实现。 |
| 输入 | `package/DadaSynapticsTouch.cpp`、`drivers/ShengHidInput`、`package/DadaButtonProbe.cpp` 与 `package/DadaHidButtons.cpp`：Synaptics S3910P TouchComm 触控，支持 CPU 提频和自适应空闲轮询退避（活跃时 `4 ms`，空闲 1 秒后 `12 ms`，空闲 10 秒后 `25 ms`），PMIC 按键接入 V57AP `IOHIDFamily`。 |
| USB 与远控 | `package/DadaUsbDwc3.cpp`、`package/DadaUsbProbe.cpp` 与 `tools/dadaremote/`：DWC3 从模式（`AppleUSBXDCI` 与 `usbmuxd`），可选 `usb-hotplug=1` 热插拔看门狗；`dada-remoted` 通过 USB 提供实时扫描输出镜像、HID 输入、root 终端、CRC32 文件传输和一键进入 fastboot。 |
| Wi-Fi 与蓝牙 | `drivers/DadaWifi`：WCN7860（`17cb:110e`）PCIe0，含 SMMU 与 MHI/QMI/WMI、BSD `en0`（`IO80211Interface`）、默认 MTU 1460 与 `SIOCSIFMTU`、WPA/WPA2-Personal 关联和 IPv4 DHCP（`sm8750-wifi=8`）。蓝牙仅保留 `package/BluetoothFirmware.{c,h}` 辅助代码，尚未适配。 |
| 蜂窝基带 | `drivers/DadaBaseband`、`scripts/build-dada-baseband-27.py` 与 [`docs/BASEBAND-SM8750.md`](docs/BASEBAND-SM8750.md)：SM8750 X80 MPSS 与 IPA v5.5/GSI 3.0、Mav25 双卡、双分区 UFS 与纯内存 RMTFS、QTEE/SMCInvoke/RPMB `qteels_v01` Smart Transmit 桥，以及 launchd `qcom-cellular` 与 PDP IPv4。通过内核启动参数 `dada-baseband=1` 启用。 |
| 电源、充电与温控 | `package/DadaBatteryThermal.cpp` 与 `drivers/DadaBaseband/DadaAdspCharger.cpp`：TI BQ27Z561 电量计、通过 `AppleSmartBattery` 发布 USB VBUS 与电池状态、TSENS0..3 v2 温度监控，以及 ADSP 充电路径（PAS 36/1、GLINK、小米 MCA `0x800a`、SC8585 探测、PD/PPS/QC 协商、`ChargerData` 与 `BatteryData` 更新）。`dada_baseband_probe()` 会启动 ADSP 充电探测，`dada-baseband=1` 仅控制 MPSS 与 CommCenter 路径。睡眠恢复仍禁用（`sleep-disabled=1`）。 |
| 音频 | 当前工作树仍在开发中：`drivers/DadaAudio`、`scripts/build-dada-audio-27.py` 与 `NativeIOA2Audio` 使用 ADSP AudioReach GPR 和二级 MI2S 路径，DMA 缓冲区为 64 KiB 并由 SMMU 映射，驱动两颗 Cirrus Logic CS35L43 功放。硬件播放验证尚未完成。 |
| KeyStore 与 Apple 服务 | `package/KeyStoreProbe.cpp` 与 XNU 补丁：`AppleKeyStoreState`（`aks-data-identity=2`）、AppleAuthStore 48 守护进程注入（`unixnu-anisetted` 与 `unixnu-sapd`）、`/Applications` 联合挂载（`staged-apps=1`）、用户 `.app` 自签名信任（`appsync=1`），以及 WebKit WebGPU `kern.hv_vmm_present` 过滤补丁。 |

## 选用的组件

在 `board.toml` `[components] include` 中声明，并由 `UniXNU/components.toml` 解析：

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
- `NativeIOA2Audio`（当前工作树的音频集成）

## 仓库结构

```text
UniXNU-dada-ios27/
  AGENTS.md                         # 协作与 Agent 指南
  README.md, README.zh-CN.md        # 中英文仓库说明
  board.toml                        # Format 2 板级配置
  porting.toml                      # 结构化设备记录
  feeds.toml, unixnu.lock           # 源码版本锁定
  local.toml.example                # 本机覆盖配置模板
  proprietary-files.txt             # 固件清单与 SHA-256 哈希
  configs/dada_ios27_defconfig      # iOS 27.0.1 defconfig
  dts/dada.dts                      # 板级设备树
  docs/BASEBAND-SM8750.md           # SM8750 基带参考文档
  drivers/                          # Adreno830、TurnipAdreno830、DadaBaseband、DadaWifi、DadaVideo、DadaAudio、ShengUfs、ShengHidInput
  kits/ArmSmmu4K/                   # 仓库内置的 4 KiB SMMU 组件
  os-profiles/                      # iOS 27.0.1 V57AP 配置
  package/                          # 板级包与 package/h16 相机后端
  patches/xnu/, patches/turnip-metal/ # XNU 与 TurnipMetal 补丁归档
  scripts/                          # 归档构建、镜像脚本与 ABI 数据
  soc/sm8750/                       # 用于本机覆盖的 SM8750 配置
  tools/                            # dada-mtlprobe 与 dadaremote
  .github/workflows/                # 内核、Metal 包与移植记录工作流
```

## 环境依赖

- 运行 Xcode 26 的 macOS 主机，用于构建 `arm64e` iOS 27.0.1 内核。
- 宿主机工具：`cmake`、`ninja`、`llvm`（含 `llvm-objcopy`）、`unifdef` 与 Python 3。
- IPSW 提取与 Phase 2 镜像生成需要 `blacktop/tap/ipsw`（`brew install blacktop/tap/ipsw`）。
- 构建 `NativeAdrenoMetal.bundle` 需要 Rust `nightly` 与 `rust-src`、`ninja`、`bison`，以及 [chashaochang/NativeMetal-Adreno830](https://github.com/chashaochang/NativeMetal-Adreno830)。
- 使用 `--recurse-submodules` 克隆的 [UniXNU](https://github.com/UniXNU/UniXNU) 主仓库。
- 包含 `Platforms/Xiaomi/dadaPkg/dada.dsc` 的 `uefi-dada` 仓库。
- 从设备提取并按 [`proprietary-files.txt`](proprietary-files.txt) 校验的 Adreno 830 原厂固件，放置于 `.cache/firmware/` 或 `UNIXNU_FIRMWARE_DIR`。

## 本地构建

[`feeds.toml`](feeds.toml) 固定共享 SM8750 SoC 仓库。仓库内的 `soc/sm8750` 目录通过被忽略的 `local.toml` 生效；测试本机 SoC 改动时，从 [`local.toml.example`](local.toml.example) 创建配置。详见[本地开发](https://unixnu.com/zh/porting/device-repository#local-development)。

```toml
# UniXNU-dada-ios27/local.toml
[[source]]
name = "sm8750"
kind = "soc"
local = "/absolute/path/to/UniXNU-dada-ios27/soc/sm8750"
```

在 `UniXNU` 主仓库目录执行，假设本仓库位于 `../UniXNU-dada-ios27`：

```sh
DEVICE_DIR=../UniXNU-dada-ios27
DEFCONFIG=dada_ios27_defconfig

./unixnu defconfig "$DEFCONFIG" -D "$DEVICE_DIR"
./unixnu fetch -D "$DEVICE_DIR"
./unixnu status --json -D "$DEVICE_DIR"
./unixnu ipsw fetch -D "$DEVICE_DIR"
./unixnu build kernel -D "$DEVICE_DIR" -j "$(sysctl -n hw.ncpu)"
```

使用 `uefi-dada` 和编译后的 DTB 构建 payload 与启动镜像。完整流程见[构建与启动](https://unixnu.com/zh/building)：

```sh
./unixnu build payload -D "$DEVICE_DIR"
./unixnu bootimg -D "$DEVICE_DIR" --uefi ../uefi-dada --dtb <compiled-board.dtb>
```

### Phase 2 镜像

在本仓库根目录执行，与 `.github/workflows/build-ios27-kernel.yml` 一致：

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

### Adreno 830 Metal 驱动包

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

- `.github/workflows/build-ios27-kernel.yml`（`workflow_dispatch`，`macos-26`）：构建 `arm64e` 内核，并可选生成 `.vroot` 表、持久化 APFS Data 种子、TrustCache 包与 `userdata-root-sparse.img`。
- `.github/workflows/build-a830-metal.yml`（`workflow_dispatch`，`macos-26`）：构建 `NativeAdrenoMetal.bundle`、`gpu.addon` 与 `owner-trust.bundle`。
- `.github/workflows/porting-record.yml`（`push`、`pull_request`）：调用上游 `UniXNU/UniXNU` 的移植记录校验工作流。

## 设备记录与贡献

[`porting.toml`](porting.toml) 是权威设备记录。每次代码改动都要同步更新受影响领域的 findings 或 evidence。完成级别与发布规则见[设备移植记录](https://unixnu.com/zh/porting/records)。

仓库范围、私有二进制政策与提交信息前缀以上游 [CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md) 为准。新提交使用 `feat(<area>)`、`fix(<area>)`、`docs`、`build(<area>)` 或 `chore` 前缀。提交信息描述改动，文档描述当前行为。

保持 `README.md` 与 `README.zh-CN.md` 内容同步。文档站点源码与生成的设备页面由 [UniXNU](https://github.com/UniXNU/UniXNU) 主仓库维护，不在本设备仓库中。`docs/` 下的人工编写文档遵循[文档写作规则](https://unixnu.com/zh/contributing/documentation#writing-rules)。

## 待完成事项

1. 在确定 `uefi-dada` 仓库地址与固件提取流程后，补齐 `scripts/package.sh` 与 `.github/workflows/package.yml`。
2. 向 `porting.toml` 补充公开且绑定提交的构建与真机日志，再将领域升级为 `host-verified` 或 `device-verified`。
3. 在真机验证音频扬声器路径并发布结果。
4. 确认上游 `sync-devices.yml` 收录工作流已同步本仓库。

## 参考资料

- [UniXNU 文档](https://unixnu.com/zh/)
- [设备移植指南](https://unixnu.com/zh/porting/)
- [设备仓库说明](https://unixnu.com/zh/porting/device-repository)
- [设备移植记录](https://unixnu.com/zh/porting/records)
- [构建与启动](https://unixnu.com/zh/building)
- [双系统分区指南](https://unixnu.com/zh/porting/dual-system-partition)
- [组件目录](https://unixnu.com/zh/reference/components)
- [SM8750 基带参考文档](docs/BASEBAND-SM8750.md)
- [DadaRemote 工具](tools/dadaremote/README.md)

## 许可证

BSD-2-Clause-Patent，详见 [LICENSE](LICENSE)。macOS 27/iOS 27 配置参考了 [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) 的内核与 Data 种子方案。
