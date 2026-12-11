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
            SNIFF[Sniffers]
        end
    end

    CPU <-->|BAR Access| RTILE
    MEM <-->|DMA| RTILE
    RTILE <--> BRIDGE
    BRIDGE <--> DMA
    BRIDGE <--> RAM
    BRIDGE <--> SNIFF
    DMA <--> RAM
```

## Memory Map (BAR0)

| Address         | Region            | Description                      |
|-----------------|-------------------|----------------------------------|
| 0x0000 - 0x0FFF | DMA Engine        | Control, status, descriptors     |
| 0x1000 - 0x1FFF | Local RAM         | 4KB SRAM                         |
| 0x2000 - 0x2FFF | PCIe Sniffer      | 32-entry TLP trace               |
| 0x3000 - 0x37FF | AXI Slave Sniffer | 64-entry BAR access trace        |
| 0x3800 - 0x3FFF | AXI Master Sniffer| 64-entry DMA trace               |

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
