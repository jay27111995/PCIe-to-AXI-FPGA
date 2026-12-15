# Changelog

## v2.0 - 2026-12-14 (R-Tile Protocol Fixes, 500 MHz Timing)

**DMA working at all sizes (8 B - 4 KB) on hardware, 500 MHz timing met.**

- **Commit:** `17977b9`
- **SOF:** `pcie-bridge-revid-0x19-git-v1.0-58-g17977b9-md5-29d5f00faafd8837f64d8beb5e0e435d.sof`
- **Tag:** -

### Changes
- Lossless R-Tile RX segment FIFO (all 4 segments, readyLatency 27)
- TX readyLatency 3 adapter
- R-Tile RX credit init per Intel example design (init/ack, infinite credits)
- DMA fixes: H2C burst addressing, C2H 16-beat bursts, BAR polling no longer starves DMA
- Local RAM in M20K (synchronous read), PCIe sniffer trace RAM in M20K
- Hardware-faithful co-simulation (`sim_server` drives the bitstream top through an R-Tile model)
- New unit tests: `rx_seg_fifo`, `rtile_crdt`; H2C DMA tests check data
- `dump_debug`: trace Delta is time since the previous entry

### Test Results
| Test | Result |
|------|--------|
| Simulation integration (tb/run.sh) | 13/13 PASS |
| Simulation regression (tb/run_tests.sh) | 7/7 PASS |
| DMA burst unit test | 13/13 PASS |
| rx_seg_fifo / rtile_crdt / bridge / sniffer unit tests | 4/4, 8/8, 5/5, 6/6 PASS |
| HW-faithful co-sim + stress | PASS |
| FPGA: dump_debug status / test / test_rw | PASS |
| FPGA: dma_test regs | PASS |
| FPGA: dma_test h2c / c2h 8 - 4096 B | PASS |
| FPGA: dma_test h2c 64 x10, c2h 256 x10 | 20/20 PASS |

### Latency Measurements (Hardware @ 500 MHz)
| Measurement | Direction | Value |
|-------------|-----------|-------|
| BAR MMIO read (wall clock) | Host→FPGA→Host | ~722-755 ns |
| FPGA internal (MRd→CplD) | Host→FPGA | 12 ns (6 cycles) |
| AXI write (W→B) | Host→FPGA | 2 ns (1 cycle) |
| AXI read (AR→R) | Host→FPGA | 6 ns (3 cycles) |
| DMA read from host (first / next) | FPGA→Host→FPGA | ~2.3 us / ~0.63 us |
| DMA H2C transfer (64B) | Host→FPGA | ~6.4 us |
| DMA C2H transfer (256B) | FPGA→Host | ~4.9 us |
| DMA H2C / C2H transfer (4KB) | both | ~90 us / ~6 us |

### Simulation Benchmarks (500 MHz)
| Metric | Value |
|--------|-------|
| Read latency | 12 ns (6 cycles) |
| Write latency | 26 ns (13 cycles) |
| Read bandwidth | ~0.57 GB/s |
| Write bandwidth | ~0.88 GB/s |

### Known Issues
- PCIe link trains at 16 GT/s (Gen4) instead of 32 GT/s
- Thin timing margin (+43 ps setup, +12 ps hold)
- `bw_test` not yet re-tested on hardware

---

## v1.0 - 2026-12-12 (Stable Baseline)

**Last known good working version before capability/completion acceptance changes.**

- **Commit:** `432f1a4`
- **SOF:** `pcie-bridge-revid-0x0D-git-9e183aa-md5-f4290770c65c02c11177c606e465796e.sof`
- **Tag:** `v1.0`

### Features
- PCIe Gen5 x16 via Intel R-Tile hard IP
- Bidirectional DMA (H2C and C2H)
- Variable-length BAR reads up to 4KB with multi-CplD splitting
- Three debug sniffers (PCIe, AXI Slave, AXI Master)
- Co-simulation framework with Verilator

### Test Results
| Test | Result |
|------|--------|
| Simulation integration (tb/run.sh) | 13/13 PASS |
| Simulation regression (tb/run_tests.sh) | 7/7 PASS |
| FPGA: dump_debug test | PASS |
| FPGA: dump_debug latency | PASS |
| FPGA: dma_test all | PASS |
| FPGA: dma_test latency | PASS |

### Latency Measurements (Hardware @ 500 MHz)
| Measurement | Direction | Value |
|-------------|-----------|-------|
| BAR MMIO read (wall clock) | Host→FPGA→Host | ~850-900 ns |
| FPGA internal (MRd→CplD) | Host→FPGA | 10 ns (5 cycles) |
| AXI write (W→B) | Host→FPGA | ~2 ns (1 cycle) |
| AXI read (AR→R) | Host→FPGA | ~4 ns (2 cycles) |
| DMA read from host | FPGA→Host→FPGA | ~3-4 μs |
| DMA H2C transfer (64B) | Host→FPGA | ~11 μs |
| DMA C2H transfer (256B) | FPGA→Host | ~1.5 μs |

### Simulation Benchmarks (500 MHz)
| Metric | Value |
|--------|-------|
| Read latency | 10 ns (5 cycles) |
| Write latency | 24 ns (12 cycles) |
| Read bandwidth | ~0.67 GB/s |
| Write bandwidth | ~1.11 GB/s |

### Known Issues
- `bw_test` disabled - rapid BAR accesses cause PCIe link hang (needs RTL flow control fix)
- AXI sniffer doesn't capture reliably in tight loops

---

## Pre-v1.0 Development

Initial development of PCIe-AXI bridge with R-Tile integration.
