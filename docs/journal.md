# AXON Design Journal

A running tutorial and design log for building AXON: an open-source Linux accelerator development and experimentation framework.

## 2026-11-30 — Project kickoff

**Goal:** Build a virtual PCIe accelerator, Linux kernel driver, and C/C++ SDK on macOS Apple Silicon, with a teaching-first, incremental cadence.

**Environment facts (observed):**
- Host: macOS 27, arm64, 10 cores, 24 GB RAM, ~206 GB free, Homebrew present.
- Existing assets: `~/vlsi_dma_project` (AXI-Lite DMA RTL + C++ driver model), `~/open-gpu-kernel-modules` (NVIDIA reference), `~/Downloads/ubuntu-26.04.1-desktop-arm64.iso`.
- Missing on host: `qemu-system-aarch64` (no QEMU installed), no Linux VM.

**Key decision:** Linux kernel modules cannot be loaded on macOS/Docker-Desktop kernels. AXON will run in a **full-system QEMU aarch64 VM** with HVF acceleration. The custom PCIe device is compiled into QEMU; the driver runs inside the guest.

**Architecture direction:** reusable accelerator framework (spec + driver + SDK + virtual device + bench), not just a one-off DMA demo. First end-to-end op is **VADD** to prove DMA+compute+IRQ, not just copy.

## Phase 0 — Environment

### 0.1 Host dependencies

We need QEMU build dependencies on macOS:
- `meson`/`ninja`: QEMU's build system (Meson generates Ninja build files).
- `glib`, `pixman`, `pkg-config`: QEMU runtime/libs dependencies.
- `cdrtools`: provides `mkisofs` for creating the NoCloud seed ISO (cloud-init data). macOS `hdiutil makehybrid` is a fallback.
- `wget`: reliable large download for cloud image.

Command: `brew install meson ninja glib pixman pkg-config cdrtools wget`

### 0.2 QEMU build

**Why build QEMU from source?** AXON adds a custom PCIe device (`hw/misc/axon-pci.c`) compiled into QEMU. Stock Homebrew QEMU can't load our device; we need the source tree to add it and rebuild.

**Target:** `aarch64-softmmu` only (guest architecture). We enable `hvf` (Apple Hypervisor.framework) so ARM64 guest code runs near-natively on Apple Silicon; this is what makes kernel-dev iteration fast.

**Gotcha (macOS 27 SDK):** `hw/display/apple-gfx.m` uses ParavirtualizedGraphics APIs obsoleted in macOS 27, causing 18 compile errors. Not needed for headless PCIe work, so we reconfigured with `--disable-pvg --disable-gtk --disable-sdl --disable-vnc --disable-cocoa`.

**Result:** `build/qemu-system-aarch64-unsigned` (arm64 Mach-O). We use the build-tree binary directly; no `make install` required.

### 0.3 Guest image + cloud-init

**Image:** Ubuntu 26.04 server cloudimg arm64 (qcow2, 900M), converted/resized to a 40G qcow2. QCOW2 is copy-on-write: the base image stays untouched, writes go to our overlay.

**Boot firmware:** `aarch64` `virt` machine boots via UEFI (`edk2-aarch64-code.fd` from QEMU pc-bios) with a writable VARS pflash.

**cloud-init (NoCloud):** We attach a small ISO labeled `cidata` containing `user-data` and `meta-data`. On first boot cloud-init reads it to create user `axon`, install kernel headers/build tools, and authorize our SSH key. This makes the VM reproducible: delete `axon.qcow2` + rerun and you get the same environment.

**Networking:** QEMU user-mode networking + `hostfwd tcp:127.0.0.1:2222-:22` lets us `ssh -p 2222 axon@localhost` without bridging/tap privileges.

**Run script:** `vm/run-vm.sh` — `-machine virt,gic-version=3 -accel hvf -cpu host -smp 4 -m 6G -nographic`.

### 0.4 Boot gotchas

- **HVF denied:** macOS requires the `com.apple.security.hypervisor` entitlement on the QEMU binary. Fixed with `codesign --force --sign - --entitlements hvf.entitlements qemu-system-aarch64-unsigned`.
- **slirp missing:** our minimal configure omitted `--enable-slirp`, so user-mode networking was unavailable. Installed `libslirp`, reconfigured with `--enable-slirp`, rebuilt, re-signed.
- **SSH key:** host had no `~/.ssh/id_*`; generated `~/.ssh/id_ed25519_axon` and injected via cloud-init.

First boot reached SSH, but cloud-init package install may still be in progress (gcc/make not yet present on first check).

## Phase 1 — Vertical slice (VADD)

### 1.1 Spec + reference study

Studied QEMU `hw/misc/edu.c` and `docs/specs/edu.rst`. Key patterns reused:
- `TypeInfo` + `PCIDeviceClass::realize/exit` + `pci_register_bar` + `memory_region_init_io`.
- MSI via `msi_init/msi_notify/msi_uninit`; INTx via `pci_set_irq`.
- DMA via `pci_dma_read/pci_dma_write` with guest physical/DMA addresses.
- `qemu_log_mask(LOG_GUEST_ERROR|LOG_UNIMP, ...)` for bad guest behavior.

AXON diverges from EDU by being a **programmable accelerator** (VADD/DOT/MATMUL/COPY opcodes) and by using a spec-first register contract in `spec/axon-hw-interface.md`.

### 1.2 Minimal PCIe device

`qemu-device/axon-pci.c` implements a PCI endpoint: `1AAD:A001`, BAR0 4KB MMIO, MSI capability, little-endian 32-bit registers, RW1C `IRQ_STATUS`. Wired into QEMU build via Kconfig/meson; patch recorded in `qemu-device/axon-qemu-v10.patch` (vendor/qemu is gitignored).

**Gotcha:** incremental ninja rebuild stalled in meson regeneration; workaround was compiling `axon-pci.c.o` directly from the ninja command DB, then linking target.

### 1.3 Minimal kernel probe

`kernel/axon_main.c` uses `pci_driver` with `MODULE_DEVICE_TABLE(pci, ...)`. Probe sequence:
1. `pcim_enable_device` - powers/enables device.
2. `pcim_iomap_regions(BIT(0), ...)` + `pcim_iomap_table` - claims and maps BAR0.
3. `pci_set_master` - enables bus mastering (required before device DMA).
4. `ioread32` ID/VERSION/CAP - validates AXON magic.

Verified in guest dmesg: `magic=0x41584f4e version=0x00000100 cap=0x0001010f`.

### 1.4/1.5 VADD command + DMA + MSI

**Device:** on `CMD_CTRL.START`, device latches opcode/src/dst/len, does `pci_dma_read` for srcA/srcB, computes int32 VADD, `pci_dma_write` dst, sets `STATUS.DONE`, increments `COMPLETION`, raises MSI `IRQ_DONE`.

**Driver:** allocates coherent DMA buffers via `dma_alloc_coherent` (returns CPU ptr + DMA handle), programs registers, `wmb()`, writes START|IRQ_ON_DONE, sleeps on `wait_queue_head_t` with timeout, verifies result in `dst` buffer. IRQ handler reads RW1C `IRQ_STATUS`, clears it, wakes waiter.

**Result:** `VADD OK (16 elements verified)`, `irq=64 msi=1`, `completion 0->1`, clean `rmmod`.

### 1.6 Hardening pass (in progress -> baseline)

- Removed debug `fprintf(stderr, ...)` from QEMU device hot path (kept behavior, reduced noise).
- Replaced single VADD smoke with `axon_do_vadd()` + `axon_run_selftests()`: 1 smoke + 100 stress commands with varying lengths, completion-count check, result verification, DMA alloc/free per command.
- Verified: 100 stress VADDs pass in one probe; 10 repeated `rmmod/insmod` cycles pass.
- Guest kernel lacks KASAN/KMEMLEAK/LOCKDEP in current config; next hardening step is enabling debug kernel config or building a debug kernel/image for memory/race validation.

**Teaching note:** the selftest currently runs in `probe()` for bring-up convenience. This is acceptable for a vertical slice, but production drivers should avoid long blocking work in probe; Phase 2 will move command submission behind a char-dev/ioctl interface.

## Phase 2 — Char device + ioctl ABI

### 2.1 Why char dev/ioctl

Phase 1 ran VADD in `probe()` for bring-up. Real drivers expose a stable userspace boundary. We added `/dev/axon0` with `AXON_IOCTL_VADD`.

**Security boundary:** userspace passes pointers+len; kernel validates, `memdup_user` copies inputs, allocates kernel output, submits DMA using kernel-owned coherent buffers, then `copy_to_user`. Userspace never gets raw DMA addresses.

**Synchronization:** `adev->cmd_lock` mutex serializes command submission; IRQ handler wakes `wait_queue_head_t`; completion counter checked to detect missed/duplicate completions.

### 2.2 Verification

- `insmod axon.ko` creates `/dev/axon0`.
- `vadd_userspace /dev/axon0` with len=1024: `VADD userspace OK`.
- 20 repeated ioctl submissions: PASS.
- `rmmod` clean.

### 2b.1 Descriptor rings + doorbells

Added SQ/CQ MMIO registers, SQE/CQE formats, and ring processing in `axon-pci`. Driver allocates coherent SQ/CQ, programs base/size, enables queue, writes SQE, rings `SQ_TAIL` doorbell, waits for IRQ, consumes CQE, updates `CQ_HEAD`.

**Bug found:** ring path initially timed out (`irq=0`, `cqe.tag=0`) because driver never set `CMD_CTRL.IRQ_ON_DONE`; QEMU only raised IRQ when that bit was set. Fix: set `CMD_CTRL.IRQ_ON_DONE` before ringing doorbell.

**Verified after fix:** probe selftest VADD OK, `/dev/axon0` ioctl VADD len=1024 OK, 20 repeated submissions PASS, clean rmmod.

## Phase 3 — Full opcode set + generic ioctl ABI

### 3.1 Device

Implemented COPY, DOT, and MATMUL alongside VADD in a shared `axon_execute()` path used by both the MMIO command flow and the SQ/CQ ring. MATMUL decodes 10-bit M/K/N from DIMS, accumulates in int64, and truncates to int32. Error codes are now 1=bad length, 2=bad opcode, 3=bad dims, reported through `STATUS.ERR_DETAIL` and `CQE.err_detail`. VERSION bumped to `0x00000300`.

### 3.2 Driver + UAPI

Added `AXON_IOCTL_EXEC` (generic opcode/len/dims submission) and `AXON_IOCTL_GET_INFO` (version/caps/max_len/ring_size). Driver now validates the shape of every opcode before allocating DMA buffers, uses one `axon_submit_cmd()` for ring and MMIO paths, and keeps `AXON_IOCTL_VADD` for compatibility. Probe selftests cover all four ops.

### 3.3 Bugs found and fixed

- **SQE layout mismatch:** QEMU's naturally aligned SQE is 48 bytes; the driver's `__packed` SQE was 44 bytes. The device read bogus DMA addresses and wrote zeros while still reporting success. Fixed with an explicit `reserved` field and by removing `__packed`; spec now documents a 48-byte SQE.
- **Stale ring state after failed probe:** a failed probe left SQ/CQ head/tail inside QEMU, so the next driver instance timed out. `QUEUE_CTRL` bit1 RESET now clears ring indices and IRQ status, and the driver asserts reset before enable.

### 3.4 Verification

- `scripts/rebuild-qemu.sh` rebuilds the patched device and re-signs with the HVF entitlement (ninja replaces the signature).
- Guest probe: `AXON selftests VADD/COPY/DOT/MATMUL OK`, `/dev/axon0` created.
- `vadd_userspace /dev/axon0` len=1024 PASS; `ops_userspace /dev/axon0` PASS, including GET_INFO, all four ops, and invalid-opcode rejection.
- 3 `rmmod`/`insmod` cycles with `ops_userspace` PASS; final `rmmod` clean.

### 3.5 Phase 3 hardening + reproducible E2E

- Added `examples/Makefile` with the kernel UAPI include path; both examples now build inside the guest, and the E2E script copies/builds/runs examples plus the benchmark.
- Fixed the E2E `scp` invocation (`-P` for port, not `-p`) and made the VM use QEMU `-pidfile`, so `stop-vm.sh` actually stops the running process and cleans up stale state.
- Reconciled spec and device identity: class/subclass `0x1200`, subsystem `0x1AAD:0001`, 64-bit BAR0, `STATUS[15:8]` now carries the error code, and `CMD_CTRL.ABORT` performs best-effort quiesce.
- Hardened driver completion handling: on a missed IRQ, check the CQE/COMPLETION counter before timing out; on true timeout, write ABORT, reset SQ/CQ via `QUEUE_CTRL`, and restart from head/tail 0. Error CQEs are consumed before returning `-EIO`.
- Expanded host checks to compile the SDK/benchmark, syntax-check shell scripts, and validate the examples Makefile. The SDK selftest now covers COPY/VADD/DOT/MATMUL.
- Verification: `host_check.sh` PASS, QEMU rebuild PASS, full E2E PASS (`AXON SDK OK version=0x00000300 caps=0x0001010f`, ops/VADD examples PASS, benchmark `len=1024 iterations=100` ~5.2-5.3 Gelem/s).

## Phase 4.1 — Async UAPI + multi-outstanding driver path

### 4.1.1 Device contract

- Added `CQ_TAIL` (BAR0 `0x0A4`, RO), the device-written completion producer index. The driver now drains CQEs by comparing `CQ_HEAD` against `CQ_TAIL` instead of assuming one completion at a time.
- Added `CAP.ASYNC` (bit 4) and bumped `VERSION` to `0x00000400`.

### 4.1.2 UAPI and driver

- Added `AXON_IOCTL_SUBMIT` (`0x04`), `AXON_IOCTL_WAIT` (`0x05`), and `AXON_IOCTL_KICK` (`0x06`).
- `axon_submit_cmd` returns a tag and optionally defers the SQ doorbell (`AXON_SUBMIT_DEFER`); `axon_wait_cmd` supports `AXON_WAIT_NONBLOCK`, timeout, status, and error detail.
- Replaced single-inflight `cmd_done`/`cmd_err` state with per-command contexts, a global in-flight list, per-open ownership, a CQ spinlock, and an async waitqueue.
- IRQ and WAIT paths now drain every available CQE. Legacy VADD/EXEC are synchronous wrappers over the async core.
- Added `axon_open`/`axon_release` per-file state. Release dispatches and reaps any deferred commands before freeing their DMA buffers, avoiding stale SQEs that point at freed memory.
- Queue capacity is capped at `RING_SIZE - 1` tracked commands so the SQ cannot wrap back to the device's cached head and the CQ cannot overrun.

### 4.1.3 Userspace and verification

- SDK now exposes `axon_submit`, `axon_wait`, and `axon_kick`; the selftest submits a deferred VADD+COPY batch.
- Added `examples/async_userspace.c`, which verifies nonblocking WAIT returns `EAGAIN` before KICK, then reaps a two-command deferred batch.
- Benchmark now takes a pipeline depth argument and uses SUBMIT/WAIT/KICK; depth 8 exercises multi-outstanding submission.
- Probe selftest now includes an ASYNC VADD+COPY batch: `AXON selftests VADD/COPY/DOT/MATMUL/ASYNC OK`.

**Verification:** `host_check.sh` PASS, QEMU rebuild PASS, full E2E PASS.
- `AXON SDK OK version=0x00000400 caps=0x0001011f`
- `AXON async userspace OK tags=18,19`
- Benchmark: `len=1024 iterations=100 depth=1` ~9.99 Gelem/s; `depth=8` ~37.24 Gelem/s.
