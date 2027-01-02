# ArmSmmu4K

ARM SMMU translation kit with 4 KiB pages, vendored in the Xiaomi 15 SM8750
device repository for UniXNU.

## Implementation

- `ArmSmmu4K.c`, `ArmSmmu4KContext.c`, `ArmSmmu4KProgram.c`, and `ArmSmmu4KTableMemory.c` provide page table allocation, mapping, stream context setup, table memory pools, and live translation table management.
- `ArmSmmu4KLive.c`, `ArmSmmu4KStreams.c`, `ArmSmmu4KMmio.c`, and `ArmSmmu4KAudit.c` provide live domain handling, stream ownership, MMIO access, and audit helpers.
- This snapshot is pinned to the Adreno 830 `LiveArena` ABI used by the board GPU path.
- The GPU integration under [`drivers/TurnipAdreno830/kernel/ArmSmmu4K/`](../../drivers/TurnipAdreno830/kernel/ArmSmmu4K) carries the SM8750-specific 64 KiB contiguous PTE hint (`bit 52`) used by the current Adreno 830 path.

## Build

The kit is embedded in consuming drivers and has no standalone build target.
Build the consumers from the `UniXNU` checkout with `./unixnu build kernel`.
See the [building guide](https://unixnu.com/building) and the [component catalog](https://unixnu.com/reference/components).

## References

- [Repository overview](../../README.md)
- [Agent guide](AGENTS.md)
- [Device porting records](https://unixnu.com/porting/records)
