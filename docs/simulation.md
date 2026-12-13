# Simulation

## Overview

The project uses Verilator for RTL simulation with two modes:
- **Standalone tests**: Direct testbench execution (tb_rtile.cpp)
- **Co-simulation**: Host tools connect to sim_server over Unix socket

## Running Tests

### Integration Tests

```bash
cd tb
module load verilator/5.024  # If using modules
./run.sh
```

Runs 13 tests:
1. RAM write/read
2. RAM multiple addresses
3. Debug register read
4. DMA C2H
5. DMA H2C
6. Multi-DW BAR read
7. Multi-CplD read (64 bytes)
8. Large multi-CplD read (256 bytes)
9. Odd-length read (10 DW)
10. DMA with MSI-X
11. PCIe Sniffer control
12. AXI Slave Sniffer
13. AXI Master Sniffer

### DMA Burst Tests

```bash
./run_dma_burst_test.sh
```

13 tests with varying burst lengths (1, 4, 8, 16 beats).

### Regression Suite

```bash
./run_tests.sh regress   # 7 regression tests
./run_tests.sh bench     # Performance benchmarks
./run_tests.sh           # Both
```

## Co-Simulation

The sim_server allows host tools to interact with the RTL simulation over a Unix socket.

```mermaid
flowchart LR
    subgraph Host
        TOOL[Host Tool<br/>dump_debug / dma_test]
    end
    
    subgraph Simulation
        SIM[sim_server<br/>Verilator]
        RTL[RTL Design<br/>top.sv]
    end
    
    TOOL <-->|Unix Socket<br/>/tmp/pcie_sim.sock| SIM
    SIM <--> RTL
```

### Running Co-Simulation

Terminal 1 - Start server:
```bash
cd tb
./build_sim_server.sh
./sim_server
```

Terminal 2 - Run host tools:
```bash
cd host
./dump_debug sim test
./dma_test sim h2c 64
./dump_debug sim dma 10
```

### Protocol

Defined in `lib/sim_protocol.h`:

| Command         | Description                    |
|-----------------|--------------------------------|
| SIM_CMD_READ    | Read 64 bits from BAR offset   |
| SIM_CMD_WRITE   | Write 64 bits to BAR offset    |
| SIM_CMD_DMA_MAP | Map DMA region                 |
| SIM_CMD_DMA_READ| Read from simulated host memory|
| SIM_CMD_DMA_WRITE| Write to simulated host memory|

## Directory Structure

```
tb/
├── run.sh                  # Integration test runner
├── run_dma_burst_test.sh   # DMA burst tests
├── run_tests.sh            # Regression + benchmarks
├── build_sim_server.sh     # Build co-sim server
├── tb_rtile.cpp            # Integration testbench
├── tb_dma_burst.cpp        # DMA burst testbench
├── sim_server.cpp          # Co-simulation server
├── test_regression.cpp     # Regression tests
└── test_benchmark.cpp      # Benchmarks
```

## Debugging

### Waveform Dump

Testbenches generate VCD files when tracing is enabled:
```bash
gtkwave pcie_axi_tb.vcd
```

### Verbose Mode

```bash
./sim_server -v   # Verbose output
```

### Common Issues

| Issue | Cause | Fix |
|-------|-------|-----|
| Simulation hangs | DMA waiting for CplD | Check credit flow in rtile_crdt.sv |
| Wrong data | Endianness mismatch | Check TLP data byte order |
| Socket connection refused | sim_server not running | Start sim_server first |
