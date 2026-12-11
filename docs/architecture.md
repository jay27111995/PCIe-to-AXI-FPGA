# Architecture

## System Overview

```mermaid
flowchart TB
    subgraph Host["Host System"]
        CPU["Host CPU (Linux)"]
        HM["Host Memory"]
        Tools["Host Tools<br/>dump_debug, dma_test, bw_test"]
    end

    subgraph FPGA["Agilex 7 FPGA"]
        subgraph RTile["R-Tile PCIe IP"]
            PCIE["PCIe Gen5 x16<br/>64 GT/s"]
        end

        subgraph Bridge["pcie_axi_bridge"]
            TLP["TLP Parser/<br/>Generator"]
        end

        subgraph Decoder["Address Decoder (top.sv)"]
            direction LR
            D0["0x0xxx"] --> DMA
            D1["0x1xxx"] --> RAM
            D2["0x2xxx"] --> PS
            D3["0x3xxx"] --> AS
            D4["0x38xx"] --> AM
        end

        DMA["DMA Engine<br/>0x0000-0x0FFF"]
        RAM["Local RAM<br/>4KB SRAM<br/>0x1000-0x1FFF"]
        PS["PCIe Sniffer<br/>32 entries<br/>0x2000-0x2FFF"]
        AS["AXI Slave Sniffer<br/>64 entries<br/>0x3000-0x37FF"]
        AM["AXI Master Sniffer<br/>64 entries<br/>0x3800-0x3FFF"]
    end

    CPU <--> |VFIO| Tools
    Tools <--> |"PCIe Gen5 x16"| PCIE
    PCIE <--> |"Avalon-ST<br/>4-segment"| TLP
    TLP <--> |"AXI-Lite<br/>64-bit"| Decoder

    DMA <--> |"MRd/MWr TLPs"| PCIE
    DMA --> |DMA Access| RAM
    HM <--> |"DMA"| DMA
```

## Data Flow

### BAR Access (Host → FPGA → Host)

```mermaid
sequenceDiagram
    participant Host
    participant RTile as R-Tile
    participant Bridge as pcie_axi_bridge
    participant RAM as Local RAM

    Host->>RTile: MMIO Read (BAR0 + 0x1000)
    RTile->>Bridge: MRd TLP (addr, tag, len)
    Bridge->>RAM: AXI AR (araddr, arvalid)
    RAM->>Bridge: AXI R (rdata, rvalid, OKAY)
    Bridge->>RTile: CplD TLP (tag, data)
    RTile->>Host: Read completion
    
    Note over Host,RAM: Total latency: ~10ns (5 cycles @ 500MHz)
```

### DMA Transfer (H2C: Host → Card)

```mermaid
sequenceDiagram
    participant Host
    participant DMA as DMA Engine
    participant RTile as R-Tile
    participant RAM as Local RAM

    Host->>DMA: Write descriptor (host_addr, local_addr, len)
    Host->>DMA: Write ctrl[0]=1 (start, dir=H2C)
    
    loop For each 64-byte chunk
        DMA->>RTile: MRd TLP (host_addr)
        RTile->>Host: Memory Read
        Host->>RTile: CplD (data)
        RTile->>DMA: Completion data
        DMA->>RAM: AXI Write (local_addr, data)
    end
    
    DMA->>DMA: Set done_latch
    Host->>DMA: Read status (clears done_latch)
```

### DMA Transfer (C2H: Card → Host)

```mermaid
sequenceDiagram
    participant Host
    participant DMA as DMA Engine
    participant RTile as R-Tile
    participant RAM as Local RAM

    Host->>DMA: Write descriptor (host_addr, local_addr, len)
    Host->>DMA: Write ctrl=0x3 (start, dir=C2H)
    
    loop For each 64-byte chunk
        DMA->>RAM: AXI Read (local_addr)
        RAM->>DMA: Read data
        DMA->>RTile: MWr TLP (host_addr, data)
        RTile->>Host: Memory Write
    end
    
    DMA->>DMA: Set done_latch
    Host->>DMA: Read status (clears done_latch)
```

## Memory Map (BAR0)

```mermaid
block-beta
    columns 1
    
    block:BAR0["BAR0 (64KB addressable, 16KB used)"]
        columns 4
        DMA["DMA Engine<br/>0x0000-0x0FFF<br/>4KB"]:1
        RAM["Local RAM<br/>0x1000-0x1FFF<br/>4KB"]:1
        PCIE_SNIFF["PCIe Sniffer<br/>0x2000-0x2FFF<br/>4KB"]:1
        block:AXI_SNIFF:1
            AXI_SLV["AXI Slave<br/>0x3000-0x37FF<br/>2KB"]
            AXI_MST["AXI Master<br/>0x3800-0x3FFF<br/>2KB"]
        end
    end
```

| Address Range   | Size  | Region            | Description                      |
|-----------------|-------|-------------------|----------------------------------|
| 0x0000 - 0x0FFF | 4KB   | DMA Engine        | Control, status, descriptors     |
| 0x1000 - 0x1FFF | 4KB   | Local RAM         | SRAM accessible by host and DMA  |
| 0x2000 - 0x2FFF | 4KB   | PCIe Sniffer      | 32-entry TLP trace buffer        |
| 0x3000 - 0x37FF | 2KB   | AXI Slave Sniffer | 64-entry BAR access trace        |
| 0x3800 - 0x3FFF | 2KB   | AXI Master Sniffer| 64-entry DMA transaction trace   |

## Module Hierarchy

```mermaid
flowchart TD
    TOP["top.sv<br/>System Top"]
    
    TOP --> BRIDGE["pcie_axi_bridge.sv<br/>TLP ↔ AXI"]
    TOP --> DMA["dma_engine.sv<br/>DMA Controller"]
    TOP --> RAM["axi_ram.sv<br/>4KB SRAM"]
    TOP --> PS["pcie_sniffer.sv<br/>TLP Trace"]
    TOP --> AS1["axi_sniffer.sv<br/>AXI Slave Trace"]
    TOP --> AS2["axi_sniffer.sv<br/>AXI Master Trace"]
    TOP --> CRDT["rtile_crdt.sv<br/>Credit Manager"]
    
    BRIDGE --> PKG["rtile_pkg.sv<br/>Types & Constants"]
    DMA --> PKG
    PS --> PKG
```

## Clock Domains

- **R-Tile core clock**: 500 MHz (required for Gen5 x16)
- **All RTL**: Single clock domain, synchronous to R-Tile core clock
- **Clock period**: 2ns

## Key Design Decisions

| Decision | Rationale |
|----------|-----------|
| Single-segment Avalon-ST | Simplifies downstream logic (R-Tile provides 4-segment) |
| 64-bit AXI data width | Matches host MMIO access width |
| Multi-CplD splitting | Handles large BAR reads (up to 4KB) automatically |
| Shared global timestamp | Enables trace correlation across all three sniffers |
| Latched DMA done flag | Fixes race condition - holds until host reads status |
| M20K inference for RAM | Efficient use of Agilex memory resources |
