# Architecture

## System Overview

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                              Host System                                     │
│  ┌─────────────┐                                                            │
│  │  Host CPU   │  VFIO userspace driver                                     │
│  │  (Linux)    │  - test_bridge, dump_debug, bw_test, dma_test              │
│  └──────┬──────┘                                                            │
│         │                                                                   │
└─────────┼───────────────────────────────────────────────────────────────────┘
          │ PCIe Gen5 x16 (64 GT/s, ~63 GB/s)
          │
┌─────────┼───────────────────────────────────────────────────────────────────┐
│         ▼                        Agilex 7 FPGA                              │
│  ┌──────────────┐                                                           │
│  │   R-Tile     │  Intel Hard IP - PCIe Gen5 x16                            │
│  │   PCIe IP    │  - 4-segment Avalon-ST interface                          │
│  └──────┬───────┘                                                           │
│         │                                                                   │
│  ┌──────┴───────┐                                                           │
│  │  pcie_axi_   │  PCIe-to-AXI Bridge                                       │
│  │   bridge     │  - TLP parsing/generation                                 │
│  │              │  - Multi-CplD support (up to 4KB reads)                   │
│  └──────┬───────┘                                                           │
│         │                                                                   │
│  ┌──────┴───────────────────────────────────────────────────────────┐       │
│  │                     Address Decoder (top.sv)                     │       │
│  │  ┌─────────┬─────────┬─────────┬─────────┬─────────┐            │       │
│  │  │0x0000   │0x1000   │0x2000   │0x3000   │0x3800   │            │       │
│  └──┼─────────┼─────────┼─────────┼─────────┼─────────┼────────────┘       │
│     ▼         ▼         ▼         ▼         ▼                               │
│  ┌──────┐ ┌──────┐ ┌──────┐ ┌──────┐ ┌──────┐                              │
│  │ DMA  │ │ RAM  │ │ PCIe │ │ AXI  │ │ AXI  │                              │
│  │Engine│ │(4KB) │ │Sniff │ │Slave │ │Master│                              │
│  │      │ │      │ │      │ │Sniff │ │Sniff │                              │
│  └──┬───┘ └──────┘ └──────┘ └──────┘ └──────┘                              │
│     │                                                                       │
│     │ DMA to host memory (MRd/MWr TLPs)                                     │
│     └───────────────────────────────────────────────► Host Memory           │
│                                                                             │
└─────────────────────────────────────────────────────────────────────────────┘
```

## Data Flow

### BAR Access (Host → FPGA)

1. Host issues MMIO read/write to BAR0
2. Root Complex generates MRd/MWr TLP
3. R-Tile receives TLP, presents on Avalon-ST RX interface
4. `pcie_axi_bridge` parses TLP header, extracts address/data
5. Address decoder routes to appropriate target (RAM, DMA regs, sniffer)
6. For reads: target returns data, bridge generates CplD TLP

### DMA (FPGA → Host)

1. Host writes DMA descriptor (host_addr, local_addr, length, ctrl)
2. DMA engine reads from local RAM (for C2H) or host memory (for H2C)
3. For H2C: DMA issues MRd TLPs, waits for CplD, writes to local RAM
4. For C2H: DMA reads local RAM, issues MWr TLPs to host memory
5. DMA sets done flag, optionally triggers MSI-X interrupt

## Memory Map (BAR0)

| Address Range   | Size  | Region            | Description                      |
|-----------------|-------|-------------------|----------------------------------|
| 0x0000 - 0x0FFF | 4KB   | DMA Engine        | Control, status, descriptors     |
| 0x1000 - 0x1FFF | 4KB   | Local RAM         | SRAM accessible by host and DMA  |
| 0x2000 - 0x2FFF | 4KB   | PCIe Sniffer      | 32-entry TLP trace buffer        |
| 0x3000 - 0x37FF | 2KB   | AXI Slave Sniffer | 64-entry BAR access trace        |
| 0x3800 - 0x3FFF | 2KB   | AXI Master Sniffer| 64-entry DMA transaction trace   |

## Clock Domains

- **R-Tile core clock**: 500 MHz (Gen5 x16 requirement)
- **All logic**: Single clock domain, synchronous to R-Tile

## Key Design Decisions

1. **Single-segment Avalon-ST**: Bridge converts R-Tile's 4-segment interface to 1-segment for simpler logic
2. **64-bit AXI**: Matches host MMIO access width, simplifies data path
3. **Multi-CplD splitting**: Handles large BAR reads (up to 4KB) by splitting into 32-byte completions
4. **Shared timestamp**: All three sniffers share a global cycle counter for trace correlation
5. **Latch-based DMA done**: Done flag holds until host reads status (fixes race condition)
