# Performance Analysis

Performance measurements, analysis, and optimization roadmap for the PCIe-AXI bridge.

## Current Configuration

| Parameter | Value |
|-----------|-------|
| PCIe Generation | Gen5 x16 |
| Link Speed | 64 GT/s (~63 GB/s theoretical) |
| Clock Frequency | 500 MHz (2 ns/cycle) |
| AXI Data Width | 64-bit |
| TLP Size | 32 bytes (8 DW) |
| AXI Burst Length | 4 beats |
| Outstanding Transactions | 1 |

## Hardware Measurements (Agilex 7 @ 500 MHz)

**Measurement methodology:**
- Wall clock times measured with `clock_gettime(CLOCK_MONOTONIC)` on host, averaged over 1000 iterations
- FPGA internal times from sniffer timestamp deltas (500 MHz clock = 2 ns resolution)
- DMA times include descriptor setup, transfer, and completion polling

### Host → FPGA (BAR MMIO, DMA H2C)

| Metric | Value | Notes |
|--------|-------|-------|
| BAR MMIO write | ~400-500 ns | Posted write, no completion |
| BAR MMIO read (round-trip) | ~850-900 ns | Includes CplD return |
| DMA H2C (64B) | ~11 μs | Host memory → FPGA RAM |

### FPGA → Host (DMA C2H, Memory Read)

| Metric | Value | Notes |
|--------|-------|-------|
| DMA C2H (256B) | ~1.5 μs | FPGA RAM → Host memory |
| DMA read from host memory | ~3-4 μs | FPGA initiates MRd |

### FPGA Internal (from sniffer timestamps)

| Metric | Value | Notes |
|--------|-------|-------|
| MRd → CplD | 10 ns (5 cycles) | PCIe bridge processing |
| AXI write (W→B) | ~2 ns (1 cycle) | RAM write response |
| AXI read (AR→R) | ~4 ns (2 cycles) | RAM read response |

## Efficiency Analysis

**Current TLP Efficiency (32-byte payload):**
```
TLP overhead: ~20 bytes (header + DLLP + framing)
Payload: 32 bytes
Efficiency: 32 / (32 + 20) = 61.5%
```

**Why utilization is low:**
1. Single outstanding transaction (waiting for each completion)
2. Small TLP size (32 bytes)
3. 64-bit AXI vs 512-bit AVST native interface

## Optimization Roadmap

### Phase 1: Larger TLPs (Easy)
Increase TLP payload from 32B to 128B or 256B.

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
Issue multiple MRd requests before waiting for completions.

**Benefits:** Hide memory latency, 2-4x throughput improvement

**Changes required:**
- Tag pool management (8-16 tags)
- Completion reorder buffer
- Track bytes outstanding vs completion credits

### Phase 3: Wider Datapath (Hard)
Use native 512-bit AVST interface instead of 64-bit AXI.

**Benefits:** 8x more data per clock cycle

**Changes required:**
- Major RTL rewrite of pcie_axi_bridge
- Width conversion for 64-bit AXI peripherals
- Update all sniffers and testbenches

### Phase 4: Scatter-Gather DMA (Medium)
Descriptor-based transfers for zero-copy I/O.

**Benefits:** No intermediate copies, continuous streaming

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

### Build 0x0E Timing Failure

**Worst path:** `u_dma.u_h2c.m_host_araddr[17]` → `u_axi_master_sniffer.s_rdata[17]`

**Root cause:** AXI master sniffer with 256 entries created 1024-entry × 64-bit combinational read mux (6 logic levels, 3.6 ns data delay).

**Fix:** Changed to M20K block RAM with 2-cycle pipelined read.

## Test Commands

```bash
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
