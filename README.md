# AXON

[![License](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](https://www.apache.org/licenses/LICENSE-2.0)
[![Python](https://img.shields.io/badge/Python-%E2%89%A53.10-3776AB.svg)](https://www.python.org/)
[![Code style: black](https://img.shields.io/badge/code%20style-black-000000.svg)](https://github.com/psf/black)
[![Checked with mypy](https://img.shields.io/badge/mypy-checked-blue.svg)](https://mypy-lang.org/)
[![Built with Nix](https://img.shields.io/badge/Built_With-Nix-5277C3.svg)](https://nixos.org/)
[![Open in Colab](https://colab.research.google.com/assets/colab-badge.svg)](https://colab.research.google.com/)
[![Docs](https://img.shields.io/badge/docs-spec%20%26%20journal-informational.svg)](spec/axon-hw-interface.md)
[![FOSSi Chat](https://img.shields.io/badge/chat-FOSSi%20Chat-0DBD8B.svg)](https://fossi-chat.org)

Host (dev): macOS (Apple Silicon) + patched QEMU (aarch64, HVF) · Guest: Linux aarch64  
Spec: [`spec/axon-hw-interface.md`](spec/axon-hw-interface.md) · Journal: [`docs/journal.md`](docs/journal.md)

AXON is a teaching-first Linux accelerator framework for Apple Silicon hosts. It combines a virtual PCIe accelerator (custom QEMU device), a Linux kernel driver, a small C SDK, examples, and benchmarks—built to be understood end-to-end, from MMIO/DMA rings up through userspace.

## What’s in this repo

- `qemu-device/` — AXON PCIe reference device for QEMU (BAR0 MMIO, SQ/CQ rings, MSI/INTx)
- `kernel/` — Linux PCI driver and `/dev/axonX` ioctl interface
- `sdk/` — C userspace library
- `examples/` — direct ioctl and SDK-style example programs
- `bench/` — repeatable userspace benchmark
- `spec/` — hardware and ABI specification
- `vm/` — VM image, cloud-init, and launch scripts
- `docs/journal.md` — implementation and debugging journal
- `scripts/` — host build and end-to-end helpers
- `tests/` — host-side source checks

## Current features

- PCIe device ID `1AAD:A001` (class `0x120000`, subsystem `1AAD:0001`)
- 4 KiB BAR0 (64-bit), MMIO register interface
- MSI and legacy INTx completion signaling
- 64-bit DMA addresses
- SQ/CQ descriptor rings (64 entries), max transfer 4096 bytes
- Operations: COPY, VADD, DOT, MATMUL
- Async UAPI: `SUBMIT` / `WAIT` / `KICK` with multiple outstanding commands (deferred doorbells supported)
- `/dev/axonX` with legacy VADD/EXEC and async submission paths
- Probe-time and userspace selftests (including deferred async batches)

## Quick start

### Try it (recommended path)

Run the full host-to-guest verification (builds/pulls dependencies as configured, rebuilds QEMU, boots guest, runs checks):

```sh
./scripts/run-e2e.sh
```

This exercises host checks, QEMU rebuild, guest bring-up, driver load, selftests, SDK/examples, async example, and benchmarks (including depth 1 and depth 8).

### Installation / prerequisites (host)

- macOS (Apple Silicon) host with Homebrew toolchain as used by `scripts/rebuild-qemu.sh`
- QEMU is built from source in-tree flow via `scripts/rebuild-qemu.sh` (patched device included)

Rebuild the patched QEMU:

```sh
./scripts/rebuild-qemu.sh
```

### Build and run in the guest (Linux aarch64)

From the repo root (shared into the VM / checked out in guest):

```sh
cd /path/to/axon/kernel
make
sudo insmod axon.ko
make -C ../sdk test
make -C ../examples
make -C ../bench
```

Run examples and benchmarks:

```sh
cd /path/to/axon
sudo ./sdk/axon_sdk_test /dev/axon0
sudo ./examples/ops_userspace /dev/axon0
sudo ./examples/vadd_userspace /dev/axon0
sudo ./examples/async_userspace /dev/axon0
sudo ./bench/axon_bench /dev/axon0 1024 100
sudo ./bench/axon_bench /dev/axon0 1024 100 8
```

### VM helpers

```sh
./vm/run-vm.sh
./vm/ssh.sh
./vm/stop-vm.sh
```

## Checks

Host-side source/build checks:

```sh
./tests/host_check.sh
```

Full end-to-end verification:

```sh
./scripts/run-e2e.sh
```

## Documentation

- Hardware/ABI: [`spec/axon-hw-interface.md`](spec/axon-hw-interface.md)
- Development journal: [`docs/journal.md`](docs/journal.md)

## Contributing

Bug fixes and documentation improvements are welcome. Please open issues/PRs with clear repro steps and keep changes focused. Feature work should be discussed first so it stays aligned with the teaching-first goals of the project.

## Community

No public chat/community is configured yet. Issues and pull requests on GitHub are the best way to reach the maintainers.

## License

AXON is licensed under the Apache License, Version 2.0.

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
