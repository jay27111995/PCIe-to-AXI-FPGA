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

**Observed link (build 0x19):** `LnkCap 32GT/s x16`, but `LnkSta 16GT/s (downgraded) x16`,
i.e. the link currently trains at Gen4, not Gen5. Root complex: MaxPayload 512 B,
MaxReadReq 512 B (the design itself only uses 32 B TLPs).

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

#### Latency

| Metric | Access Size | Value | Method | Description |
|--------|-------------|-------|--------|-------------|
| BAR MMIO read | 8 bytes | ~850-900 ns | Host wall clock | Host issues MRd (2 DW), waits for CplD |
| BAR MMIO write | 8 bytes | ~400-500 ns | Host wall clock | Host issues MWr (2 DW), posted |
| FPGA bridge latency | 8 bytes | 10 ns (5 cycles) | Sniffer timestamps | RX MRd from host → TX CplD to host |
| AXI slave write | 8 bytes | ~2 ns (1 cycle) | Sniffer timestamps | Bridge → RAM: W handshake → B response |
| AXI slave read | 8 bytes | ~4 ns (2 cycles) | Sniffer timestamps | Bridge → RAM: AR handshake → R data |

#### DMA Transfer Time

| Transfer | Size | Time | Method | Description |
|----------|------|------|--------|-------------|
| H2C | 64B | ~11 μs | Host wall clock | Host memory → FPGA RAM (FPGA issues MRd to host, receives CplD) |
| C2H | 256B | ~1.5 μs | Host wall clock | FPGA RAM → Host memory (FPGA issues MWr to host) |
| Host memory fetch | 8B | ~3-4 μs | Sniffer | FPGA TX MRd → RX CplD (memory read latency) |

### Design 0x19 (Build 0x19, commit 17977b9)

**Design characteristics (changes since v1):**
- DMA burst engine (AXI4 bursts, 1-16 beats, default 8) and multi-beat PCIe TLPs:
  **32 bytes per TLP** (v1: 8 bytes). Still 1 outstanding transaction.
- Local RAM is a true M20K with a synchronous read (+1 cycle on reads) - this closed
  500 MHz timing.
- R-Tile interface made protocol-correct (values from the generated IP / Intel example app):
  - lossless 4-segment RX FIFO (`rx_seg_fifo`, RX readyLatency 27; v1 dropped segments 1-3)
  - TX readyLatency 3 adapter (`tx_rl_adapter`)
  - RX credit init per Intel's example app: init until ack, then 0 = infinite credits
    (v1 granted a finite ~96 credits per type and never returned them)
- DMA fixes: H2C address skip for bursts > 4 beats, C2H burst-16 runaway write,
  BAR polling no longer starves DMA TX.
- Sniffers 128/128/256 entries in M20K, burst-aware AXI traces.
- Timing: setup +0.043 ns, hold +0.012 ns, Fmax 511 MHz on `dut_pld_clkout` (500 MHz).

**Measured:** 2026-12-14, same platform as v1, link at 16 GT/s x16 (see above).
Every host tool run resets the FPGA logic through vfio, so each measurement runs in
a fresh state. No PCIe completion timeouts (AER `CmpltTO`) during any of the runs below.

#### Latency

| Metric | Access Size | 0x19 | v1 | Method |
|--------|-------------|------|----|--------|
| BAR MMIO read | 8 bytes | **~722-755 ns** (steady state, 30 samples) | ~850-900 ns | `dump_debug latency`, host wall clock |
| BAR MMIO read, first access after reset | 8 bytes | ~6.4 us (1 sample) | - | same; the tool's printed average (~924 ns) includes this sample |
| BAR MMIO write | 8 bytes | not measured (no current tool) | ~400-500 ns | - |
| FPGA bridge latency (MRd RX -> CplD TX) | 8 bytes | **12 ns (6 cycles)**, 10/10 samples identical | 10 ns (5 cycles) | sniffer timestamps |
| AXI slave write (W -> B) | 8 bytes | **2 ns (1 cycle)** | ~2 ns (1 cycle) | sniffer trace (`dump_debug test_rw`) |
| AXI slave read (AR -> R) | 8 bytes | **6 ns (3 cycles)** | ~4 ns (2 cycles) | sniffer trace (`dump_debug test_rw`) |

The +1 cycle on reads is the synchronous M20K read in `axi_ram`.
Note: section 4 of `dump_debug latency` ("~2 ns / ~4 ns") is hard-coded text, not a
measurement; the values above come from the `test_rw` sniffer trace.

#### Host Memory Fetch (FPGA -> Host -> FPGA)

| Fetch | Size | 0x19 (6 runs) | v1 | Method |
|-------|------|---------------|----|--------|
| First fetch after DMA buffer setup | 32 B | **2.25-2.36 us** (avg ~2.32 us) | ~3-4 us (8 B) | `dma_test latency`, sniffer TX MRd -> RX CplD |
| Following fetches | 32 B | **0.61-0.64 us** (avg ~0.63 us) | - | same trace, 2nd MRd -> CplD pair |

Each `dma_test` run maps a fresh DMA buffer through vfio; the first device access pays
for the IOMMU translation (~1.7 us). `dma_test latency` only prints the first pair.

#### DMA Transfer Time

| Transfer | Size | 0x19 | Runs | v1 |
|----------|------|------|------|----|
| H2C | 64 B | **6.05-6.98 us** (avg ~6.4 us) | 10/10 PASS | ~11 us |
| C2H | 256 B | **4.44-5.65 us** (avg ~4.9 us) | 10/10 PASS | ~1.5 us |
| H2C | 8 / 64 / 256 / 1024 / 4096 B | 3.94 / 4.72 / 8.06 / 24.74 / 90.04 us | 1 run each, PASS | 1024 B: data mismatch, 4096 B: host hang (0x17) |
| C2H | 8 / 64 / 256 / 1024 / 4096 B | 2.97 / 2.91 / 3.81 / 3.77 / 5.95 us | 1 run each, PASS | not run |

All DMA runs verify the data (H2C: FPGA RAM read back over BAR; C2H: host buffer).
`h2c 4096` alone does ~512 BAR reads in one process - far past the ~96 reads after which
v1-style credits stopped the R-Tile delivering requests.

Derived throughput (1 outstanding 32 B request):
- H2C 4096 B in 90 us -> **~45 MB/s**, bound by one ~0.63 us host round trip per 32 B
  (128 round trips; v1 needed 512 x 8 B).
- C2H 4096 B in ~6 us -> **~0.7 GB/s** upper bound; measured time is dominated by the
  host's status polling (~0.73 us per poll).

#### Comparability With v1

**The v1 DMA numbers are not directly comparable.** After v1, `dma_test` was changed to use
a real (vfio-mapped) DMA buffer on hardware (commit `31feee7`), and the tool was
reorganized. The latency rows above use the same `dump_debug latency` code path in both.
Next step: flash build 0x0D and repeat these measurements with the current tools
(sizes <= 256 B only) for a true A/B comparison.

Open question: C2H 256 B (~4.9 us, about 6 status polls) is slower than expected from
the RTL. An in-process C2H sniffer trace is needed to see where the time goes.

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
| 0x12 | 5692d3c | -1.353 ns | Fails: PCIe sniffer trace RAM in FFs, BAR read return path, reset recovery |
| 0x13 | 907435e | -0.654 ns | Sniffer M20K, registered read return, local reset sync (recovery fixed) |
| 0x14 | 907435e+ | -0.878 ns | axi_ram registered write (did not help: RAM was not inferred as M20K) |
| 0x15 | 907435e+ | +0.083 ns | axi_ram synchronous read -> M20K. First build to close 500 MHz |
| 0x17 | 662ae0a | +0.036 ns | + DMA/bridge bug fixes, write staging removed |
| 0x18 | 662ae0a+ | +0.050 ns | + RX segment FIFO, TX readyLatency adapter |
| 0x19 | 17977b9 | +0.043 ns | + R-Tile credit init fix. Hardware-verified (see above) |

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

# Capture sniffer traces
sudo ./dump_debug 0000:b1:00.0 start
sudo ./dma_test 0000:b1:00.0 c2h 64
sudo ./dump_debug 0000:b1:00.0 dma 20
```
