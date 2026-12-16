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

## Test Platform

All hardware measurements below use the same setup unless a version says
otherwise.

| | |
|---|---|
| FPGA | Intel Agilex 7, R-Tile PCIe hard IP, core clock 500 MHz |
| Host CPU | Intel Xeon Gold 6336Y @ 2.40 GHz, 4 TB RAM |
| Root port | Ice Lake PCIe root port (0000:b0:02.0), endpoint 0000:b1:00.0 |
| OS / access | Linux, vfio-pci (IOMMU enabled) |
| Link | `LnkCap 32GT/s x16`, `LnkSta 16GT/s (downgraded) x16`: trains at Gen4, not Gen5 |
| Root complex limits | MaxPayload 512 B, MaxReadReq 512 B (the design only uses 32 B TLPs) |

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
Polling the done bit is not a usable completion time (each poll is a ~0.8 us
BAR read, and C2H "done" only means the writes were issued). From v3 the
transfer is completed by MSI-X vector 0 (`dma_test h2c_irq | c2h_irq | irq`):
- **Host wall clock**: `CLOCK_MONOTONIC` from the start write to the MSI-X
  eventfd firing (busy-polled). Includes the start write reaching the device
  and the interrupt reaching userspace (interrupt remapping, kernel vfio
  handler, eventfd).
- **FPGA-side** (`dma_test irq_trace`): PCIe sniffer, start MWr RX ->
  MSI-X MWr TX, in the same process (vfio resets the function on open,
  which clears the sniffer).
- For C2H the MSI-X follows the data MWrs (posted ordering); the tool checks
  that the data is in host memory when the interrupt arrives.

## Hardware Measurements

### Design v1 (Build 0x0D, commit 9e183aa)

**Design characteristics:**
- Single-beat TLPs (8 bytes per TLP)
- 1 outstanding transaction
- 32/64 entry sniffers

#### Latency

| Metric | Access Size | Value | Method | Description |
|--------|-------------|-------|--------|-------------|
| BAR MMIO read | 8 bytes | ~850-900 ns | Host wall clock | Host issues MRd (2 DW), waits for CplD |
| FPGA bridge latency | 8 bytes | 10 ns (5 cycles) | Sniffer timestamps | RX MRd from host → TX CplD to host |
| AXI slave write | 8 bytes | ~2 ns (1 cycle) | Sniffer timestamps | Bridge → RAM: W handshake → B response |
| AXI slave read | 8 bytes | ~4 ns (2 cycles) | Sniffer timestamps | Bridge → RAM: AR handshake → R data |

#### Host Memory Fetch

| Metric | Access Size | Value | Method | Description |
|--------|-------------|-------|--------|-------------|
| Host memory fetch | 8B | ~3-4 μs | Sniffer timestamps | FPGA TX MRd → RX CplD (memory read latency) |

- The first fetch likely includes an IOMMU IOTLB miss (page-table walk for the freshly mapped DMA buffer), so it is slower than later fetches.

### Design v2 (Build 0x19, commit 17977b9)

**Design characteristics:**
- Multi-beat TLPs (32 bytes per TLP), DMA burst engine (1-16 beats, default 8)
- 1 outstanding transaction
- Lossless 4-segment RX FIFO, TX readyLatency adapter, R-Tile credit init per Intel example
- Local RAM in M20K with synchronous read
- 128/128/256 entry sniffers (M20K)
- Timing: setup +0.043 ns, hold +0.012 ns, Fmax 511 MHz (500 MHz target)

**Measured:** 2026-12-14, 0 PCIe completion timeouts during all runs

#### Latency

| Metric | Access Size | Value | Method |
|--------|-------------|-------|--------|
| BAR MMIO read | 8 bytes | ~722-755 ns | `dump_debug latency`, host wall clock, steady state |
| FPGA bridge latency | 8 bytes | 12 ns (6 cycles) | Sniffer: RX MRd → TX CplD |
| AXI slave write | 8 bytes | 2 ns (1 cycle) | Sniffer: W → B |
| AXI slave read | 8 bytes | 6 ns (3 cycles) | Sniffer: AR → R |
| Host memory fetch, first | 32 bytes | ~2.3 us | Sniffer: TX MRd → RX CplD (`dma_test latency`) |
| Host memory fetch, next | 32 bytes | ~0.63 us | Same trace, following MRd → CplD |

#### DMA Functional Results

| Transfer | Size | Result |
|----------|------|--------|
| H2C | 8 / 64 / 256 / 1024 / 4096 B | PASS (data verified) |
| C2H | 8 / 64 / 256 / 1024 / 4096 B | PASS (data verified) |
| H2C 64 B x10, C2H 256 B x10 | repeated | 20/20 PASS |

Whole-transfer times are intentionally not reported: host wall clock includes status-polling
overhead (~0.7 us per poll), and C2H "done" only means the posted writes were issued.
See the host memory fetch latency above for the DMA read path.

#### Throughput (derived)

| Direction | Size | Throughput | Limit |
|-----------|------|------------|-------|
| H2C | 4 KB | ~50 MB/s (estimate) | 1 outstanding 32 B read, ~0.63 us round trip (sniffer) |

#### Notes
- The first BAR read after each tool start takes ~6.4 us (one-time; excluded above).
- The first host memory fetch likely includes an IOMMU IOTLB miss (page-table walk for the freshly mapped DMA buffer); later fetches hit the IOTLB.
- All DMA runs verify the data.

### Design v3 (Build 0x1B, commit fec3be3)

Same datapath as v2 plus MSI-X (vector 0 = DMA done), so only the DMA
completion measurements are new; everything else is as in v2.

**Measured:** 2026-12-16

#### DMA with MSI-X completion (host wall clock)

100 transfers per size and direction, all PASS, C2H data in host memory at
interrupt time, no extra messages.

| Size | H2C min / avg / max (us) | C2H min / avg / max (us) |
|------|--------------------------|--------------------------|
| 8 B | 4.16 / 4.90 / 23.89 | 3.74 / 4.77 / 78.71 |
| 64 B | 4.92 / 5.23 / 13.36 | 3.77 / 3.81 / 4.22 |
| 256 B | 10.60 / 11.64 / 27.53 | 5.83 / 6.01 / 13.88 |
| 1 KB | 25.36 / 25.74 / 29.58 | 4.94 / 5.00 / 5.40 |
| 4 KB | 90.08 / 91.49 / 102.83 | 6.53 / 6.87 / 10.43 |

#### FPGA time vs. time outside the FPGA (`dma_test irq_trace`)

Single traced transfer after a warm-up, from the PCIe sniffer:

| Transfer | FPGA: start MWr RX -> MSI-X TX | Host wall clock | Outside the FPGA |
|----------|-------------------------------|-----------------|------------------|
| H2C 64 B (2 MRd) | 1.76 us | 5.58 us | 3.82 us |
| H2C 256 B (8 MRd) | 5.49 us | 9.08 us | 3.59 us |
| C2H 64 B (2 MWr) | 0.086 us | 4.25 us | 4.17 us |
| C2H 256 B (8 MWr) | 0.290 us | 4.10 us | 3.81 us |

- About 3.6-4.2 us of every completion is outside the FPGA: the posted start
  write travelling to the device plus interrupt delivery to userspace. For C2H
  this is >90 % of the measured time; the FPGA sends the MSI-X 14 ns after the
  last data MWr.
- H2C is bounded by host memory reads: one 32 B MRd outstanding at a time,
  ~0.68 us per round trip (8 in 5.4 us), so 4 KB (128 reads) takes ~90 us.
- C2H data path: 8 x 32 B MWr in 226 ns (~1.1 GB/s at the TLP level).
- The host overhead varies between runs of the tool, not within one: the
  same `c2h_irq 256 100` gave min 3.83 us in one run and 5.21 us in the next,
  while the FPGA part is ~0.3 us. Likely interrupt CPU placement / idle
  states (not verified; check with IRQ affinity and CPU pinning).

### v1 vs v2 Comparison

| Metric | v1 (0x0D) | v2 (0x19) | Note |
|--------|-----------|-----------|------|
| BAR MMIO read | ~850-900 ns | ~722-755 ns | |
| FPGA bridge latency | 10 ns (5 cycles) | 12 ns (6 cycles) | +1 cycle, synchronous RAM read |
| AXI slave read | ~4 ns (2 cycles) | 6 ns (3 cycles) | +1 cycle, synchronous RAM read |
| AXI slave write | ~2 ns (1 cycle) | 2 ns (1 cycle) | |
| Host memory fetch | ~3-4 us | ~2.3 us first / ~0.63 us next | v1 did not separate first/next |
| DMA 1024 B / 4096 B | not measured | PASS / PASS | 0x17 (same R-Tile interface as v1): mismatch / host hang |
| Bytes per TLP | 8 | 32 | |

### Throughput

**TODO:** Implement sustained throughput measurement with:
- Varying payload sizes (32B, 64B, 128B, 256B)
- Multiple outstanding transactions
- Separate read/write/bidirectional tests

## Simulation Benchmarks

Verilator, 500 MHz, from `tb/run_tests.sh bench` (`test_benchmark.cpp`):
idealised testbench, no host or link latency.

| Metric | v1 (0x0D) | v2 (0x19) | v3 (0x1A/0x1B) |
|--------|-----------|-----------|----------------|
| Read latency | 10 ns (5 cycles) | 12 ns (6 cycles) | 12 ns (6 cycles) |
| Write latency | 24 ns (12 cycles) | 26 ns (13 cycles) | 26 ns (13 cycles) |
| Read bandwidth | ~0.67 GB/s | ~0.57 GB/s | ~0.57 GB/s |
| Write bandwidth | ~1.11 GB/s | ~0.88 GB/s | ~0.88 GB/s |

v2 adds one cycle of read latency (synchronous M20K RAM read).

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
| 0x12 | 5692d3c | -1.353 ns | Fails: PCIe sniffer trace RAM in FFs, BAR read return path, reset recovery |
| 0x13 | 907435e | -0.654 ns | Sniffer M20K, registered read return, local reset sync (recovery fixed) |
| 0x14 | 907435e+ | -0.878 ns | axi_ram registered write (did not help: RAM was not inferred as M20K) |
| 0x15 | 907435e+ | +0.083 ns | axi_ram synchronous read -> M20K. First build to close 500 MHz |
| 0x17 | 662ae0a | +0.036 ns | + DMA/bridge bug fixes, write staging removed |
| 0x18 | 662ae0a+ | +0.050 ns | + RX segment FIFO, TX readyLatency adapter |
| 0x19 | 17977b9 | +0.043 ns | + R-Tile credit init fix. **Design v2**, hardware-verified (see above) |
| 0x1A | fe64b94 | +0.017 ns | + MSI-X table, bridge 1-DW/CplD fixes. MSI-X offsets wrong (bytes, IP takes QWORDs) |
| 0x1B | fec3be3 | +0.017 ns | + MSI-X offsets fixed. **Design v3**, hardware-verified (see above) |

## Test Commands

```bash
# Latency test (BAR read wall clock + FPGA-internal MRd->CplD)
sudo ./dump_debug 0000:b1:00.0 latency

# Host memory fetch latency as seen by the FPGA (prints the first MRd->CplD pair)
sudo ./dma_test 0000:b1:00.0 latency

# Repeated DMA timing
for i in $(seq 10); do sudo ./dma_test 0000:b1:00.0 h2c 64 | tail -1; done

# DMA transfer test
sudo ./dma_test 0000:b1:00.0 h2c 256
sudo ./dma_test 0000:b1:00.0 c2h 256

# DMA completed by MSI-X (v3), 100 runs, host wall clock
sudo ./dma_test 0000:b1:00.0 irq 4096 100

# FPGA time vs. time outside the FPGA for one MSI-X transfer (<= 256 B)
sudo ./dma_test 0000:b1:00.0 irq_trace 256

# Capture sniffer traces
sudo ./dump_debug 0000:b1:00.0 start
sudo ./dma_test 0000:b1:00.0 c2h 64
sudo ./dump_debug 0000:b1:00.0 dma 20
```
