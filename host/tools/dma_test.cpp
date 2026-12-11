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

// DMA registers
#define DMA_CTRL 0x00       // [0]=start, [1]=dir (0=H2C, 1=C2H), [2]=irq_en
#define DMA_STATUS 0x08     // [0]=busy, [1]=done
#define DMA_HOST_ADDR 0x10  // 64-bit host address
#define DMA_LOCAL_ADDR 0x18 // 32-bit local (RAM) address
#define DMA_LENGTH 0x20     // Transfer length in bytes

// Memory map
#define RAM_BASE 0x1000
#define RAM_SIZE 4096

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
bool test_h2c(PCIe::BAR &bar, PCIe::SimBAR *simBar, void *hostBuf, uint64_t iova,
              uint32_t size) {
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
bool test_c2h(PCIe::BAR &bar, PCIe::SimBAR *simBar, void *hostBuf, uint64_t iova,
              uint32_t size) {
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
      printf("  Mismatch at offset 0x%x: expected 0x%016lx, got 0x%016lx\n",
             i, expected, actual);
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
// Usage
//=============================================================================
void usage(const char *prog) {
  printf("Usage: %s <device|sim> [command] [size]\n\n", prog);
  printf("Commands:\n");
  printf("  all        Run all tests (default)\n");
  printf("  h2c        Host-to-Card DMA test\n");
  printf("  c2h        Card-to-Host DMA test\n");
  printf("  latency    Measure FPGA→Host→FPGA DMA read latency\n");
  printf("  regs       Just test DMA register access\n");
  printf("\nDefault size: 64 bytes\n");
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
#define CLOCK_PERIOD_NS 2

static void pcie_clear(PCIe::BAR &bar) { bar.write64(PCIE_STATUS, 4); }
static void pcie_start(PCIe::BAR &bar) { bar.write64(PCIE_STATUS, 1); }
static void pcie_stop(PCIe::BAR &bar) { bar.write64(PCIE_STATUS, 2); }

//=============================================================================
// Latency Test: Measure FPGA→Host→FPGA DMA read latency
//=============================================================================
void test_latency(PCIe::BAR &bar, PCIe::SimBAR *simBar, void *hostBuf, uint64_t iova,
                  uint32_t size) {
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
    int dir = qw6 & 1;  // 0=RX, 1=TX
    uint32_t ns = ((qw6 >> 1) & 0xFFFFFFFF) * CLOCK_PERIOD_NS;

    const char *type_str = "?";
    if (type == 0x00 && fmt < 2) type_str = "MRd";
    else if (type == 0x00 && fmt >= 2) type_str = "MWr";
    else if (type == 0x0A) type_str = "CplD";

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
    printf("\nThis is the host memory read latency as seen by the FPGA DMA engine.\n");
    printf("Compare to Host→FPGA→Host BAR read: ~850 ns (from dump_debug latency)\n");
  } else {
    printf("Could not find MRd TX → CplD RX pair in trace\n");
    printf("first_mrd_tx=%u, first_cpld_rx=%u\n", first_mrd_tx, first_cpld_rx);
  }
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
