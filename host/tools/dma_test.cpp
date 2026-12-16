//=============================================================================
// dma_test.cpp - DMA test tool that works with simulation
//
// This tests DMA transfers using either real hardware (VFIO) or simulation.
// In simulation mode, it uses the simulated host memory in sim_server.
//=============================================================================
#include "pcie-util.h"
#include "sim_protocol.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

// DMA registers
#define DMA_CTRL 0x00       // [0]=start, [1]=dir (0=H2C, 1=C2H), [2]=irq_en
#define DMA_STATUS 0x08     // [0]=busy, [1]=done
#define DMA_HOST_ADDR 0x10  // 64-bit host address
#define DMA_LOCAL_ADDR 0x18 // 32-bit local (RAM) address
#define DMA_LENGTH 0x20     // Transfer length in bytes

// Memory map
#define RAM_BASE 0x1000
#define RAM_SIZE 4096
#define CLOCK_PERIOD_NS 2 // 500 MHz

//=============================================================================
// Wait for DMA completion
//=============================================================================
bool wait_dma_done(PCIe::BAR &bar, int timeout_cycles = 10000) {
  for (int i = 0; i < timeout_cycles; i++) {
    uint64_t status = bar.read64(DMA_STATUS);
    if (status & 2)
      return true; // done bit
  }
  return false;
}

//=============================================================================
// H2C Test: Host memory -> FPGA RAM
//=============================================================================
bool test_h2c(PCIe::BAR &bar, PCIe::SimBAR *simBar, void *hostBuf,
              uint64_t iova, uint32_t size) {
  printf("\n=== H2C DMA Test (Host -> FPGA) ===\n");
  printf("Size: %u bytes, IOVA: 0x%lx\n", size, iova);

  // Setup: Write test pattern to host memory
  printf("Setting up host memory with test pattern...\n");
  for (uint32_t i = 0; i < size; i += 8) {
    uint64_t pattern = 0xAABBCCDD00000000ULL | i; // H2C pattern
    if (simBar) {
      simBar->dmaWrite(iova + i, pattern);
    } else if (hostBuf) {
      *((volatile uint64_t *)((uint8_t *)hostBuf + i)) = pattern;
    }
  }

  // Clear destination RAM
  printf("Clearing FPGA RAM...\n");
  for (uint32_t i = 0; i < size && i < RAM_SIZE; i += 8) {
    bar.write64(RAM_BASE + i, 0);
  }

  // Configure DMA
  printf("Configuring DMA...\n");
  bar.write64(DMA_HOST_ADDR, iova);
  bar.write64(DMA_LOCAL_ADDR, RAM_BASE);
  bar.write64(DMA_LENGTH, size);

  // Start H2C transfer (dir=0)
  printf("Starting H2C transfer...\n");
  auto start = std::chrono::high_resolution_clock::now();
  bar.write64(DMA_CTRL, 0x1); // start=1, dir=0 (H2C)

  // Wait for completion
  if (!wait_dma_done(bar)) {
    printf("  [X] FAIL: DMA timeout\n");
    return false;
  }

  auto end = std::chrono::high_resolution_clock::now();
  std::chrono::duration<double, std::micro> elapsed = end - start;

  // Clear done
  bar.write64(DMA_CTRL, 0);

  // Verify: Read back from RAM and check
  printf("Verifying data in FPGA RAM...\n");
  bool ok = true;
  for (uint32_t i = 0; i < size && i < RAM_SIZE; i += 8) {
    uint64_t expected = 0xAABBCCDD00000000ULL | i;
    uint64_t actual = bar.read64(RAM_BASE + i);
    if (actual != expected) {
      printf("  Mismatch at offset 0x%x: expected 0x%016lx, got 0x%016lx\n", i,
             expected, actual);
      ok = false;
      if (i > 32)
        break; // Don't spam
    }
  }

  if (ok) {
    printf("  [OK] PASS (%.2f us)\n", elapsed.count());
  } else {
    printf("  [X] FAIL: Data mismatch\n");
  }
  return ok;
}

//=============================================================================
// C2H Test: FPGA RAM -> Host memory
//=============================================================================
bool test_c2h(PCIe::BAR &bar, PCIe::SimBAR *simBar, void *hostBuf,
              uint64_t iova, uint32_t size) {
  printf("\n=== C2H DMA Test (FPGA -> Host) ===\n");
  printf("Size: %u bytes, IOVA: 0x%lx\n", size, iova);

  // Setup: Write test pattern to FPGA RAM
  printf("Setting up FPGA RAM with test pattern...\n");
  for (uint32_t i = 0; i < size && i < RAM_SIZE; i += 8) {
    uint64_t pattern = 0xDDCCBBAA00000000ULL | i; // C2H pattern
    bar.write64(RAM_BASE + i, pattern);
  }

  // Clear host memory
  printf("Clearing host memory...\n");
  if (simBar) {
    for (uint32_t i = 0; i < size; i += 8) {
      simBar->dmaWrite(iova + i, 0);
    }
  } else if (hostBuf) {
    memset(hostBuf, 0, size);
  }

  // Configure DMA
  printf("Configuring DMA...\n");
  bar.write64(DMA_HOST_ADDR, iova);
  bar.write64(DMA_LOCAL_ADDR, RAM_BASE);
  bar.write64(DMA_LENGTH, size);

  // Start C2H transfer (dir=1)
  printf("Starting C2H transfer...\n");
  auto start = std::chrono::high_resolution_clock::now();
  bar.write64(DMA_CTRL, 0x3); // start=1, dir=1 (C2H)

  // Wait for completion
  if (!wait_dma_done(bar)) {
    printf("  [X] FAIL: DMA timeout\n");
    return false;
  }

  auto end = std::chrono::high_resolution_clock::now();
  std::chrono::duration<double, std::micro> elapsed = end - start;

  // Clear done
  bar.write64(DMA_CTRL, 0);

  // Verify: Read back from host memory and check
  printf("Verifying data in host memory...\n");
  bool ok = true;
  for (uint32_t i = 0; i < size; i += 8) {
    uint64_t expected = 0xDDCCBBAA00000000ULL | i;
    uint64_t actual;
    if (simBar) {
      actual = simBar->dmaRead(iova + i);
    } else if (hostBuf) {
      actual = *((volatile uint64_t *)((uint8_t *)hostBuf + i));
    } else {
      printf("  [X] FAIL: No host buffer available\n");
      return false;
    }
    if (actual != expected) {
      printf("  Mismatch at offset 0x%x: expected 0x%016lx, got 0x%016lx\n", i,
             expected, actual);
      ok = false;
      if (i > 32)
        break;
    }
  }

  if (ok) {
    printf("  [OK] PASS (%.2f us)\n", elapsed.count());
  } else {
    printf("  [X] FAIL: Data mismatch\n");
  }
  return ok;
}

//=============================================================================
// Interrupt-driven DMA: completion signalled by MSI-X vector 0
//
// Timing = host wall clock from the start write to the MSI-X arriving at the
// tool. For C2H the MSI-X MWr follows the data MWrs on the link, so PCIe
// ordering guarantees the data is in host memory when the interrupt arrives;
// the tool checks this before doing anything else. Hardware: vfio-pci
// programs the MSI-X table; simulation: the tool programs it with 32-bit
// writes the way the kernel does, and the sim reports the message cycle.
//=============================================================================
#define CTRL_START 0x1
#define CTRL_C2H 0x2
#define CTRL_IRQ_EN 0x4
#define MSIX_TABLE 0x8000
#define MSIX_PBA 0x8800
#define SIM_MSI_ADDR 0xFEE00000u // x86 MSI window (what the kernel uses)
#define SIM_MSI_DATA 0x00004021u

struct IrqCtx {
  PCIe::Function *pf = nullptr;
  PCIe::SimBAR *sim = nullptr;
};

static bool irq_setup(PCIe::BAR &bar, IrqCtx &c) {
  if (!c.sim)
    return c.pf && c.pf->enableMsix();
  // What the kernel does: mask, program address/data with 32-bit writes,
  // then unmask. Read back with 32-bit reads (1-DW completions).
  bar.write32(MSIX_TABLE + 12, 1);
  bar.write32(MSIX_TABLE + 0, SIM_MSI_ADDR);
  bar.write32(MSIX_TABLE + 4, 0);
  bar.write32(MSIX_TABLE + 8, SIM_MSI_DATA);
  bar.write32(MSIX_TABLE + 12, 0);
  uint32_t lo = bar.read32(MSIX_TABLE + 0), hi = bar.read32(MSIX_TABLE + 4);
  uint32_t dat = bar.read32(MSIX_TABLE + 8), ctl = bar.read32(MSIX_TABLE + 12);
  bool ok = lo == SIM_MSI_ADDR && hi == 0 && dat == SIM_MSI_DATA && ctl == 0;
  printf("MSI-X vector 0: addr=0x%08x_%08x data=0x%08x ctrl=0x%x %s\n", hi, lo,
         dat, ctl, ok ? "" : "(READBACK MISMATCH)");
  return ok;
}

// Wait for one interrupt; returns false on timeout
static bool irq_wait(IrqCtx &c, uint64_t *sim_cycle, uint64_t *count) {
  if (c.sim) {
    uint32_t data = 0;
    if (!c.sim->irqWait(2000000, &data, sim_cycle))
      return false;
    *count = 1;
    if (data != SIM_MSI_DATA)
      printf("  [!] MSI-X data 0x%08x, expected 0x%08x\n", data, SIM_MSI_DATA);
    return data == SIM_MSI_DATA;
  }
  *count = c.pf->waitMsix(100000); // 100 ms
  return *count > 0;
}

static void host_store(PCIe::SimBAR *sim, void *buf, uint64_t iova,
                       uint32_t off, uint64_t v) {
  if (sim)
    sim->dmaWrite(iova + off, v);
  else
    *((volatile uint64_t *)((uint8_t *)buf + off)) = v;
}

static uint64_t host_load(PCIe::SimBAR *sim, void *buf, uint64_t iova,
                          uint32_t off) {
  return sim ? sim->dmaRead(iova + off)
             : *((volatile uint64_t *)((uint8_t *)buf + off));
}

// One interrupt-driven transfer. Returns false on any failure.
static bool irq_transfer(PCIe::BAR &bar, IrqCtx &c, void *hostBuf,
                         uint64_t iova, uint32_t size, bool c2h, int iter,
                         double *host_us, double *sim_ns) {
  uint64_t salt = (uint64_t)(iter & 0xFF) << 48;
  // Pattern in the source, zeros in the destination
  for (uint32_t i = 0; i < size; i += 8) {
    if (c2h) {
      bar.write64(RAM_BASE + i, 0xC2C20000000000ULL | salt | i);
      host_store(c.sim, hostBuf, iova, i, 0);
    } else {
      host_store(c.sim, hostBuf, iova, i, 0x4C4C0000000000ULL | salt | i);
      bar.write64(RAM_BASE + i, 0);
    }
  }
  bar.write64(DMA_HOST_ADDR, iova);
  bar.write64(DMA_LOCAL_ADDR, RAM_BASE);
  bar.write64(DMA_LENGTH, size);
  if (c.pf)
    c.pf->drainMsix();

  uint64_t sim_t0 = c.sim ? c.sim->getStatus() : 0, sim_t1 = 0, n = 0;
  auto t0 = std::chrono::high_resolution_clock::now();
  bar.write64(DMA_CTRL, CTRL_START | CTRL_IRQ_EN | (c2h ? CTRL_C2H : 0));
  bool got = irq_wait(c, &sim_t1, &n);
  auto t1 = std::chrono::high_resolution_clock::now();
  *host_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
  *sim_ns = c.sim ? (double)(sim_t1 - sim_t0) * CLOCK_PERIOD_NS : 0;

  if (!got) {
    printf("  [X] iter %d: no MSI-X within timeout (status=0x%lx PBA=0x%lx)\n",
           iter, bar.read64(DMA_STATUS), bar.read64(MSIX_PBA));
    bar.write64(DMA_CTRL, 0);
    return false;
  }
  if (n > 1)
    printf("  [!] iter %d: %lu messages signalled for one transfer\n", iter, n);

  bool ok = true;
  // C2H: data must already be in host memory when the interrupt arrives
  if (c2h) {
    for (uint32_t i = 0; i < size; i += 8) {
      uint64_t exp = 0xC2C20000000000ULL | salt | i;
      uint64_t got_v = host_load(c.sim, hostBuf, iova, i);
      if (got_v != exp) {
        printf("  [X] iter %d: host[0x%x]=0x%016lx expected 0x%016lx at "
               "interrupt time\n",
               iter, i, got_v, exp);
        ok = false;
        break;
      }
    }
  }
  // The engine must report done
  uint64_t status = bar.read64(DMA_STATUS);
  if (!(status & 2)) {
    printf("  [X] iter %d: interrupt but status=0x%lx (done not set)\n", iter,
           status);
    ok = false;
  }
  bar.write64(DMA_CTRL, 0);
  if (!c2h) {
    for (uint32_t i = 0; i < size; i += 8) {
      uint64_t exp = 0x4C4C0000000000ULL | salt | i;
      uint64_t got_v = bar.read64(RAM_BASE + i);
      if (got_v != exp) {
        printf("  [X] iter %d: RAM[0x%x]=0x%016lx expected 0x%016lx\n", iter, i,
               got_v, exp);
        ok = false;
        break;
      }
    }
  }
  return ok;
}

bool test_irq(PCIe::BAR &bar, IrqCtx &c, void *hostBuf, uint64_t iova,
              uint32_t size, bool c2h, int iters) {
  printf("\n=== %s DMA with MSI-X completion ===\n", c2h ? "C2H" : "H2C");
  printf("Size: %u bytes, iterations: %d\n", size, iters);
  std::vector<double> host_us, sim_ns;
  int fails = 0;
  for (int it = 0; it < iters; it++) {
    double h = 0, sns = 0;
    if (irq_transfer(bar, c, hostBuf, iova, size, c2h, it, &h, &sns)) {
      host_us.push_back(h);
      sim_ns.push_back(sns);
    } else {
      fails++;
    }
  }
  // No stray messages after the last transfer
  uint64_t extra = 0, cyc = 0;
  if (c.sim) {
    uint32_t d;
    while (c.sim->irqWait(20000, &d, &cyc))
      extra++;
  } else {
    extra = c.pf->waitMsix(1000);
  }
  if (extra) {
    printf("  [X] %lu unexpected MSI-X message(s) after the last transfer\n",
           extra);
    fails++;
  }

  if (!host_us.empty()) {
    auto stats = [](const std::vector<double> &v, double &mn, double &avg,
                    double &mx) {
      mn = mx = v[0];
      avg = 0;
      for (double x : v) {
        mn = x < mn ? x : mn;
        mx = x > mx ? x : mx;
        avg += x;
      }
      avg /= v.size();
    };
    double mn, avg, mx;
    if (c.sim) {
      stats(sim_ns, mn, avg, mx);
      printf("  Sim time, start write -> MSI-X at host: min %.0f / avg %.0f / "
             "max %.0f ns\n",
             mn, avg, mx);
    } else {
      stats(host_us, mn, avg, mx);
      printf("  Host time, start write -> MSI-X seen: min %.2f / avg %.2f / "
             "max %.2f us\n",
             mn, avg, mx);
    }
  }
  bool ok = fails == 0;
  printf("  %s (%d/%d transfers OK%s)\n", ok ? "[OK] PASS" : "[X] FAIL",
         (int)host_us.size(), iters, c2h ? ", data visible at interrupt" : "");
  return ok;
}

//=============================================================================
// Usage
//=============================================================================
void usage(const char *prog) {
  printf("Usage: %s <device|sim> [command] [size] [iterations]\n\n", prog);
  printf("Commands:\n");
  printf("  all        Run all tests (default)\n");
  printf("  h2c        Host-to-Card DMA test\n");
  printf("  c2h        Card-to-Host DMA test\n");
  printf("  latency    Measure FPGA→Host→FPGA DMA read latency\n");
  printf("  regs       Just test DMA register access\n");
  printf("  h2c_irq    H2C with MSI-X completion (timed, iterations)\n");
  printf("  c2h_irq    C2H with MSI-X completion (timed, iterations)\n");
  printf("  irq        Both, with MSI-X completion\n");
  printf("  irq_trace  One MSI-X transfer per direction, FPGA vs. host time\n");
  printf("\nDefault size: 64 bytes, iterations: 10\n");
  printf("Example: %s sim all 256\n", prog);
}

//=============================================================================
// PCIe Sniffer control (for latency measurement)
//=============================================================================
#define PCIE_BASE 0x2000
#define PCIE_STATUS (PCIE_BASE + 0x000)
#define PCIE_ENTRY_COUNT (PCIE_BASE + 0x010)
#define PCIE_TRACE (PCIE_BASE + 0x100)
#define PCIE_DEPTH 32
#define PCIE_ENTRY_SIZE 64

static void pcie_clear(PCIe::BAR &bar) { bar.write64(PCIE_STATUS, 4); }
static void pcie_start(PCIe::BAR &bar) { bar.write64(PCIE_STATUS, 1); }
static void pcie_stop(PCIe::BAR &bar) { bar.write64(PCIE_STATUS, 2); }

//=============================================================================
// Latency Test: Measure FPGA→Host→FPGA DMA read latency
//=============================================================================
void test_latency(PCIe::BAR &bar, PCIe::SimBAR *simBar, void *hostBuf,
                  uint64_t iova, uint32_t size) {
  printf("\n=== FPGA→Host→FPGA DMA Latency Test ===\n");
  printf("Measures: MRd TX → CplD RX (host memory read as seen by FPGA)\n");
  printf("Size: %u bytes\n\n", size);

  // Set up host memory with test pattern
  for (uint32_t i = 0; i < size; i += 8) {
    uint64_t pattern = 0x1122334455667788ULL;
    if (simBar) {
      simBar->dmaWrite(iova + i, pattern);
    } else if (hostBuf) {
      *((volatile uint64_t *)((uint8_t *)hostBuf + i)) = pattern;
    }
  }

  // Do one H2C transfer with sniffer capture
  printf("Running H2C DMA transfer with sniffer capture...\n\n");

  // Clear destination RAM
  for (uint32_t i = 0; i < size && i < RAM_SIZE; i += 8) {
    bar.write64(RAM_BASE + i, 0);
  }

  // Clear and start sniffer
  pcie_clear(bar);
  pcie_start(bar);

  // Configure and start H2C DMA
  bar.write64(DMA_HOST_ADDR, iova);
  bar.write64(DMA_LOCAL_ADDR, RAM_BASE);
  bar.write64(DMA_LENGTH, size);
  bar.write64(DMA_CTRL, 0x1); // start H2C

  // Wait for completion
  wait_dma_done(bar);
  bar.write64(DMA_CTRL, 0);

  // Stop sniffer
  pcie_stop(bar);

  // Parse trace to find MRd TX and CplD RX
  int cnt = bar.read64(PCIE_ENTRY_COUNT);
  printf("Captured %d TLP entries:\n\n", cnt);

  uint32_t first_mrd_tx = 0, first_cpld_rx = 0;

  printf("  #  | Dir | Type | Time (ns)\n");
  printf("-----+-----+------+-----------\n");

  for (int j = 0; j < cnt && j < PCIE_DEPTH; j++) {
    uint64_t b = PCIE_TRACE + j * PCIE_ENTRY_SIZE;
    uint64_t qw1 = bar.read64(b + 8);
    uint64_t qw6 = bar.read64(b + 48);

    uint32_t dw0 = (qw1 >> 32) & 0xFFFFFFFF;
    int fmt = (dw0 >> 29) & 7;
    int type = (dw0 >> 24) & 0x1F;
    int dir = qw6 & 1; // 0=RX, 1=TX
    uint32_t ns = ((qw6 >> 1) & 0xFFFFFFFF) * CLOCK_PERIOD_NS;

    const char *type_str = "?";
    if (type == 0x00 && fmt < 2)
      type_str = "MRd";
    else if (type == 0x00 && fmt >= 2)
      type_str = "MWr";
    else if (type == 0x0A)
      type_str = "CplD";

    printf("%4d | %s  | %-4s | %9u\n", j, dir ? "TX" : "RX", type_str, ns);

    // Find first MRd TX (FPGA reading from host)
    if (type == 0x00 && fmt < 2 && dir == 1 && first_mrd_tx == 0) {
      first_mrd_tx = ns;
    }
    // Find first CplD RX after MRd TX (completion from host)
    if (type == 0x0A && dir == 0 && first_mrd_tx > 0 && first_cpld_rx == 0) {
      first_cpld_rx = ns;
    }
  }

  printf("\n");
  if (first_mrd_tx > 0 && first_cpld_rx > first_mrd_tx) {
    uint32_t latency = first_cpld_rx - first_mrd_tx;
    printf("First MRd TX: %u ns\n", first_mrd_tx);
    printf("First CplD RX: %u ns\n", first_cpld_rx);
    printf("\n==> FPGA→Host→FPGA latency: %u ns (%u cycles @ 500MHz)\n",
           latency, latency / CLOCK_PERIOD_NS);
    printf("\nThis is the host memory read latency as seen by the FPGA DMA "
           "engine.\n");
    printf("Compare to Host→FPGA→Host BAR read: ~850 ns (from dump_debug "
           "latency)\n");
  } else {
    printf("Could not find MRd TX → CplD RX pair in trace\n");
    printf("first_mrd_tx=%u, first_cpld_rx=%u\n", first_mrd_tx, first_cpld_rx);
  }
}

//=============================================================================
// Interrupt trace: split one MSI-X transfer into FPGA time (PCIe sniffer)
// and time outside the FPGA (start write to device + interrupt delivery).
// Runs in one process: vfio resets the function on every open, which
// clears the sniffer.
//=============================================================================
#define PCIE_TRACE_DEPTH 128 // pcie_sniffer DEPTH

bool test_irq_trace(PCIe::BAR &bar, IrqCtx &c, void *hostBuf, uint64_t iova,
                    uint32_t size, bool c2h) {
  printf("\n=== %s %u B with MSI-X: FPGA vs. host time ===\n",
         c2h ? "C2H" : "H2C", size);
  double host_us = 0, sim_ns = 0;
  // Warm-up transfer (IOTLB, caches), not traced
  if (!irq_transfer(bar, c, hostBuf, iova, size, c2h, 0, &host_us, &sim_ns))
    return false;
  pcie_clear(bar);
  pcie_start(bar);
  bool ok =
      irq_transfer(bar, c, hostBuf, iova, size, c2h, 1, &host_us, &sim_ns);
  pcie_stop(bar);
  if (!ok)
    return false;

  int cnt = (int)bar.read64(PCIE_ENTRY_COUNT);
  bool have_start = false, have_msi = false;
  uint32_t t_start = 0, t_msi = 0, t_first = 0, t_last = 0;
  int n_data = 0;
  for (int j = 0; j < cnt && j < PCIE_TRACE_DEPTH; j++) {
    uint64_t b = PCIE_TRACE + j * PCIE_ENTRY_SIZE;
    uint64_t qw0 = bar.read64(b), qw1 = bar.read64(b + 8);
    uint64_t qw2 = bar.read64(b + 16), qw6 = bar.read64(b + 48);
    uint32_t dw0 = qw1 >> 32;
    int fmt = (dw0 >> 29) & 7, type = (dw0 >> 24) & 0x1F;
    int dir = qw6 & 1; // 0 = RX (host -> FPGA), 1 = TX
    uint32_t ts = (qw6 >> 1) & 0xFFFFFFFF;
    bool mwr = type == 0 && fmt >= 2, mrd = type == 0 && fmt < 2;
    uint64_t addr =
        (fmt & 1) ? ((qw0 >> 32) << 32) | (qw0 & 0xFFFFFFFF) : (qw0 >> 32);
    if (mwr && dir == 0 && (addr & 0xFFFF) == DMA_CTRL && (qw2 & CTRL_START)) {
      t_start = ts; // start write arrives at the FPGA
      have_start = true;
      have_msi = false;
      n_data = 0;
    } else if (have_start && mwr && dir == 1 && (addr >> 20) == 0xFEE) {
      t_msi = ts;
      have_msi = true;
    } else if (have_start && !have_msi &&
               ((c2h && mwr && dir == 1) || (!c2h && mrd && dir == 1) ||
                (!c2h && type == 0x0A && dir == 0))) {
      if (n_data++ == 0)
        t_first = ts;
      t_last = ts;
    }
  }
  if (!have_start || !have_msi) {
    printf("  [X] trace incomplete (%d entries, start=%d msi=%d)\n", cnt,
           have_start, have_msi);
    return false;
  }
  double fpga_ns = (double)(t_msi - t_start) * CLOCK_PERIOD_NS;
  printf("  FPGA (sniffer), from start MWr RX:\n");
  printf("    first %s       +%u ns\n", c2h ? "data MWr TX" : "MRd TX     ",
         (t_first - t_start) * CLOCK_PERIOD_NS);
  printf("    last %s        +%u ns   (%d data TLPs)\n",
         c2h ? "data MWr TX" : "CplD RX    ",
         (t_last - t_start) * CLOCK_PERIOD_NS, n_data);
  printf("    MSI-X MWr TX           +%.0f ns\n", fpga_ns);
  if (c.sim) {
    printf("  Sim: start write issue -> MSI-X at host: %.0f ns\n", sim_ns);
  } else {
    printf("  Host wall clock, start write -> MSI-X seen: %.2f us\n", host_us);
    printf("  Outside the FPGA (start write to device + interrupt to "
           "userspace): %.2f us\n",
           host_us - fpga_ns / 1000.0);
  }
  return true;
}

//=============================================================================
// Main
//=============================================================================
int main(int argc, char *argv[]) {
  if (argc < 2) {
    usage(argv[0]);
    return 1;
  }

  std::string deviceStr = argv[1];
  const char *cmd = (argc > 2) ? argv[2] : "all";
  uint32_t size = (argc > 3) ? atoi(argv[3]) : 64;
  int iters = (argc > 4) ? atoi(argv[4]) : 10;
  if (iters < 1)
    iters = 1;

  if (size > RAM_SIZE) {
    printf("Size %u exceeds RAM size %d, clamping.\n", size, RAM_SIZE);
    size = RAM_SIZE;
  }

  std::unique_ptr<PCIe::BAR> barPtr;
  std::unique_ptr<PCIe::SimBAR> simBar;
  std::unique_ptr<PCIe::Function> pf;
  PCIe::SimBAR *simBarRaw = nullptr;
  void *hostDmaBuf = nullptr;

  // Fixed IOVA for DMA
  uint64_t iova = 0x100000000ULL; // 4GB mark

  if (PCIe::isSimulationMode(deviceStr)) {
    printf("=== DMA Test (SIMULATION) ===\n\n");

    simBar = std::make_unique<PCIe::SimBAR>(SIM_SOCKET_PATH);
    if (!simBar->connect()) {
      fprintf(stderr, "ERROR: Cannot connect to sim_server\n");
      return 1;
    }
    printf("Connected to simulation server\n");

    // Map simulated DMA memory
    if (!simBar->dmaMap(iova, RAM_SIZE)) {
      fprintf(stderr, "ERROR: Failed to map DMA memory\n");
      return 1;
    }
    printf("Mapped simulated DMA memory at IOVA 0x%lx\n\n", iova);

    barPtr = std::make_unique<PCIe::SimBARWrapper>(*simBar);
    simBarRaw = simBar.get();
  } else {
    printf("=== DMA Test ===\n");
    printf("Device: %s\n\n", argv[1]);

    pf = std::make_unique<PCIe::Function>(deviceStr);
    auto &hwBar = *pf->BARs[0];
    hwBar.map();
    barPtr = std::make_unique<PCIe::HwBAR>(hwBar);

    // Create real DMA memory area
    hostDmaBuf = pf->createDmaArea(RAM_SIZE, iova);
    if (!hostDmaBuf) {
      fprintf(stderr, "ERROR: Failed to create DMA area\n");
      return 1;
    }
    printf("Created DMA buffer at VA %p, IOVA 0x%lx\n\n", hostDmaBuf, iova);
  }

  PCIe::BAR &bar = *barPtr;

  if (strcmp(cmd, "regs") == 0) {
    printf("=== DMA Register Test ===\n");
    bar.write64(DMA_HOST_ADDR, 0x123456789ABCDEF0ULL);
    bar.write64(DMA_LOCAL_ADDR, 0x1234);
    bar.write64(DMA_LENGTH, 64);

    uint64_t ha = bar.read64(DMA_HOST_ADDR);
    uint64_t la = bar.read64(DMA_LOCAL_ADDR);
    uint64_t len = bar.read64(DMA_LENGTH);

    printf("  host_addr:  0x%016lx (expected 0x123456789ABCDEF0)\n", ha);
    printf("  local_addr: 0x%016lx (expected 0x1234)\n", la);
    printf("  length:     0x%016lx (expected 64)\n", len);

    bool ok = (ha == 0x123456789ABCDEF0ULL && la == 0x1234 && len == 64);
    printf("  %s\n", ok ? "[OK] PASS" : "[X] FAIL");
    return ok ? 0 : 1;
  } else if (strcmp(cmd, "h2c") == 0) {
    return test_h2c(bar, simBarRaw, hostDmaBuf, iova, size) ? 0 : 1;
  } else if (strcmp(cmd, "c2h") == 0) {
    return test_c2h(bar, simBarRaw, hostDmaBuf, iova, size) ? 0 : 1;
  } else if (strcmp(cmd, "latency") == 0) {
    test_latency(bar, simBarRaw, hostDmaBuf, iova, size);
    return 0;
  } else if (strcmp(cmd, "irq_trace") == 0) {
    IrqCtx ic;
    ic.pf = pf.get();
    ic.sim = simBarRaw;
    if (!irq_setup(bar, ic)) {
      printf("  [X] FAIL: cannot enable MSI-X\n");
      return 1;
    }
    bool ok = test_irq_trace(bar, ic, hostDmaBuf, iova, size, false);
    ok &= test_irq_trace(bar, ic, hostDmaBuf, iova, size, true);
    return ok ? 0 : 1;
  } else if (strcmp(cmd, "h2c_irq") == 0 || strcmp(cmd, "c2h_irq") == 0 ||
             strcmp(cmd, "irq") == 0) {
    IrqCtx ic;
    ic.pf = pf.get();
    ic.sim = simBarRaw;
    if (!irq_setup(bar, ic)) {
      printf("  [X] FAIL: cannot enable MSI-X\n");
      return 1;
    }
    bool ok = true;
    if (strcmp(cmd, "c2h_irq") != 0)
      ok &= test_irq(bar, ic, hostDmaBuf, iova, size, false, iters);
    if (strcmp(cmd, "h2c_irq") != 0)
      ok &= test_irq(bar, ic, hostDmaBuf, iova, size, true, iters);
    return ok ? 0 : 1;
  } else if (strcmp(cmd, "all") == 0) {
    bool h2c_ok = test_h2c(bar, simBarRaw, hostDmaBuf, iova, size);
    bool c2h_ok = test_c2h(bar, simBarRaw, hostDmaBuf, iova, size);

    printf("\n=== Summary ===\n");
    printf("H2C: %s\n", h2c_ok ? "PASS" : "FAIL");
    printf("C2H: %s\n", c2h_ok ? "PASS" : "FAIL");

    return (h2c_ok && c2h_ok) ? 0 : 1;
  } else {
    printf("Unknown command: %s\n", cmd);
    usage(argv[0]);
    return 1;
  }
}
