# Device agent guide

This repository owns the Xiaomi 15 (`dada`, SM8750) iOS 27.0.1 (`24A446`, `V57AP`)
board configuration, DTS, peripheral wiring, patches, and build scripts for UniXNU.

## Read first

Read `README.md`, `porting.toml`, and the following UniXNU documentation before changing the port:

| Task | Required reading |
| --- | --- |
| Every port | [Porting](https://unixnu.com/porting/), [device repository](https://unixnu.com/porting/device-repository), [component catalog](https://unixnu.com/reference/components), UniXNU `components.toml` |
| Hardware | [Device tree](https://unixnu.com/porting/device-tree), [matching](https://unixnu.com/drivers/device-tree-matching), `soc/sm8750/soc.toml` |
| Component | Its site page, README, catalog build command, dependencies and source |
| Kernel | [Source and patches](https://unixnu.com/xnu/source-and-patches), [patch reference](https://unixnu.com/xnu/patch-reference), `os-profiles/ios-27.0.1-24A446-v57ap/profile.toml` |
| Images | [Prelink](https://unixnu.com/concepts/prelink), [payload](https://unixnu.com/concepts/payload), [UEFI](https://unixnu.com/porting/uefi-firmware) |
| Verification | [Building](https://unixnu.com/building), [bring-up](https://unixnu.com/porting/bring-up), [dual-system partition](https://unixnu.com/porting/dual-system-partition) |

## Work

Search the catalog and inspect existing component interfaces before adding code.
Match hardware scope, OS ABI (`arm64e`, iOS 27.0.1 / `24A446`, 4 KiB CPU pages), and
board dependencies. Shared SoC resources belong in the SoC repository; reusable
drivers belong in component repositories. Do not commit proprietary Apple images,
kernelcaches, disk images, trust caches, Data seeds, or vendor firmware blobs.

Check changes against the porting record from the main `UniXNU` checkout:

```sh
python3 scripts/porting-record.py check --device ../UniXNU-dada-ios27
python3 scripts/porting-record.py check --device ../UniXNU-dada-ios27 --base origin/main
```

Build the kernel and images from the main `UniXNU` checkout (with local overrides
in the ignored `local.toml`):

```sh
./unixnu defconfig dada_ios27_defconfig -D ../UniXNU-dada-ios27
./unixnu fetch -D ../UniXNU-dada-ios27
./unixnu status --json -D ../UniXNU-dada-ios27
./unixnu build kernel -D ../UniXNU-dada-ios27 -j "$(sysctl -n hw.ncpu)"
```

## Porting record

Update the affected `[[area]]` entries in `porting.toml` whenever code changes.
Follow the schema and completion levels in the
[record guide](https://unixnu.com/porting/records). Never mark an area
`host-verified` or `device-verified` without a matching command, full 40-character
commit revision, and accessible log reference.
