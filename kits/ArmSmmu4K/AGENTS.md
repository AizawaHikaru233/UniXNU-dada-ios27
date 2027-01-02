# Agent instructions

## Responsibility

Maintain the vendored ARM SMMU 4 KiB translation kit used by the SM8750 board
paths in this device repository.

## Required reading

1. Read `README.md`, the repository root `AGENTS.md`, and `porting.toml`.
2. Read `ArmSmmu4K.h` and the stream, context, or live translation header for the area being changed.
3. Read the [component catalog](https://unixnu.com/reference/components) and [porting record guide](https://unixnu.com/porting/records).
4. For GPU changes, read [`drivers/TurnipAdreno830/kernel/ArmSmmu4K/ArmSmmu4KPaged.c`](../../drivers/TurnipAdreno830/kernel/ArmSmmu4K/ArmSmmu4KPaged.c) and [`scripts/build-dada-turnip830.py`](../../scripts/build-dada-turnip830.py).

## Rules

- Preserve the Adreno 830 `LiveArena` ABI consumed by the board GPU driver.
- Keep stream ownership and SMMU context setup explicit. Shared controller behavior belongs in this kit; board policy stays in the consuming driver.
- Keep the 4 KiB page contract and descriptor audit invariants intact.
- Report build commands, results, source revisions, and hardware observations separately.

## Build and verification

- The kit has no standalone build target; build the GPU or storage consumer from the resolved `UniXNU` tree with `./unixnu build kernel`.
- Run the affected consumer checks and SMMU audits before reporting results.
- Update `porting.toml` findings or evidence when code changes affect a recorded area.

## Documentation

Keep `README.md` and this guide current with the board interfaces and the vendored
snapshot limits.
