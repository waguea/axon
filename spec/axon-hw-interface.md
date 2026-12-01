# AXON Hardware Interface Specification v0.1

Status: draft, Phase 1.1. This is the reusable contract between the AXON Linux driver and any compatible accelerator implementation (QEMU reference device now; FPGA/other later).

## 1. PCI Identity

| Field | Value | Notes |
|---|---:|---|
| Vendor ID | `0x1AAD` | placeholder "AXON/academic" dev vendor; replace if allocated |
| Device ID | `0xA001` | AXON reference accelerator |
| Revision | `0x01` | hw interface v0.1 |
| Class | `0x120000` | Processing accelerator / other (align with kernel PCI class conventions) |
| Subsystem | `0x1AAD:0x0001` | |

BAR0: 64-bit MMIO, non-prefetchable, 4 KiB minimum. Contains control/status registers and doorbells. MSI/MSI-X capability present.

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
| 0x004 | `VERSION` | RO | `0x00000100` | major.minor.patch packed `MMmmpp` |
| 0x008 | `CAP` | RO | impl | capability bits: bit0=COPY, bit1=VADD, bit2=DOT, bit3=MATMUL, bit8=MSI, bit9=MSIX, bit16=64BIT_DMA |
| 0x00C | `STATUS` | RO | 0 | bit0 BUSY, bit1 DONE sticky, bit2 ERR sticky, bits[15:8] ERR_CODE |
| 0x010 | `IRQ_STATUS` | RW1C | 0 | bit0 DONE, bit1 ERR, bit2 QUEUE (future) |
| 0x014 | `IRQ_MASK` | RW | 0 | same bits as IRQ_STATUS; 1=enabled |
| 0x018 | `CMD_OPCODE` | RW | 0 | 0=COPY,1=VADD,2=DOT,3=MATMUL |
| 0x01C | `CMD_CTRL` | RW | 0 | bit0 START (W1S/self-clearing), bit1 ABORT (W1S), bit2 IRQ_ON_DONE |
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
| 0x080 | `DOORBELL0` | WO | 0 | Phase 2: queue 0 producer index / notify |
| 0x100 | `SQ_BASE_LO` | RW | 0 | Phase 2: submission queue base |
| ... | ... | | | Phase 2 ring registers |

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

Errors: device sets `STATUS.ERR`, `ERR_CODE`, `IRQ_STATUS.ERR`, halts command.

## 6. Interrupts

- MSI preferred; legacy INTx fallback.
- Phase 1: single vector. `IRQ_STATUS` RW1C; writing 1 clears bit.
- Phase 2: MSI-X vector 0 = completion, vector 1 = error, vector 2+ = queues.

## 7. DMA Addressing

- 64-bit DMA addresses supported (`CAP.64BIT_DMA`).
- Device must not DMA outside programmed regions; driver must pass valid mapped addresses.
- Device accesses are serialized per command in Phase 1; concurrent DMA engines in Phase 4.

## 8. Reset / Lifecycle

- FLR/secondary bus reset clears registers to defaults, aborts in-flight DMA (best effort), lowers IRQ.
- Driver `remove` must quiesce device, free DMA/IRQ, unmap BAR.

## 9. ABI / UAPI (preview, Phase 2+)

`/dev/axon%d` char device. ioctls: `AXON_GET_INFO`, `AXON_ALLOC_BUF`/`FREE_BUF`, `AXON_SUBMIT`, `AXON_WAIT`. Buffers backed by pinned DMA-able pages; mmap for zero-copy where safe. Final ABI in `spec/axon-abi.md`.

## 10. Extensibility Contract

A third-party accelerator is "AXON-compatible" if it implements: PCI ID/probe contract or documented alternate ID, BAR0 register block above, command semantics for declared CAP bits, IRQ_STATUS RW1C behavior, and DMA addressing rules. Driver may bind by compatible ID table; SDK targets the ABI, not the device internals.

## 11. Phase 2b Ring Interface (draft)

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

### SQE (32 bytes)
`opcode,u32; flags,u32; len,u32; tag,u32; src_a,u64; src_b,u64; dst,u64`

### CQE (16 bytes)
`tag,u32; status,u32; completion,u32; err_detail,u32` status: 0=OK.
