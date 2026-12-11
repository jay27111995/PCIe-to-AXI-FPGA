# RTL Modules

## Overview

```
rtl/
├── top.sv              # System top-level with address decoder
├── pcie_axi_bridge.sv  # PCIe TLP ↔ AXI conversion
├── dma_engine.sv       # Bidirectional DMA controller
├── axi_ram.sv          # 4KB SRAM (M20K inference)
├── pcie_sniffer.sv     # PCIe TLP trace capture
├── axi_sniffer.sv      # AXI transaction trace capture
├── rtile_crdt.sv       # R-Tile credit manager
└── rtile_pkg.sv        # Types and constants
```

## top.sv - System Top

Instantiates all modules and implements address decoding.

**Ports:**
- R-Tile Avalon-ST RX/TX interfaces
- Clock and reset

**Address Decoder:**
```
Address[15:12]  Target
─────────────────────────
0x0             DMA Engine
0x1             Local RAM
0x2             PCIe Sniffer
0x3 (< 0x3800)  AXI Slave Sniffer
0x3 (≥ 0x3800)  AXI Master Sniffer
```

**Global Timestamp:**
- 32-bit counter, increments every clock cycle
- Shared by all three sniffers for trace correlation
- Reset by any sniffer's clear command

## pcie_axi_bridge.sv - PCIe-AXI Bridge

Converts PCIe TLPs to/from AXI-Lite transactions.

**Features:**
- 4-segment to 1-segment conversion (simplifies downstream logic)
- TLP header parsing (MRd, MWr, CplD)
- Multi-CplD generation for large reads (up to 4KB, split into 32-byte chunks)
- Auto Completer ID capture from first enumeration TLP
- Variable-length read support (1-1024 DW)

**State Machine:**
```
IDLE → PARSE_HDR → READ_DATA → WAIT_AXI → SEND_CPLD → IDLE
                             ↓
                        COLLECT_DATA (for multi-DW reads)
```

**Key Signals:**
| Signal          | Direction | Description                        |
|-----------------|-----------|-----------------------------------|
| rx_st_data      | Input     | R-Tile RX data (256 bits/segment) |
| rx_st_hdr       | Input     | R-Tile RX header (128 bits)       |
| tx_st_data      | Output    | R-Tile TX data                    |
| tx_st_hdr       | Output    | R-Tile TX header                  |
| m_axi_*         | Output    | AXI-Lite master interface         |

## dma_engine.sv - DMA Controller

Bidirectional DMA between local RAM and host memory.

**Registers (offset from 0x0000):**
| Offset | Name       | Bits  | Description                              |
|--------|------------|-------|------------------------------------------|
| 0x00   | ctrl       | [2:0] | [0] start, [1] dir (0=H2C, 1=C2H), [2] irq_en |
| 0x08   | status     | [1:0] | [0] busy, [1] done (latched)             |
| 0x10   | host_addr  | 64    | Host memory physical address             |
| 0x18   | local_addr | 32    | Local RAM address                        |
| 0x20   | length     | 32    | Transfer size in bytes                   |

**H2C (Host to Card) Flow:**
```mermaid
sequenceDiagram
    Host->>DMA: Write descriptor + start
    loop Each chunk
        DMA->>Host: MRd TLP
        Host->>DMA: CplD (data)
        DMA->>RAM: Write data
    end
    DMA->>DMA: Set done_latch
```

**C2H (Card to Host) Flow:**
```mermaid
sequenceDiagram
    Host->>DMA: Write descriptor + start
    loop Each chunk
        DMA->>RAM: Read data
        DMA->>Host: MWr TLP (data)
    end
    DMA->>DMA: Set done_latch
```

**Done Latch Fix:**
The `done` flag is latched and only clears when host reads the status register. This fixes a race condition where `done` was only asserted for one cycle.

## axi_ram.sv - Local SRAM

4KB synchronous RAM using M20K inference.

**Features:**
- 64-bit data width
- Single-port (alternates read/write)
- 512 x 64-bit = 4KB capacity
- Infers to M20K blocks on Agilex

## pcie_sniffer.sv - PCIe Trace

Captures TLPs at the R-Tile interface.

**Trace Entry (64 bytes):**
```
Offset  Content
──────────────────
0x00    Header DW0-DW3 (128 bits)
0x10    Data (256 bits)
0x30    Timestamp[32:0] | Direction[0]
```

**Registers (offset from 0x2000):**
| Offset | Name        | Description                           |
|--------|-------------|---------------------------------------|
| 0x00   | status      | [0] running, [16] triggered, [17] full|
| 0x04   | control     | [0] start, [1] stop, [2] clear        |
| 0x08   | mode        | Capture mode (continuous/triggered)   |
| 0x10   | write_ptr   | Current write position                |
| 0x14   | entry_count | Entries captured                      |
| 0x18   | rx_count    | Total RX TLPs seen                    |
| 0x1C   | tx_count    | Total TX TLPs seen                    |
| 0x40   | last_rx_*   | Last received TLP (header + data)     |
| 0x80   | last_tx_*   | Last transmitted TLP                  |
| 0x100+ | trace[]     | Trace buffer (32 entries × 64 bytes)  |

## axi_sniffer.sv - AXI Trace

Captures AXI transactions. Used for both slave (BAR access) and master (DMA) interfaces.

**Trace Entry (32 bytes):**
```
Offset  Content
──────────────────
0x00    Address (32 bits)
0x08    Data (64 bits)
0x10    Timestamp (32 bits)
0x18    Meta: channel[9], phase[11:10], strb/resp[7:0]
```

**Channel/Phase Encoding:**
| Channel | Phase | Meaning          |
|---------|-------|------------------|
| 0 (W)   | 0     | AW (write addr)  |
| 0 (W)   | 1     | W (write data)   |
| 0 (W)   | 2     | B (write resp)   |
| 1 (R)   | 0     | AR (read addr)   |
| 1 (R)   | 2     | R (read data)    |

## rtile_crdt.sv - Credit Manager

Manages PCIe credit flow for R-Tile.

**Credits tracked:**
- Posted headers (PH)
- Posted data (PD)
- Non-posted headers (NPH)
- Non-posted data (NPD)
- Completion headers (CPLH)
- Completion data (CPLD)

## rtile_pkg.sv - Package

Defines types and constants:
- TLP type encodings
- Header field positions
- AXI response codes
