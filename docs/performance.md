# Performance Analysis

This document tracks performance measurements, analysis, and optimization roadmap for the PCIe-AXI bridge.

## Current Configuration

| Parameter | Value |
|-----------|-------|
| PCIe Generation | Gen5 x16 |
| Link Speed | 64 GT/s (theoretical ~63 GB/s) |
| Clock Frequency | 500 MHz (2 ns/cycle) |
| AXI Data Width | 64-bit |
| TLP Size | 32 bytes (8 DW) |
| AXI Burst Length | 4 beats |
| Outstanding Transactions | 1 |

## Measurements

### Simulation Benchmarks (500 MHz)

| Metric | Cycles | Time | Throughput |
|--------|--------|------|------------|
| Read latency (MRd→CplD) | 4 | 8 ns | - |
| Write latency (MWr→B) | 11 | 22 ns | - |
| Sequential read bandwidth | 160 | 320 ns (32B) | 0.80 GB/s |
| Sequential write bandwidth | 146 | 292 ns (32B) | 0.88 GB/s |

### Hardware Measurements (Agilex 7 @ 500 MHz)

| Metric | Direction | Value | Notes |
|--------|-----------|-------|-------|
| BAR MMIO read (wall clock) | Host→FPGA→Host | ~850-900 ns | Includes PCIe round-trip |
| FPGA internal (MRd→CplD) | - | 10 ns (5 cycles) | From sniffer timestamps |
| AXI write (W→B) | - | ~2 ns (1 cycle) | |
| AXI read (AR→R) | - | ~4 ns (2 cycles) | |
| DMA H2C (64B) | Host→FPGA | ~11 μs | |
| DMA C2H (256B) | FPGA→Host | ~1.5 μs | |
| DMA read from host | FPGA→Host→FPGA | ~3-4 μs | Memory fetch |

### Efficiency Analysis

**Current TLP Efficiency (32-byte payload):**
```
TLP overhead: ~20 bytes (header + DLLP + framing)
Payload: 32 bytes
Efficiency: 32 / (32 + 20) = 61.5%
```

**Theoretical vs Measured:**
```
PCIe Gen5 x16 theoretical: 63 GB/s
Current measured (sim): ~0.84 GB/s average
Utilization: ~1.3%
```

The low utilization is expected because:
1. Single outstanding transaction (waiting for each completion)
2. Small TLP size (32 bytes)
3. 64-bit AXI vs 512-bit AVST native interface

## Optimization Roadmap

### Phase 1: Larger TLPs (Easy)
**Goal:** Increase TLP payload from 32B to 128B or 256B

| TLP Size | Beats | Efficiency | Expected Improvement |
|----------|-------|------------|---------------------|
| 32B | 4 | 61.5% | Baseline |
| 64B | 8 | 76.2% | ~1.2x |
| 128B | 16 | 86.5% | ~1.4x |
| 256B | 32 | 92.7% | ~1.5x |

**Changes required:**
- `dma_engine.sv`: Increase DEFAULT_BURST_LEN
- `sim_server.cpp`: Handle larger CplD payloads
- Verify R-Tile Max Payload Size setting

### Phase 2: Multiple Outstanding Transactions (Medium)
**Goal:** Issue multiple MRd requests before waiting for completions

**Benefits:**
- Hide memory latency
- Better PCIe link utilization
- Expected 2-4x throughput improvement

**Changes required:**
- Add tag pool management (8-16 tags)
- Completion reorder buffer
- Track bytes outstanding vs completion credits

### Phase 3: Wider Datapath (Hard)
**Goal:** Use native 512-bit AVST interface

**Benefits:**
- 8x more data per clock cycle
- Match R-Tile native width
- Expected 4-8x throughput improvement

**Changes required:**
- Major RTL rewrite of pcie_axi_bridge
- Width conversion for 64-bit AXI peripherals
- Update all sniffers and testbenches

### Phase 4: Scatter-Gather DMA (Medium)
**Goal:** Descriptor-based transfers for zero-copy I/O

**Benefits:**
- No intermediate copies
- Continuous streaming
- Better CPU utilization

**Changes required:**
- Descriptor ring in BAR memory
- Descriptor fetch engine
- Completion writeback

## Timing Analysis History

| Build | Revision | Setup Slack | Notes |
|-------|----------|-------------|-------|
| 0x0D | 9e183aa | - | Baseline |
| 0x0E | b6a816b | -1.621 ns | Expanded sniffers (256 entries) caused timing failure |
| 0x0F | b2bf013 | TBD | Block RAM fix for sniffer read path |

### Build 0x0E Timing Failure Analysis

**Worst path:** `u_dma.u_h2c.m_host_araddr[17]` → `u_axi_master_sniffer.s_rdata[17]`

**Root cause:** AXI master sniffer with 256 entries created 1024-entry × 64-bit combinational read mux (6 logic levels, 3.6 ns data delay).

**Fix:** Changed to M20K block RAM with 2-cycle pipelined read:
- Added `(* ramstyle = "M20K" *)` attribute
- State machine: RD_IDLE → RD_RAM_WAIT → RD_VALID
- Synchronous read address registration

## Test Commands

```bash
# Simulation benchmarks
cd tb && ./run_tests.sh bench

# Hardware latency test
sudo ./dump_debug 0000:b1:00.0 latency

# DMA throughput test
sudo ./dma_test 0000:b1:00.0 h2c 256
sudo ./dma_test 0000:b1:00.0 c2h 256

# Capture and analyze traces
sudo ./dump_debug 0000:b1:00.0 start
sudo ./dma_test 0000:b1:00.0 c2h 64
sudo ./dump_debug 0000:b1:00.0 dma 20
```

## References

- [Intel R-Tile Avalon Streaming Interface](https://www.intel.com/content/www/us/en/docs/programmable/683501/)
- [PCIe Base Specification 5.0](https://pcisig.com/specifications)
- [AXI4 Protocol Specification](https://developer.arm.com/documentation/ihi0022/latest)
