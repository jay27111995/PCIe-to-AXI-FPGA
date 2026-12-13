# Architecture

## System Overview

```mermaid
flowchart LR
    subgraph Host
        CPU[Host CPU]
        MEM[Host Memory]
    end

    subgraph FPGA[Agilex 7 FPGA]
        RTILE[R-Tile<br/>PCIe Gen5 x16]
        BRIDGE[pcie_axi_bridge]
        
        subgraph Peripherals
            DMA[DMA Engine]
            RAM[4KB RAM]
        end
        
        S1([PCIe Sniffer])
        S2([AXI Slave Sniffer])
        S3([AXI Master Sniffer])
    end

    CPU <-->|BAR Access| RTILE
    MEM <-->|DMA| RTILE
    RTILE <--> BRIDGE
    BRIDGE <--> DMA
    BRIDGE <--> RAM
    DMA <--> RAM
    
    RTILE -.-> S1
    BRIDGE -.-> S2
    DMA -.-> S3
```

**Sniffer tap points:**
- **PCIe Sniffer**: TLPs at R-Tile interface (host ↔ FPGA)
- **AXI Slave Sniffer**: BAR access transactions (bridge → peripherals)
- **AXI Master Sniffer**: DMA transactions (DMA engine → host memory)

## Memory Map (BAR0)

| Address         | Region            | Description                      |
|-----------------|-------------------|----------------------------------|
| 0x0000 - 0x0FFF | DMA Engine        | Control, status, descriptors     |
| 0x1000 - 0x1FFF | Local RAM         | 4KB SRAM                         |
| 0x2000 - 0x3FFF | PCIe Sniffer      | 128-entry TLP trace              |
| 0x4000 - 0x5FFF | AXI Slave Sniffer | 128-entry BAR access trace       |
| 0x6000 - 0x7FFF | AXI Master Sniffer| 256-entry DMA trace              |

## Key Specs

- **PCIe**: Gen5 x16 (64 GT/s, ~63 GB/s theoretical)
- **Clock**: 500 MHz (2ns period)
- **BAR Read Latency**: ~10ns (MRd → CplD)
- **AXI Data Width**: 64-bit

## Design Decisions

| Decision | Rationale |
|----------|-----------|
| Single-segment Avalon-ST | Simpler logic (R-Tile native is 4-segment) |
| Shared global timestamp | Trace correlation across all sniffers |
| Latched DMA done flag | Prevents race condition on status read |
