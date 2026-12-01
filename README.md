# AXON

AXON is a teaching-first Linux accelerator framework for Apple Silicon hosts.
It combines a virtual PCIe accelerator, a Linux kernel driver, a small C SDK,
and a runnable QEMU ARM64 guest.

## Repository layout

- `qemu-device/` - AXON PCIe reference device for QEMU
- `kernel/` - Linux PCI driver and `/dev/axonX` ioctl interface
- `sdk/` - C userspace library
- `examples/` - direct ioctl and SDK-style example programs
- `bench/` - repeatable userspace benchmark
- `spec/` - hardware and ABI specification
- `vm/` - VM image, cloud-init, and launch scripts
- `docs/journal.md` - implementation and debugging journal
- `scripts/` - host build and end-to-end helpers
- `tests/` - host-side source checks

## Current features

- PCIe device ID `1AAD:A001`
- 4 KiB BAR0 register interface
- MSI and legacy INTx completion signaling
- 64-bit DMA addresses
- SQ/CQ descriptor rings
- COPY, VADD, DOT, and MATMUL operations
- Async SUBMIT/WAIT/KICK ioctls with multiple outstanding commands
- `/dev/axonX` with legacy VADD/EXEC and async submission paths
- Probe-time and userspace functional selftests, including deferred batches

## Build

On macOS, build the patched QEMU source:

```sh
scripts/rebuild-qemu.sh
```

Inside the Linux guest, build and load the driver plus userspace components:

```sh
cd /path/to/axon/kernel
make
sudo insmod axon.ko
make -C ../sdk test
make -C ../examples
make -C ../bench
```

Run the userspace examples and benchmark from the repository root:

```sh
cd /path/to/axon
sudo ./sdk/axon_sdk_test /dev/axon0
sudo ./examples/ops_userspace /dev/axon0
sudo ./examples/vadd_userspace /dev/axon0
sudo ./examples/async_userspace /dev/axon0
sudo ./bench/axon_bench /dev/axon0 1024 100
sudo ./bench/axon_bench /dev/axon0 1024 100 8
```

The VM can be started with:

```sh
./vm/run-vm.sh
```

SSH is available after boot through:

```sh
./vm/ssh.sh
```

Stop a running VM with:

```sh
./vm/stop-vm.sh
```

Run the host-side source and build checks with:

```sh
./tests/host_check.sh
```

Run the full host-to-guest verification with:

```sh
./scripts/run-e2e.sh
```
