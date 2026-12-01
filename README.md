# AXON

[![License](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](https://www.apache.org/licenses/LICENSE-2.0)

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

## Architecture (dataflow)

Example path for a command such as `VADD`/`MATMUL` (async):

```
+---------------------------+        ioctl(SUBMIT/WAIT/KICK)         +------------------+
| Userspace (sdk/, examples)|  <--------------------------------->  | /dev/axonX       |
| - alloc DMA buffers       |        copy_to/from_user, waits         | (axon.ko)        |
| - build submit/wait reqs  |                                       +--------+---------+
+-------------+-------------+                                                |
              | DMA buffers (pinned/mapped by driver)                        | pci_iomap BAR0
              v                                                              v
        [ Guest RAM / IOVA ]                                   +---------------------------+
                                                              | QEMU AXON PCI device      |
                                                              | BAR0 regs + SQ/CQ rings   |
                                                              | - reads SQEs via DMA      |
                                                              | - executes op (COPY/...)  |
                                                              | - writes CQE via DMA      |
                                                              | - raises MSI / INTx       |
                                                              +-------------+-------------+
                                                                            |
                                                                            | IRQ
                                                                            v
                                                              kernel completes waitq / drains CQE
```

Flow (typical async): userspace fills descriptors + DMA buffers → driver programs rings/state, optionally defers doorbell (`SUBMIT` + `KICK`) → device fetches work from SQ (DMA), performs the op, writes CQE and signals completion → driver drains CQ tail/IRQs, wakes waiters → userspace reads status/results.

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

## Benchmark (example)

From `./scripts/run-e2e.sh` (guest, `./bench/axon_bench /dev/axon0 1024 100 [depth]`), observed on the reference setup:

```
AXON benchmark len=1024 iterations=100 depth=1
results ok
elapsed_ms=20482 throughput_gelem_s=9.99

AXON benchmark len=1024 iterations=100 depth=8
results ok
elapsed_ms=5506 throughput_gelem_s=37.24
```

Higher depth amortizes submit/wait overhead and completion latency via multiple outstanding commands (`SUBMIT`/`WAIT`/`KICK`).

## Demo (optional)

Record a short terminal session (e.g. `asciinema rec`) showing: `lspci -nn` (guest) → `insmod axon.ko` + `dmesg | tail` → `./examples/async_userspace /dev/axon0` → `./bench/axon_bench ...`. Embed as `docs/demo.gif` or a link once captured.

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
- Development journal: [`docs/journal.md`](docs/journal.md) (see Phase 2b IRQ fix, Phase 4.1 async/ring notes, and bring-up debugging entries)

## Contributing

Bug fixes and documentation improvements are welcome. Please open issues/PRs with clear repro steps and keep changes focused. Feature work should be discussed first so it stays aligned with the teaching-first goals of the project.

## Community

No public chat/community is configured yet. Issues and pull requests on GitHub are the best way to reach the maintainers.

## License

AXON is licensed under the Apache License, Version 2.0.

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
