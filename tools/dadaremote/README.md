# DadaRemote (`dada-remoted`)

On-device `K90M` v1 remote-control daemon for Xiaomi 15 (`dada`) on iOS 27.
It listens on `127.0.0.1:29090` and is reached over native USB through
`usbmuxd`.

## Operations

| Operation | Code | Behavior |
| --- | --- | --- |
| `opInfo` | `0x0001` | Returns board metadata for `dada`. |
| `opExec` | `0x0002` | Sends in-process HID touch and button events, runs `/bin/sh`, or executes built-in root commands on the stock root filesystem. |
| `opScreenshot` | `0x0003` | Captures the live displayed scanout through `hw.unixnu_fb_snapshot`, the displayed `IOMobileFramebuffer` surface, or `CARenderServerRenderDisplay`, and returns BGRA with optional zlib compression. |
| `opPush` | `0x0004` | Writes a root file with CRC32 verification. |
| `opPull` | `0x0005` | Reads a root file with CRC32 verification. |
| `opReturnLoader` | `0x0007` | Reboots the device into fastboot through `hw.unixnu_reboot_bootloader`. |

The built-in command set includes `ls`, `cat`, `stat`, `mkdir`, `rm`, `id`,
`uname`, `reboot`, and `exec` for systems without `/bin/sh`.

## Build

Build from the repository root with the iOS SDK and a 4 KiB page segment
alignment:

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

## Source

- [`dada_remoted.mm`](dada_remoted.mm) contains the protocol handlers and system interfaces.
- [`entitlements.plist`](entitlements.plist) lists the required iOS entitlements.
- The kernel side exposes `hw.unixnu_fb_snapshot` and `hw.unixnu_reboot_bootloader` in the board package.

## References

- [Repository overview](../../README.md)
- [Porting record](../../porting.toml)
