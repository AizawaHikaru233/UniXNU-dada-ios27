# Agent instructions

## Responsibility

Maintain the Adreno 830 (Gen8) kernel GPU driver snapshot for SM8750 in this
device repository. Treat the source as authoritative for driver behavior; do not
patch a closed binary.

## Required reading

1. Read `README.md`, the repository root `AGENTS.md`, and `porting.toml`.
2. Read `Adreno830Board.h`, `Adreno830Start.cpp`, and the status or interface header for the area being changed.
3. Read the [component catalog](https://unixnu.com/reference/components) entry for `Adreno830` and the [porting record guide](https://unixnu.com/porting/records).
4. For board wiring, read [`package/PaganiGpuBoard.cpp`](../../package/PaganiGpuBoard.cpp) and [`scripts/build-dada-turnip830.py`](../../scripts/build-dada-turnip830.py).

## Rules

- Pass board inputs only through `Adreno830Board`. The driver does not read the ADT or device repository headers.
- Keep `NativeAdrenoABI.h` compatible with the userspace Metal path.
- Keep firmware binaries out of Git. Verify staged firmware against `proprietary-files.txt`.
- Keep diagnostic output in the status rows or trace scopes. Do not add logging, formatting, or cache maintenance on hot paths.
- Preserve the stage and reason-code diagnostics used to identify bring-up failures.
- Report build commands, results, source revisions, and hardware observations separately.

## Build and verification

- The board archive is built by `scripts/build-dada-turnip830.py` during `./unixnu build kernel`.
- The base driver recipe is `python3 drivers/Adreno830/scripts/build-adreno830.py --tree <UniXNU-tree>`.
- The userspace bundle is built by `scripts/build-dada-a830-metal.py`.
- Run affected checks and record results in `porting.toml` without promoting completion levels without commit-pinned logs.

## Documentation

Keep `README.md` and this guide aligned with the current interfaces and board
integration. Follow the repository root documentation rules and update
`porting.toml` when code changes affect a recorded area.
