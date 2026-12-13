# RTL Modules

## Overview

```
rtl/
├── top.sv              # System top-level with address decoder
├── pcie_axi_bridge.sv  # PCIe TLP ↔ AXI conversion
├── dma_engine.sv       # Bidirectional DMA controller
├── axi_ram.sv          # 4KB SRAM (M20K inference)
├── pcie_sniffer.sv     # PCIe TLP trace capture (128 entries)
├── axi_sniffer.sv      # AXI transaction trace capture (128/256 entries)
├── rtile_crdt.sv       # R-Tile credit manager
└── rtile_pkg.sv        # Types and constants
```

## top.sv - System Top

Instantiates all modules and implements address decoding.

**Address Decoder:**
| Address Range   | Target             |
|-----------------|--------------------|
| 0x0000 - 0x0FFF | DMA Engine         |
| 0x1000 - 0x1FFF | Local RAM          |
| 0x2000 - 0x3FFF | PCIe Sniffer       |
| 0x4000 - 0x5FFF | AXI Slave Sniffer  |
| 0x6000 - 0x7FFF | AXI Master Sniffer |

**Global Timestamp:**
- 32-bit counter, increments every clock cycle
- Shared by all three sniffers for trace correlation

## pcie_axi_bridge.sv - PCIe-AXI Bridge

Converts PCIe TLPs to/from AXI transactions.

**Features:**
- TLP header parsing (MRd, MWr, CplD)
- Multi-CplD generation for large reads (up to 4KB, split into 32-byte chunks)
- Auto Completer ID capture from first enumeration TLP
- Multi-beat AXI burst support

## dma_engine.sv - DMA Controller

Bidirectional DMA between local RAM and host memory.

**Registers (offset from 0x0000):**
| Offset | Name       | Description                                       |
|--------|------------|---------------------------------------------------|
| 0x00   | ctrl       | [0] start, [1] dir (0=H2C, 1=C2H), [2] irq_en     |
| 0x08   | status     | [0] busy, [1] done (latched)                      |
| 0x10   | host_addr  | Host memory physical address (64-bit)             |
| 0x18   | local_addr | Local RAM address (32-bit)                        |
| 0x20   | length     | Transfer size in bytes                            |
| 0x28   | burst_len  | AXI burst length (beats per transaction)          |

**Transfer Flow:**
- **H2C** (Host→Card): DMA issues MRd → receives CplD → writes to local RAM
- **C2H** (Card→Host): DMA reads local RAM → issues MWr to host memory

## axi_ram.sv - Local SRAM

4KB synchronous RAM using M20K block RAM.

**Features:**
- 64-bit data width, 512 entries
- AXI4 burst support
- Infers to M20K blocks on Agilex

## pcie_sniffer.sv - PCIe Trace

Captures TLPs at the R-Tile interface. 128 entries.

**Registers (offset from 0x2000):**
| Offset | Name        | Description                            |
|--------|-------------|----------------------------------------|
| 0x00   | status      | [0] running, [16] triggered, [17] full |
| 0x04   | control     | [0] start, [1] stop, [2] clear         |
| 0x10   | write_ptr   | Current write position                 |
| 0x14   | entry_count | Entries captured                       |
| 0x18   | rx_count    | Total RX TLPs seen                     |
| 0x1C   | tx_count    | Total TX TLPs seen                     |
| 0x40   | last_rx_*   | Last received TLP (header + data)      |
| 0x80   | last_tx_*   | Last transmitted TLP                   |
| 0x100+ | trace[]     | Trace buffer                           |

## axi_sniffer.sv - AXI Trace

Captures AXI transactions with burst support. Uses M20K block RAM for storage.

Used for both:
- **AXI Slave Sniffer** (128 entries): BAR access transactions
- **AXI Master Sniffer** (256 entries): DMA transactions

**Trace Entry Format (32 bytes = 4 QWs):**
```
QW0: {24'b0, len[7:0], addr[31:0]}      - Address and burst length
QW1: data[63:0]                          - Write/read data
QW2: {beat_num[15:0], timestamp[31:0], 16'b0}
QW3: {48'b0, last, channel, phase[1:0], strb_resp[7:0]}
```

**Channel/Phase Encoding:**
| Channel | Phase | Meaning          |
|---------|-------|------------------|
| 0 (W)   | 0     | AW (write addr)  |
| 0 (W)   | 1     | W (write data)   |
| 0 (W)   | 2     | B (write resp)   |
| 1 (R)   | 0     | AR (read addr)   |
| 1 (R)   | 1     | R (read data)    |

## rtile_crdt.sv - Credit Manager

Manages PCIe credit flow for R-Tile (posted, non-posted, completion).

## rtile_pkg.sv - Package

Defines TLP type encodings, header field positions, and AXI response codes.
