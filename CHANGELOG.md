# Changelog

## v3.0 - unreleased (MSI-X DMA completion)

**DMA completion by MSI-X interrupt. Simulation verified; FPGA build and
hardware test pending.**

- **Commit:** -
- **SOF:** - (0x1B pending)
- **Tag:** -

Build 0x1A (`fe64b94`): timing met (setup +17 ps, hold +16 ps, Fmax 504 MHz),
but the MSI-X Table/PBA offsets were set in bytes; the IP takes QWORDs, so
the capability pointed at BAR0 0x40000/0x44000 (aliases the DMA registers).
MSI-X not enabled on 0x1A. Everything else verified on 0x1A hardware:
dump_debug status/test/latency, dma_test regs, polled h2c/c2h 8 B - 4 KB,
1-DW BAR write/read at +0/+4, 0x8000 no longer aliasing DMA, unmapped
0x9000 reads 0, no AER errors.

### Changes
- New `msix_table.sv`: MSI-X Table (4 vectors) + PBA at BAR0 0x8000 / 0x8800,
  per-vector mask (reset masked), pending bits, lowest vector first. Vector 0 =
  DMA done when `ctrl.irq_en` is set. Replaces the hard-coded MSI-X at
  0xFEE00000 / data 0.
- R-Tile IP: PF0 MSI-X capability enabled (table size 4, BIR 0, table offset
  0x8000, PBA offset 0x8800).
- Address decode extended to bits [15:12]: 0x8000+ no longer aliases the DMA
  registers; 0x9000-0xFFFF is unmapped (reads 0, writes ignored).
- Bridge fixes (all found while making Linux `writel`/`readl` of the MSI-X
  table work; host tools only used 64-bit accesses before):
  - MSI-X MWr: Last BE was F for a 1-DW TLP (malformed) and the 4DW header
    was used for a < 4 GB address. Now Last BE = 0, 3DW header below 4 GB.
  - 1-DW BAR read returned a 2-DW CplD (Length must match the request).
  - 1-DW BAR write/read at offset +4 hit the lower DW.
  - Lower Address of the 2nd and later CplDs of a multi-CplD read did not
    advance after an 8-DW CplD (64 B read: second CplD had LA 0x00, not 0x20).
    Likely cause of the host hang seen with a 64 B (AVX-512) BAR read on 0x0D.
- R-Tile IP MSI-X offsets in QWORD units (4096/4352), fixed after 0x1A.
- Host: `enableMsix()` checks the MSI-X capability layout (Table BAR0+0x8000,
  PBA BAR0+0x8800) from config space and refuses to enable otherwise.
- Host: `dma_test h2c_irq | c2h_irq | irq [size] [iters]` (vfio MSI-X eventfd,
  timed start write -> interrupt, C2H data checked at interrupt time);
  `dump_debug msix`; trace decoder shows the correct 3DW address and BEs.
- Co-sim: 32-bit MMIO issues real 1-DW TLPs; MSI window (0xFEExxxxx) delivered
  as interrupts (`SIM_CMD_IRQ_WAIT`); TLP rule checker (BE rules, 3DW/4DW,
  CplD Length / Byte Count / Lower Address / RCB).
- New tests: integration 14-18, Test 10 rewritten, `run_msix_table.sh`.

### Test Results
| Test | Result |
|------|--------|
| Simulation integration (tb/run.sh) | 18/18 PASS |
| Simulation regression (tb/run_tests.sh) | 7/7 PASS |
| MSI-X table unit test | 9/9 PASS |
| DMA burst / rx_seg_fifo / rtile_crdt / bridge / sniffer unit tests | 13/13, 4/4, 8/8, 5/5, 6/6 PASS |
| Co-sim `dma_test sim irq` 8 B - 4 KB, both directions | PASS, 0 TLP rule / completion / RCB violations |
| Co-sim with 30 % TX backpressure | PASS |

### Simulation Benchmarks (500 MHz)
Unchanged from v2.0: read 12 ns, write 26 ns, 0.57 / 0.88 GB/s.

### Known Issues
- Not yet built or tested on hardware.
- MSI-X Enable / Function Mask are not observed (no R-Tile configuration
  output interface); per-vector mask and address check are used instead.
- CplDs are at most 32 B, so BAR reads > 32 B are split off the 64 B RCB.
- PCIe link trains at 16 GT/s (Gen4); `bw_test` not re-tested.

---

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
