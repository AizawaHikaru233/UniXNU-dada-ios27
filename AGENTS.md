# Device agent guide

This repository owns the Xiaomi 15 (`dada`, SM8750) iOS 27.0.1 (`24A446`, `V57AP`)
board configuration, DTS, peripheral integration, patches, build scripts, and
documentation for UniXNU.

## Read first

Read [`README.md`](README.md), [`porting.toml`](porting.toml), and the following
UniXNU documentation before changing the port:

| Task | Required reading |
| --- | --- |
| Every port | [Porting](https://unixnu.com/porting/), [device repository](https://unixnu.com/porting/device-repository), [component catalog](https://unixnu.com/reference/components), UniXNU `components.toml` |
| Hardware | [Device tree](https://unixnu.com/porting/device-tree), [matching](https://unixnu.com/drivers/device-tree-matching), `soc/sm8750/soc.toml` |
| Component | Its site page, README, catalog build command, dependencies, and source |
| Kernel | [Source and patches](https://unixnu.com/xnu/source-and-patches), [patch reference](https://unixnu.com/xnu/patch-reference), `os-profiles/ios-27.0.1-24A446-v57ap/profile.toml` |
| Images | [Prelink](https://unixnu.com/concepts/prelink), [payload](https://unixnu.com/concepts/payload), [UEFI](https://unixnu.com/porting/uefi-firmware) |
| Verification | [Building](https://unixnu.com/building), [bring-up](https://unixnu.com/porting/bring-up), [dual-system partition](https://unixnu.com/porting/dual-system-partition) |
| Baseband and ADSP | [`docs/BASEBAND-SM8750.md`](docs/BASEBAND-SM8750.md), [record guide](https://unixnu.com/porting/records) |

## Work

Search the catalog and inspect existing component interfaces before adding code.
Match hardware scope, OS ABI (`arm64e`, iOS 27.0.1 / `24A446`, 4 KiB CPU pages
with 16 KiB userland VM patches), and board dependencies. Shared SoC resources
belong in the SoC repository; reusable drivers belong in component repositories.
Do not commit Apple images, kernelcaches, disk images, trust caches, Data seeds,
or vendor firmware blobs. Adreno 830 firmware stays in `.cache/firmware/` or
`UNIXNU_FIRMWARE_DIR` and is verified against `proprietary-files.txt`.

`feeds.toml` pins the shared SM8750 SoC repository. Local work uses the ignored
`local.toml` override for the embedded `soc/sm8750` tree. Start from
`local.toml.example` and keep local paths out of commits.

Check changes against the porting record from the main `UniXNU` checkout:

```sh
python3 scripts/porting-record.py check --device ../UniXNU-dada-ios27
python3 scripts/porting-record.py check --device ../UniXNU-dada-ios27 --base origin/main
```

Build the kernel and images from the main `UniXNU` checkout:

```sh
./unixnu defconfig dada_ios27_defconfig -D ../UniXNU-dada-ios27
./unixnu fetch -D ../UniXNU-dada-ios27
./unixnu status --json -D ../UniXNU-dada-ios27
./unixnu build kernel -D ../UniXNU-dada-ios27 -j "$(sysctl -n hw.ncpu)"
```

Use the [packaging procedure](https://unixnu.com/porting/packaging) when adding
the standard `scripts/package.sh` and `.github/workflows/package.yml`.

## Porting record

Update the affected `[[area]]` entries in `porting.toml` whenever code changes.
Record implementation scope in `findings`, current limitations in `limits`, and
the next concrete step in `next_action`. Follow the schema and completion levels
in the [record guide](https://unixnu.com/porting/records). Never mark an area
`host-verified` or `device-verified` without a matching command, full 40-character
commit revision, and accessible log reference.

## Documentation

Keep `README.md` and `README.zh-CN.md` in sync and update both in the same change.
Documentation describes current behavior, current limits, and verified entry
points. Follow the upstream [writing rules](https://unixnu.com/contributing/documentation#writing-rules):
standard technical terms, neutral headings, concrete commands, tables for
references, and lists for steps. Avoid em dashes, en dashes, and metaphors.

`porting.toml` is the authoritative device record. [`docs/BASEBAND-SM8750.md`](docs/BASEBAND-SM8750.md)
holds the board-specific baseband reference. Component README and `AGENTS.md`
files describe the source snapshot in their directory. The VitePress site and
generated device pages live in the main `UniXNU` repository, not here.

Commit messages follow the upstream [CONTRIBUTING.md](https://github.com/UniXNU/UniXNU/blob/main/CONTRIBUTING.md):
`feat(<area>)`, `fix(<area>)`, `docs`, `build(<area>)`, or `chore`. Keep one
subject per commit and describe changes rather than restating documentation.
