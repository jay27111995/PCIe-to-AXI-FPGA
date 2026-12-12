# PCIe-to-AXI FPGA Bridge

Intel R-Tile PCIe Gen5 x16 to AXI bridge with DMA engine and debug sniffers for Agilex 7 FPGA.

## Features

- **PCIe Gen5 x16** via Intel R-Tile hard IP (64 GT/s, ~63 GB/s theoretical)
- **Bidirectional DMA** between host memory and FPGA local RAM
- **Variable-length BAR reads** up to 4KB with automatic multi-CplD splitting
- **Three debug sniffers** with shared timestamp for trace correlation:
  - PCIe Sniffer: Captures TLPs at host interface
  - AXI Slave Sniffer: Captures BAR access transactions
  - AXI Master Sniffer: Captures DMA transactions
- **Co-simulation framework** for RTL verification with host tools
- **Latency measurement** tools for performance analysis

## Quick Start

### Simulation

```bash
cd tb && ./run.sh           # Run all 13 integration tests
cd tb && ./run_tests.sh     # Run regression + benchmarks
```

### Hardware

```bash
# Build host tools
cd host && ./build.sh

# Run self-test (after FPGA programming)
sudo ./dump_debug 0000:b1:00.0 test

# Measure latencies
sudo ./dump_debug 0000:b1:00.0 latency

# Test DMA
sudo ./dma_test 0000:b1:00.0 h2c 64
```

## Documentation

| Document | Description |
|----------|-------------|
| [Architecture](docs/architecture.md) | System overview, data flow, memory map |
| [RTL Modules](docs/rtl-modules.md) | Detailed RTL module descriptions |
| [Host Tools](docs/host-tools.md) | Host tool usage and commands |
| [Simulation](docs/simulation.md) | Verilator testbench and co-simulation |
| [FPGA Build](docs/fpga-build.md) | Building and programming the FPGA |
| [Performance](docs/performance.md) | Measurements, analysis, optimization roadmap |

## Project Structure

```
├── rtl/                    # RTL source files
│   ├── top.sv              # System top with address decoder
│   ├── pcie_axi_bridge.sv  # PCIe TLP ↔ AXI conversion
│   ├── dma_engine.sv       # DMA controller
│   ├── axi_ram.sv          # 4KB local SRAM
│   ├── pcie_sniffer.sv     # PCIe trace capture
│   ├── axi_sniffer.sv      # AXI trace capture
│   └── ...
├── tb/                     # Testbenches
│   ├── tb_rtile.cpp        # Integration testbench
│   ├── sim_server.cpp      # Co-simulation server
│   └── ...
├── host/                   # Host tools
│   ├── lib/                # Shared library (VFIO, simulation)
│   ├── tools/              # Tool source files
│   └── build.sh
├── fpga/                   # Quartus project files
├── docs/                   # Documentation
└── README.md
```

## Memory Map (BAR0)

| Address       | Region            | Description                      |
|---------------|-------------------|----------------------------------|
| 0x0000-0x0FFF | DMA Engine        | Control, status, descriptors     |
| 0x1000-0x1FFF | Local RAM         | 4KB buffer (host + DMA access)   |
| 0x2000-0x3FFF | PCIe Sniffer      | 128-entry TLP trace              |
| 0x4000-0x5FFF | AXI Slave Sniffer | 128-entry BAR access trace       |
| 0x6000-0x7FFF | AXI Master Sniffer| 256-entry DMA trace              |

## Example: Trace a BAR Read

```bash
$ sudo ./dump_debug 0000:b1:00.0 test_rw

=== PCIe Trace (6 entries) ===
  #  | Dir | Time (ns) |  Delta | Type | Len | Details
-----+-----+-----------+--------+------+-----+----------------------------------
   2 | RX  |      1130 |   +508 | MWr  |   2 | addr=0x..801000 data: cafebabe
   3 | RX  |      1328 |   +706 | MRd  |   2 | addr=0x..801000 tag=0x00
   4 | TX  |      1338 |   +716 | CplD |   2 | tag=0x00 bc=8
     |     |           |        |      |     | data: 00000000cafebabe

=== AXI Slave Trace ===
  #  | Ch  | Phase | Time (ns) |  Delta | Address    | Data               | Resp
-----+-----+-------+-----------+--------+------------+--------------------+------
   5 | AR/R |  AR  |      1330 |   +704 | 0xff801000 | ...                | -
   6 | AR/R | Rdat |      1334 |   +708 | ...        | 0x00000000cafebabe | OKAY
```

**MRd → CplD: 10ns latency** (5 cycles @ 500MHz)

## Test Results

### Simulation
| Test Suite | Result |
|------------|--------|
| Integration tests (`tb/run.sh`) | 13/13 PASS |
| Regression tests (`tb/run_tests.sh`) | 7/7 PASS |

### Simulation Benchmarks (500 MHz)
| Metric | Value |
|--------|-------|
| Read latency | 10 ns (5 cycles) |
| Write latency | 24 ns (12 cycles) |
| Read bandwidth | ~0.67 GB/s |
| Write bandwidth | ~1.11 GB/s |

### Hardware Measurements (Agilex 7 @ 500 MHz)
| Measurement | Direction | Value |
|-------------|-----------|-------|
| BAR MMIO read (wall clock) | Host→FPGA→Host | ~850-900 ns |
| FPGA internal (MRd→CplD) | Host→FPGA | 10 ns (5 cycles) |
| AXI write (W→B) | Host→FPGA | ~2 ns (1 cycle) |
| AXI read (AR→R) | Host→FPGA | ~4 ns (2 cycles) |
| DMA read from host | FPGA→Host→FPGA | ~3-4 μs |
| DMA H2C transfer (64B) | Host→FPGA | ~11 μs |
| DMA C2H transfer (256B) | FPGA→Host | ~1.5 μs |

## TODO

- [ ] **Fix bw_test PCIe hang** - Rapid BAR accesses cause link freeze. Likely RTL flow control or credit handling issue in pcie_axi_bridge.sv
- [ ] **AXI sniffer in tight loops** - Sniffer doesn't capture reliably during rapid operations (works in test_rw, fails in latency loop)
- [ ] **DMA interrupt support** - MSI-X infrastructure exists but not fully tested on hardware
- [ ] **Larger DMA transfers** - Currently limited to 4KB RAM, could add scatter-gather for bigger transfers

## License

MIT

## Acknowledgments

This project was developed with assistance from AI (Claude/Kiro). The code, architecture, and documentation were created through human-AI collaboration.
