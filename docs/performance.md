# Performance Analysis

Performance measurements, analysis, and optimization roadmap for the PCIe-AXI bridge.

## Current Configuration

| Parameter | Value |
|-----------|-------|
| PCIe Generation | Gen5 x16 |
| Link Speed | 64 GT/s (~63 GB/s theoretical) |
| Clock Frequency | 500 MHz (2 ns/cycle) |
| AXI Data Width | 64-bit |
| Max Payload Size | 32 bytes (8 DW) |
| Max Read Request Size | 32 bytes (8 DW) |
| Outstanding Transactions | 1 |

**Reference:** Intel R-Tile Performance Design Example achieves ~59 GB/s read/write on Gen5 x16.

## Measurement Methodology

### Throughput (GB/s)
Standard PCIe throughput measurement:
1. Configure transfer size and outstanding transaction count
2. Start timer, initiate N transfers
3. Wait for all completions
4. Calculate: `throughput = (N × transfer_size) / elapsed_time`

Measure separately for:
- **Write throughput**: Posted MWr transactions (no completion)
- **Read throughput**: MRd + CplD round-trip
- **Bidirectional**: Simultaneous read + write

### Latency
- **Host-side**: `clock_gettime(CLOCK_MONOTONIC)` before/after MMIO access, averaged over 1000+ iterations
- **FPGA-side**: Sniffer timestamp delta between RX TLP and TX response (2 ns resolution at 500 MHz)

### DMA Transfer Time
Wall clock from DMA start command to completion status, includes:
- Descriptor setup
- PCIe transaction(s)
- Completion polling overhead

## Hardware Measurements

### Design v1 (Build 0x0D, commit 9e183aa)

**Design characteristics:**
- Single-beat TLPs (8 bytes per TLP)
- 1 outstanding transaction
- 32/64 entry sniffers

**Platform:** Agilex 7 FPGA @ 500 MHz  
**Host:** Intel Xeon Gold 6336Y @ 2.40GHz, 4TB RAM, Ice Lake PCIe Root Port

### Latency

| Metric | Access Size | Value | Method | Description |
|--------|-------------|-------|--------|-------------|
| BAR MMIO read | 8 bytes | ~850-900 ns | Host wall clock | Host issues MRd (2 DW), waits for CplD |
| BAR MMIO write | 8 bytes | ~400-500 ns | Host wall clock | Host issues MWr (2 DW), posted |
| FPGA bridge latency | 8 bytes | 10 ns (5 cycles) | Sniffer timestamps | RX MRd from host → TX CplD to host |
| AXI slave write | 8 bytes | ~2 ns (1 cycle) | Sniffer timestamps | Bridge → RAM: W handshake → B response |
| AXI slave read | 8 bytes | ~4 ns (2 cycles) | Sniffer timestamps | Bridge → RAM: AR handshake → R data |

### DMA Transfer Time

| Transfer | Size | Time | Method | Description |
|----------|------|------|--------|-------------|
| H2C | 64B | ~11 μs | Host wall clock | Host memory → FPGA RAM (FPGA issues MRd to host, receives CplD) |
| C2H | 256B | ~1.5 μs | Host wall clock | FPGA RAM → Host memory (FPGA issues MWr to host) |
| Host memory fetch | 8B | ~3-4 μs | Sniffer | FPGA TX MRd → RX CplD (memory read latency) |

### Throughput

**TODO:** Implement sustained throughput measurement with:
- Varying payload sizes (32B, 64B, 128B, 256B)
- Multiple outstanding transactions
- Separate read/write/bidirectional tests

## Efficiency Analysis

**Current TLP Efficiency (32-byte payload):**
```
TLP overhead: ~20 bytes (header + DLLP + framing)
Payload: 32 bytes
Efficiency: 32 / (32 + 20) = 61.5%
```

**Bottlenecks:**
1. Single outstanding transaction (waiting for each completion)
2. Small payload size (32 bytes vs 256B max)
3. 64-bit AXI vs 512-bit AVST native interface

## Optimization Roadmap

### Phase 1: Larger Payloads (Easy)
Increase Max Payload Size from 32B to 128B or 256B.

| Payload | Beats | Efficiency | Expected Gain |
|---------|-------|------------|---------------|
| 32B | 4 | 61.5% | Baseline |
| 64B | 8 | 76.2% | ~1.2x |
| 128B | 16 | 86.5% | ~1.4x |
| 256B | 32 | 92.7% | ~1.5x |

### Phase 2: Multiple Outstanding (Medium)
Issue multiple MRd requests before waiting for completions.

**Expected gain:** 2-4x throughput by hiding memory latency

### Phase 3: Wider Datapath (Hard)
Use native 512-bit AVST interface instead of 64-bit AXI.

**Expected gain:** Up to 8x by matching R-Tile native width

### Phase 4: Scatter-Gather DMA (Medium)
Descriptor-based transfers for zero-copy I/O.

## Timing Analysis History

| Build | Revision | Setup Slack | Notes |
|-------|----------|-------------|-------|
| 0x0D | 9e183aa | - | Baseline |
| 0x0E | b6a816b | -1.621 ns | Expanded sniffers caused timing failure |
| 0x0F | b2bf013 | TBD | Block RAM fix |

## Test Commands

```bash
# Latency test
sudo ./dump_debug 0000:b1:00.0 latency

# DMA transfer test
sudo ./dma_test 0000:b1:00.0 h2c 256
sudo ./dma_test 0000:b1:00.0 c2h 256

# Capture sniffer traces
sudo ./dump_debug 0000:b1:00.0 start
sudo ./dma_test 0000:b1:00.0 c2h 64
sudo ./dump_debug 0000:b1:00.0 dma 20
```
