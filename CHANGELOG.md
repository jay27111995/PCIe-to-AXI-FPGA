# Changelog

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
