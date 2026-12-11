# Simulation

## Overview

The project includes a Verilator-based simulation environment with a co-simulation server that allows host tools to interact with the RTL simulation.

## Directory Structure

```
tb/
├── run.sh              # Main test runner (integration tests)
├── run_bridge.sh       # Bridge unit test
├── run_sniffer.sh      # Sniffer unit test
├── run_tests.sh        # Regression and benchmark suite
├── tb_rtile.cpp        # Integration testbench (13 tests)
├── tb_pcie_axi_bridge.cpp  # Bridge unit testbench
├── tb_pcie_sniffer.cpp     # Sniffer unit testbench
├── sim_server.cpp      # Co-simulation server
├── test_regression.cpp # Regression tests
├── test_benchmark.cpp  # Performance benchmarks
└── test_framework.h    # Test utilities
```

## Running Tests

### Integration Tests (tb_rtile)

```bash
cd tb
module load verilator/5.024  # If using modules
./run.sh
```

Runs 13 tests including:
- RAM write/read
- DMA C2H and H2C
- Multi-CplD reads (up to 256 bytes)
- MSI-X interrupt

### Unit Tests

```bash
./run_bridge.sh   # Bridge-specific tests
./run_sniffer.sh  # Sniffer-specific tests (6 tests)
```

### Regression Suite

```bash
./run_tests.sh regress   # 7 regression tests
./run_tests.sh bench     # Performance benchmarks
./run_tests.sh           # Both
```

## Co-Simulation Server

The `sim_server` enables host tools to interact with the running simulation over a Unix socket.

### Architecture

```
┌─────────────────┐     Unix Socket      ┌─────────────────┐
│   Host Tool     │◄───────────────────►│   sim_server    │
│  (dump_debug)   │   localhost:5555     │   (Verilator)   │
└─────────────────┘                      └────────┬────────┘
                                                  │
                                         ┌────────▼────────┐
                                         │   RTL Design    │
                                         │   (top.sv)      │
                                         └─────────────────┘
```

### Building and Running

```bash
cd tb
./run.sh sim_server   # Build and start server
```

In another terminal:
```bash
cd host
./dump_debug sim test      # Connect as client
./dma_test sim h2c 64
```

### Protocol

Defined in `lib/sim_protocol.h`:

| Command        | Code | Description                    |
|----------------|------|--------------------------------|
| SIM_CMD_READ   | 1    | Read 64 bits from BAR offset   |
| SIM_CMD_WRITE  | 2    | Write 64 bits to BAR offset    |
| SIM_CMD_RESET  | 3    | Reset simulation               |
| SIM_CMD_STATUS | 4    | Get simulation status          |
| SIM_CMD_EXIT   | 5    | Terminate simulation           |
| SIM_CMD_DMA_MAP| 6    | Map DMA region                 |
| SIM_CMD_DMA_UNMAP| 7  | Unmap DMA region               |
| SIM_CMD_DMA_READ | 8  | Read from DMA region           |
| SIM_CMD_DMA_WRITE| 9  | Write to DMA region            |

### Request/Response Format

```cpp
struct SimRequest {
    uint32_t cmd;
    uint32_t offset;
    uint64_t data;
    uint32_t reserved[4];
};

struct SimResponse {
    uint32_t status;  // SIM_OK or SIM_ERROR
    uint64_t data;
};
```

## Testbench Details

### tb_rtile.cpp - Integration Tests

Creates TLPs manually and verifies responses:

```cpp
// Example: Send MRd TLP, verify CplD response
send_mrd(addr, length, tag);
wait_for_cpld(tag, expected_data);
```

**Test List:**
1. RAM write/read (single 64-bit)
2. RAM multiple addresses
3. Debug register read
4. DMA C2H
5. DMA H2C
6. Multi-DW BAR read (16 bytes)
7. Multi-CplD read (64 bytes)
8. Large multi-CplD read (256 bytes)
9. Odd-length read (10 DW)
10. DMA with MSI-X

### test_framework.h - Utilities

```cpp
// Cycle counter for performance measurement
uint64_t start = get_cycle_count();
// ... operation ...
uint64_t latency = get_cycle_count() - start;

// TLP construction helpers
auto tlp = make_mrd_tlp(addr, length, tag, requester_id);
auto tlp = make_mwr_tlp(addr, data, length, requester_id);
auto tlp = make_cpld_tlp(tag, data, byte_count, completer_id);
```

## Benchmark Results (Simulation)

From `test_benchmark.cpp`:

| Metric           | Value        | Notes                |
|------------------|--------------|----------------------|
| Read latency     | 5 cycles     | MRd to CplD          |
| Write roundtrip  | 12 cycles    | MWr to B response    |
| Seq read BW      | 0.67 GB/s    | Simulation limited   |
| Seq write BW     | 1.11 GB/s    | Simulation limited   |

Note: Simulation bandwidth is limited by Verilator performance, not design capability.

## Debugging Tips

### Waveform Dump

Add to testbench:
```cpp
Verilated::traceEverOn(true);
VerilatedVcdC* tfp = new VerilatedVcdC;
top->trace(tfp, 99);
tfp->open("trace.vcd");
```

### Verbose Mode

Set environment variable:
```bash
SIM_VERBOSE=1 ./run.sh
```

### Common Issues

1. **Simulation hangs**: Usually DMA waiting for CplD. Check credit flow.
2. **Wrong data**: Check endianness in TLP construction.
3. **Missing CplD**: Verify Completer ID is captured during enumeration.
