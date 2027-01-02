# Agent instructions

## Responsibility

Maintain the SM8750 UFS transport and persistent root storage driver snapshot in
this device repository.

## Required reading

1. Read `README.md`, the repository root `AGENTS.md`, and `porting.toml`.
2. Read `NativeUfs.cpp`, `RootCommands.h`, and the layout header for the interface being changed.
3. Read the [UFS porting guide](https://unixnu.com/porting/ufs), [component catalog](https://unixnu.com/reference/components), and [porting record guide](https://unixnu.com/porting/records).
4. For root binding and image inputs, read [`package/SourceStorage.cpp`](../../package/SourceStorage.cpp) and the `scripts/prepare-fuxi-*.py` scripts.

## Rules

- Keep board policy in this repository and reusable transport behavior compatible with the upstream `ShengUfs` interface.
- Preserve runtime identifiers, root layout formats, and verified root ABI expectations used by `package/SourceStorage.cpp`.
- Keep EFS/NV and vendor firmware inputs out of Git. Use the documented firmware staging locations.
- Keep hot I/O paths free of diagnostic logging. Use the existing diagnostic helpers.
- Report build commands, results, source revisions, and hardware observations separately.

## Build and verification

- The kernel build invokes `build-arm-driver.py ShengUfs` for the `ShengUfs` component and produces `build/sheng-ufs/libShengUfs.a`.
- Run the affected kernel build and root or storage checks before reporting results.
- Update `porting.toml` findings or evidence when code changes affect a recorded area. Do not promote completion levels without commit-pinned public logs.

## Documentation

Keep `README.md` and this guide current with the interfaces and board integration.
Follow the root documentation rules and update related `porting.toml` areas with
code changes.
