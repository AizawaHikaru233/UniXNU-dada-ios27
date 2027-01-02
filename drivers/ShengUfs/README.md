# ShengUfs

SM8750 UFS transport and persistent APFS/root storage driver snapshot for UniXNU
on Xiaomi 15 (`dada`). The driver serves the dedicated 128 GiB `unixnu` GPT
partition on UFS LUN 0 and supplies storage transport for the board root and Data
volumes.

## Implementation

- `NativeUfs.cpp` matches `qcom,sm8750-ufshc`, primes the UIC path, issues `DME_HIBERNATE_EXIT`, and handles the SM8750 UFS host path before the first UTP request.
- Stage-1 36-bit 1 GiB write-back inner-shareable identity mapping provides coherent DMA for the UFS stream.
- UFSHCI Auto-Hibern8 handles idle entry and doorbell exit, and WriteBooster is enabled at runtime.
- Pipelined multi-slot `readv` supports the root and Data read paths.
- `RootCommands.h` implements non-quarantining QSEE RPMB pass-through on well-known LUN `0xC4` (`SECURITY PROTOCOL IN/OUT`). An RPMB error fails only the caller.
- `RootLayout.h`, `RootPublication.h`, `RootTransportLayout.h`, and `VerifiedTableCache.h` define the `SHNGROOT` v2 root transport and verification interfaces used by `package/SourceStorage.cpp`.
- DPU SMMU stream slots cover the SM8750 display path with per-range `TLBIVA`.

## Build

`ShengUfs` is selected from `UniXNU/components.toml` and listed in `board.toml`
`[kernel] archives` as `component:ShengUfs`. In the resolved build tree, the
component recipe runs `build-arm-driver.py ShengUfs` and produces
`build/sheng-ufs/libShengUfs.a`. Follow the [building guide](https://unixnu.com/building)
for the full kernel build sequence.

## Board integration

- `board.toml` lists `component:ShengUfs` in the kernel archive sequence; this repository carries the SM8750-specific snapshot under `drivers/ShengUfs`.
- [`package/SourceStorage.cpp`](../../package/SourceStorage.cpp) binds the root and Data volumes to the verified root transport.
- [`scripts/prepare-fuxi-root-policies.py`](../../scripts/prepare-fuxi-root-policies.py) and [`scripts/prepare-fuxi-data-seed.py`](../../scripts/prepare-fuxi-data-seed.py) generate the root policy and Data seed inputs.

## References

- [Repository overview](../../README.md)
- [Agent guide](AGENTS.md)
- [Device porting records](https://unixnu.com/porting/records)
- [UFS porting](https://unixnu.com/porting/ufs)
- [Component catalog](https://unixnu.com/reference/components)
