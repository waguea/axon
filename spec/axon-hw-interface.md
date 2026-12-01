# AXON Hardware Interface Specification v0.4

Status: draft, Phase 4.1. This is the reusable contract between the AXON Linux driver and any compatible accelerator implementation (QEMU reference device now; FPGA/other later).

## 1. PCI Identity

| Field | Value | Notes |
|---|---:|---|
| Vendor ID | `0x1AAD` | placeholder "AXON/academic" dev vendor; replace if allocated |
| Device ID | `0xA001` | AXON reference accelerator |
| Revision | `0x01` | hw interface v0.1 |
| Class | `0x120000` | Processing accelerator / other (device encodes class/subclass as `0x1200`) |
| Subsystem | `0x1AAD:0x0001` | |

BAR0: 64-bit MMIO, non-prefetchable, 4 KiB minimum. Contains control/status registers and doorbells. MSI capability present; MSI-X is planned for a later phase.

## 2. Endianness and Access Rules

- Registers are little-endian.
- 32-bit registers: 32-bit aligned accesses only.
- 64-bit addresses are split into LO/HI 32-bit registers; software writes LO then HI, reads HI then LO where atomicity matters.
- MMIO writes are posted; driver must use appropriate barriers (`writel`/`readl` on ARM64 implies ordering as needed; explicit `dma_wmb`/`mmiowb` around descriptor publication).

## 3. Register Map (BAR0)

Offsets from BAR0 base:

| Off | Name | Access | Reset | Description |
|---:|---|:---:|---:|---|
| 0x000 | `ID` | RO | `0x41584F4E` | Magic "AXON" |
| 0x004 | `VERSION` | RO | `0x00000400` | major.minor.patch packed `MMmmpp` |
| 0x008 | `CAP` | RO | impl | capability bits: bit0=COPY, bit1=VADD, bit2=DOT, bit3=MATMUL, bit4=ASYNC, bit8=MSI, bit16=64BIT_DMA; bit9=MSIX is reserved for a later phase |
| 0x00C | `STATUS` | RO | 0 | bit0 BUSY, bit1 DONE sticky, bit2 ERR sticky, bits[15:8] ERR_CODE |
| 0x010 | `IRQ_STATUS` | RW1C | 0 | bit0 DONE, bit1 ERR, bit2 QUEUE (reserved) |
| 0x014 | `IRQ_MASK` | RW | 0 | same bits as IRQ_STATUS; 1=enabled |
| 0x018 | `CMD_OPCODE` | RW | 0 | 0=COPY,1=VADD,2=DOT,3=MATMUL |
| 0x01C | `CMD_CTRL` | RW | 0 | bit0 START (W1S/self-clearing), bit1 ABORT (W1S, best-effort quiesce), bit2 IRQ_ON_DONE |
| 0x020 | `SRC_A_LO` | RW | 0 | source A DMA addr low 32 |
| 0x024 | `SRC_A_HI` | RW | 0 | source A DMA addr high 32 |
| 0x028 | `SRC_B_LO` | RW | 0 | source B DMA addr low 32 (unused for COPY) |
| 0x02C | `SRC_B_HI` | RW | 0 | source B DMA addr high 32 |
| 0x030 | `DST_LO` | RW | 0 | destination DMA addr low 32 |
| 0x034 | `DST_HI` | RW | 0 | destination DMA addr high 32 |
| 0x038 | `LEN` | RW | 0 | element count (VADD/COPY/DOT); MATMUL uses DIMS |
| 0x03C | `DIMS` | RW | 0 | MATMUL: bits[9:0]=M, [19:10]=K, [29:20]=N |
| 0x040 | `COMPLETION` | RO | 0 | monotonic completion counter, increments on command finish |
| 0x044 | `ERR_DETAIL` | RO | 0 | op-specific error detail |
| 0x080 | `SQ_BASE_LO/HI` | RW | 0 | submission queue base, written LO then HI |
| 0x088 | `SQ_SIZE` | RW | 0 | SQE count, power of two, max 256 |
| 0x08C | `SQ_TAIL` | RW/W | 0 | producer index doorbell |
| 0x090 | `CQ_BASE_LO/HI` | RW | 0 | completion queue base |
| 0x098 | `CQ_SIZE` | RW | 0 | CQE count |
| 0x09C | `CQ_HEAD` | RW | 0 | consumer head, written after consuming CQE |
| 0x0A0 | `QUEUE_CTRL` | RW | 0 | bit0 ENABLE, bit1 RESET (self-clearing) |
| 0x0A4 | `CQ_TAIL` | RO | 0 | device-written completion producer index |

Reserved/undefined reads return 0; writes ignored unless specified.

## 4. Command Semantics

All addresses are **guest physical / DMA addresses** as seen by the device through PCIe DMA. The driver is responsible for IOMMU/DMA mapping. Elements are signed 32-bit integers (`int32_t`) in little-endian for v0.1.

### COPY (0)
`for i in 0..LEN: dst[i] = srcA[i]`. SRC_B unused.

### VADD (1) — Phase 1 vertical slice
`for i in 0..LEN: dst[i] = srcA[i] + srcB[i]`. Overflow wraps as 2's complement (natural int32).

### DOT (2)
`dst[0] = sum(srcA[i] * srcB[i])` for `i in 0..LEN`, int64 accumulator, result truncated to int32 stored at dst[0].

### MATMUL (3)
`C[M×N] = A[M×K] * B[K×N]`, row-major int32, int64 accumulate per output element, truncate to int32. LEN ignored; DIMS used.

## 5. Execution Model

1. Driver checks `STATUS.BUSY==0`.
2. Driver programs opcode, src/dst, len/dims.
3. Driver ensures DMA buffers visible (`dma_wmb` / cache sync as required).
4. Driver writes `CMD_CTRL.START | (IRQ_ON_DONE?)`.
5. Device sets `STATUS.BUSY`, clears DONE/ERR.
6. Device performs DMA reads, compute, DMA writes.
7. Device sets `STATUS.DONE`, clears BUSY, increments `COMPLETION`.
8. If `IRQ_ON_DONE` and unmasked, device raises MSI/INTx; driver reads `IRQ_STATUS`, handles, writes RW1C to clear.

Errors: device sets `STATUS.ERR`, `STATUS[15:8] = ERR_CODE`, `IRQ_STATUS.ERR`, halts command. Error codes: 1 = invalid length, 2 = invalid opcode, 3 = invalid MATMUL dimensions. Queue errors are reported in `CQE.err_detail` with `CQE.status=1`.

### Ring / async execution

The ring path is the primary Phase 4 path. The driver may keep multiple commands in flight, up to one less than `SQ_SIZE`.

1. Driver fills an SQE and records its `tag` in a per-open tracking context.
2. Driver publishes the SQE with a `dma_wmb`/`wmb` and advances `SQ_TAIL`; with deferred submission it batches multiple SQEs and rings `SQ_TAIL` once.
3. Device consumes SQEs from `SQ_HEAD` through `SQ_TAIL`, executes them, writes one CQE per command, and advances `CQ_TAIL`.
4. Device raises completion/error interrupts.
5. Driver reads `CQ_TAIL`, consumes every available CQE, records status by tag, advances `CQ_HEAD`, and wakes waiters.

The reference device executes the doorbell write synchronously, but the driver contract supports multiple outstanding commands and deferred doorbells.

`CMD_CTRL.ABORT` is best-effort in the reference device: because commands execute synchronously in the MMIO/doorbell write path, ABORT clears BUSY/DONE/ERR, `ERR_CODE`, `ERR_DETAIL`, and pending `IRQ_STATUS` so software can recover. A driver that sees a timeout should also reset the queue with `QUEUE_CTRL.RESET` and restart from head/tail 0.

## 6. Interrupts

- MSI preferred; legacy INTx fallback.
- Current reference device: single MSI/INTx vector. `IRQ_STATUS` RW1C; writing 1 clears bit.
- Planned for a later phase: MSI-X vector 0 = completion, vector 1 = error, vector 2+ = queues.

## 7. DMA Addressing

- 64-bit DMA addresses supported (`CAP.64BIT_DMA`).
- Device must not DMA outside programmed regions; driver must pass valid mapped addresses.
- Device accesses are serialized per command in the reference model; the ring/async driver contract supports multiple outstanding commands.

## 8. Reset / Lifecycle

- FLR/secondary bus reset clears registers to defaults, aborts in-flight DMA (best effort), lowers IRQ.
- Driver `remove` must quiesce device, free DMA/IRQ, unmap BAR.

## 9. ABI / UAPI (preview, Phase 2+)

`/dev/axon%d` char device. Implemented ioctls:

| ioctl | Struct | Description |
|---|---|---|
| `AXON_IOCTL_VADD` | `axon_vadd_cmd` | legacy two-input vector add, `len` outputs |
| `AXON_IOCTL_EXEC` | `axon_exec_cmd` | synchronous generic COPY/VADD/DOT/MATMUL submission |
| `AXON_IOCTL_GET_INFO` | `axon_info` | version, capability bits, max length, ring size |
| `AXON_IOCTL_SUBMIT` | `axon_submit_cmd` | queue a command, return a tag; optional deferred doorbell |
| `AXON_IOCTL_WAIT` | `axon_wait_cmd` | reap a tag, copy output, and report device status |
| `AXON_IOCTL_KICK` | none | ring the SQ doorbell for deferred submissions |

`axon_exec_cmd` carries user pointers and `len`/`dims`/`opcode`. Output element counts are `len` for COPY/VADD, 1 for DOT, and `M*N` for MATMUL. Kernel copies inputs to coherent DMA buffers and copies the output back; userspace never supplies device addresses. Future phases may add pinned-buffer and mmap zero-copy paths.

Async `axon_submit_cmd` has the same buffer/opcode fields plus `tag` (output) and `flags` (`AXON_SUBMIT_DEFER`). `axon_wait_cmd` carries `tag`, `flags` (`AXON_WAIT_NONBLOCK`), `timeout_ms`, and outputs `status`/`err_detail`. The kernel copies output back during WAIT. Legacy VADD/EXEC are synchronous wrappers over the same async core.

The SQ/CQ pair is shared by all openers. `KICK` rings the shared doorbell, so it may dispatch deferred commands submitted by more than one file. The driver caps tracked commands at `SQ_SIZE - 1` so the completion queue cannot overrun, and release dispatches/reaps any deferred commands before freeing their buffers.

## 10. Extensibility Contract

A third-party accelerator is "AXON-compatible" if it implements: PCI ID/probe contract or documented alternate ID, BAR0 register block above, command semantics for declared CAP bits, IRQ_STATUS RW1C behavior, and DMA addressing rules. Driver may bind by compatible ID table; SDK targets the ABI, not the device internals.

## 11. Ring Interface

### Queue registers (BAR0)
| Off | Name | Access | Description |
|---:|---|:---:|---|
| 0x080 | `SQ_BASE_LO/HI` | RW | SQ base DMA address |
| 0x088 | `SQ_SIZE` | RW | entries, power of two, max 256 |
| 0x08C | `SQ_TAIL` | RW/W | producer index doorbell (driver writes) |
| 0x090 | `CQ_BASE_LO/HI` | RW | CQ base DMA address |
| 0x098 | `CQ_SIZE` | RW | entries |
| 0x09C | `CQ_HEAD` | RW | consumer head (driver writes after consuming) |
| 0x0A0 | `QUEUE_CTRL` | RW | bit0 ENABLE, bit1 RESET |
| 0x0A4 | `CQ_TAIL` | RO | device completion producer index |

### SQE (48 bytes)
`opcode,u32; flags,u32; len,u32; dims,u32; tag,u32; reserved,u32; src_a,u64; src_b,u64; dst,u64`

### CQE (16 bytes)
`tag,u32; status,u32; completion,u32; err_detail,u32` status: 0=OK, 1=error (see error codes above).
