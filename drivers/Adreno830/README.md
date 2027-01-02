# Adreno830

Adreno 830 (`0x44050001`, Gen8) kernel GPU driver snapshot for SM8750 under
UniXNU. The driver implements power, SMMU, GMU, command processor, ZAP, fence,
DCVS, and recovery paths in source; it does not patch a closed binary.
User space reaches the driver through `NativeAdrenoABI.h`.

## Implementation

- `Adreno830Start.cpp` runs bring-up stages S0 through S10 and stops on failure with a step, reason code, and status record.
- `Adreno830Board.h` defines `Adreno830Board`, the only board input, and `Adreno830ParseKnobs` for the `pagani-gpu-*` boot arguments.
- `A830Smmu.cpp`, `A830Gmu.cpp`, `A830Hfi.cpp`, `A830Votes.cpp`, `A830Cp.cpp`, `A830Zap.cpp`, `A830Irq.cpp`, `A830Fence.cpp`, `A830Dcvs.cpp`, `A830PowerState.cpp`, and `A830Recovery.cpp` implement the Gen8 driver path.
- `platform/sm8750/` contains the SM8750 power, RPMh, SCM, SoC info, AOSS QMP, LLCC, and TSENS interfaces.
- `Adreno830Status.cpp` and `A830Trace.h` expose status rows and the register trace through the board diagnostic log.
- `NativeAdreno*.cpp` provides the publish, user client, VM, memory, ring, submit, and context layers shared with the userspace ABI.
- `NativeAdrenoABI.h` is shared with the userspace Metal path and must remain ABI compatible.

## Board integration

The device repository fills `Adreno830Board` from generated device-tree values
and embedded firmware in [`package/PaganiGpuBoard.cpp`](../../package/PaganiGpuBoard.cpp),
then calls `adreno830_start()` once synchronously from the board late probe.
The Adreno 830 path is active when `pagani-gpu=1`. The current board configuration
also enables GMU DCVS and interrupt delivery, and the SM8750 integration covers
LLCC slices, thermal limits, and 3 GiB VRAM. The GPU SMMU copy under
[`drivers/TurnipAdreno830/kernel/ArmSmmu4K`](../TurnipAdreno830/kernel/ArmSmmu4K)
adds the 64 KiB contiguous PTE hint used by this board.

Firmware (`gen80000_gmu.bin`, `gen80000_sqe.fw`, `gen80000_aqe.fw`, and
`gen80000_zap.mbn`) is never stored in Git. The build verifies the SHA-256 hashes
recorded in [`proprietary-files.txt`](../../proprietary-files.txt).

## Build

The device kernel archive is built by [`scripts/build-dada-turnip830.py`](../../scripts/build-dada-turnip830.py)
as part of `./unixnu build kernel`. The component recipe in
`scripts/build-adreno830.py` can compile the base driver when an XNU compile
record is present:

```sh
python3 drivers/Adreno830/scripts/build-adreno830.py --tree <UniXNU-tree>
```

The userspace bundle (`NativeAdrenoMetal.bundle`, `gpu.addon`, and
`owner-trust.bundle`) is built by [`scripts/build-dada-a830-metal.py`](../../scripts/build-dada-a830-metal.py).

## Limits

- Board inputs must reach the driver through `Adreno830Board`; the driver does not parse the ADT or board headers.
- Firmware stays outside Git and must be staged in `.cache/firmware/` or `UNIXNU_FIRMWARE_DIR`.
- Hardware observations and current completion limits are tracked in [`porting.toml`](../../porting.toml).

## References

- [Repository overview](../../README.md)
- [Agent guide](AGENTS.md)
- [Device porting records](https://unixnu.com/porting/records)
- [Component catalog](https://unixnu.com/reference/components)
