# DadaRemote (`dada-remoted`)

On-device `K90M` v1 remote-control daemon (`127.0.0.1:29090` over native USB `usbmux`) for Xiaomi 15 (`dada`) running iOS 27.

## Capabilities
- **Live Screen Mirror (`opScreenshot 0x0003`)**: reads the live displayed multi-layer scanout surface directly via kernel sysctl `hw.unixnu_fb_snapshot` (`NativeLegacyDisplay::copyBgraLocked` with `SnapshotPin` tear-free sync), downsampled 2x to `600x1335` BGRA + `zlib` compression.
- **HID Touch & Hardware Buttons (`opExec 0x0002`)**: in-process `IOHIDEventSystemClient` digitizer tap/swipe/drag/hold and Home/Power/Volume button injection.
- **Root Command Console (`opExec 0x0002`)**: runs `/bin/sh` when present, or built-in root utilities (`ls`, `cat`, `stat`, `mkdir`, `rm`, `id`, `uname`, `reboot`, `exec`) on stock iOS rootfs.
- **File Transfer (`opPush 0x0004` / `opPull 0x0005`)**: CRC32-verified root file push/pull over USB.
- **One-Click Reboot to Fastboot (`opReturnLoader 0x0007`)**: triggers `hw.unixnu_reboot_bootloader=1` (PMK8550 SDAM48 fastboot reboot).

## Build (iOS 27 `arm64e`, 4 KiB pages)

```sh
IOS_SDK=$(xcrun --sdk iphoneos --show-sdk-path)
xcrun clang++ -target arm64e-apple-ios26.0 -isysroot "$IOS_SDK" \
  -std=c++17 -O2 -fobjc-arc -Wall -Wextra \
  -framework Foundation -framework IOSurface -lz \
  -Wl,-segalign,0x1000 \
  tools/dadaremote/dada_remoted.mm -o dada-remoted
codesign --force --sign - --identifier org.unixnu.dada-remoted \
  --entitlements tools/dadaremote/entitlements.plist --pagesize 4096 dada-remoted
```
