#include "Vtop.h"
#include <cstdio>
#include <map>
#include <vector>
#include <verilated.h>
#include <verilated_vcd_c.h>

Vtop *dut;
VerilatedVcdC *trace;
int cycle = 0;
std::map<uint64_t, uint64_t> host_mem;

struct PendingCpl {
  uint8_t tag;
  uint16_t length_dw; // Length in DWs
  uint64_t data[4];   // Up to 4 QWs (8 DW = 32 bytes)
};
std::vector<PendingCpl> pending_cpls;

// Every posted write (MWr) the DUT sends, in TX order
struct MwrLog {
  int cycle;
  bool hdr4dw;
  uint64_t addr;
  uint16_t len_dw;
  uint8_t fbe, lbe;
  uint32_t dw0;
};
std::vector<MwrLog> mwr_log;

// x86 MSI window: MWr to 0xFEExxxxx is an interrupt message, not memory
static bool is_msi_addr(uint64_t a) { return (a >> 20) == 0xFEE; }

void tick() {
  // HIP side of the RX credit init handshake: ack init (R-Tile protocol)
  dut->rx_hcrdt_init_ack = dut->rx_hcrdt_init;
  dut->rx_dcrdt_init_ack = dut->rx_dcrdt_init;
  dut->clk = 0;
  dut->eval();
  trace->dump(cycle * 10);
  dut->clk = 1;
  dut->eval();
  trace->dump(cycle * 10 + 5);
  cycle++;

  // Handle DMA TLP requests (now supports multi-beat)
  if (dut->tx_st_hvalid && dut->tx_st_sop) {
    uint32_t dw0 = dut->tx_st_hdr[3];
    uint8_t fmt = (dw0 >> 29) & 0x7;
    uint8_t type = (dw0 >> 24) & 0x1F;
    uint16_t length_dw = dw0 & 0x3FF;  // Length in DWs
    int num_qws = (length_dw + 1) / 2; // Number of 64-bit words

    if (fmt == 0b001 && type == 0b00000) { // MRd64 (variable length)
      uint8_t tag = (dut->tx_st_hdr[2] >> 8) & 0xFF;
      uint64_t addr =
          ((uint64_t)dut->tx_st_hdr[1] << 32) | (dut->tx_st_hdr[0] & ~3ULL);
      // Queue multiple QWs for multi-beat read
      PendingCpl cpl;
      cpl.tag = tag;
      cpl.length_dw = length_dw;
      for (int i = 0; i < num_qws && i < 4; i++) {
        cpl.data[i] = host_mem[addr + i * 8];
      }
      pending_cpls.push_back(cpl);
    } else if ((fmt == 0b011 || fmt == 0b010) && type == 0b00000) {
      // MWr, 4DW (64-bit address) or 3DW (32-bit address) header
      uint64_t addr = (fmt == 0b011) ? (((uint64_t)dut->tx_st_hdr[1] << 32) |
                                        (dut->tx_st_hdr[0] & ~3ULL))
                                     : (uint64_t)(dut->tx_st_hdr[1] & ~3u);
      uint32_t dw1 = dut->tx_st_hdr[2];
      mwr_log.push_back({cycle, fmt == 0b011, addr, length_dw,
                         (uint8_t)(dw1 & 0xF), (uint8_t)((dw1 >> 4) & 0xF),
                         dut->tx_st_data[0]});
      // Write multiple QWs from tx_st_data (interrupts are only logged)
      for (int i = 0; i < num_qws && i < 4 && !is_msi_addr(addr); i++) {
        uint64_t data = ((uint64_t)dut->tx_st_data[i * 2 + 1] << 32) |
                        dut->tx_st_data[i * 2];
        host_mem[addr + i * 8] = data;
      }
    }
  }

  // Send completions only when bridge is ready to accept
  if (!pending_cpls.empty() && dut->rx_st_ready) {
    auto &cpl = pending_cpls[0];
    int byte_count = cpl.length_dw * 4;
    // CplD header: Fmt=010, Type=01010, Length=length_dw
    dut->rx_st_hdr[3] = (0b010 << 29) | (0b01010 << 24) | cpl.length_dw;
    dut->rx_st_hdr[2] = (0x0100 << 16) | byte_count; // Completer ID, byte count
    dut->rx_st_hdr[1] = (0x0100 << 16) | (cpl.tag << 8); // Requester ID, tag
    dut->rx_st_hdr[0] = 0;                               // Lower addr
    // Pack data QWs into rx_st_data (256 bits = 4 QWs)
    for (int i = 0; i < 4; i++) {
      dut->rx_st_data[i * 2] = cpl.data[i] & 0xFFFFFFFF;
      dut->rx_st_data[i * 2 + 1] = (cpl.data[i] >> 32) & 0xFFFFFFFF;
    }
    dut->rx_st_sop = 1;
    dut->rx_st_eop = 1;
    dut->rx_st_hvalid = 1;
    dut->rx_st_dvalid = 1;
    pending_cpls.erase(pending_cpls.begin());
  } else if (dut->rx_st_ready) {
    // Only clear signals when ready (so we don't clear them while presenting a
    // TLP)
    for (int i = 0; i < 4; i++)
      dut->rx_st_hdr[i] = 0;
    for (int i = 0; i < 8; i++)
      dut->rx_st_data[i] = 0;
    dut->rx_st_sop = 0;
    dut->rx_st_eop = 0;
    dut->rx_st_hvalid = 0;
    dut->rx_st_dvalid = 0;
  }
}

void send_mwr(uint32_t addr, uint64_t data) {
  // Wait for rx_st_ready before sending TLP
  while (!dut->rx_st_ready)
    tick();

  dut->rx_st_hdr[3] = (0b011 << 29) | (0b00000 << 24) | 2;
  dut->rx_st_hdr[2] = (0x0200 << 16) | 0xFF;
  dut->rx_st_hdr[1] = 0;
  dut->rx_st_hdr[0] = addr & ~3; // 4-byte align (PCIe requirement)
  // For 64-bit AXI: data position depends on address bit 2
  // Bridge will use brg_awaddr[2] to select which 32-bit half
  if (addr & 4) {
    // Writing to upper half of 64-bit word
    dut->rx_st_data[0] = 0;
    dut->rx_st_data[1] = data & 0xFFFFFFFF;
  } else {
    // Writing to lower half (or full 64-bit)
    dut->rx_st_data[0] = data & 0xFFFFFFFF;
    dut->rx_st_data[1] = (data >> 32) & 0xFFFFFFFF;
  }
  dut->rx_st_sop = 1;
  dut->rx_st_eop = 1;
  dut->rx_st_hvalid = 1;
  dut->rx_st_dvalid = 1;
  dut->rx_st_bar = 0;
  tick();
  // Clear valid signals after presenting TLP
  dut->rx_st_sop = 0;
  dut->rx_st_eop = 0;
  dut->rx_st_hvalid = 0;
  dut->rx_st_dvalid = 0;
}

void send_mrd(uint32_t addr, uint8_t tag, uint16_t len_dw = 2) {
  // Wait for rx_st_ready before sending TLP
  while (!dut->rx_st_ready)
    tick();

  dut->rx_st_hdr[3] = (0b001 << 29) | (0b00000 << 24) | (len_dw & 0x3FF);
  dut->rx_st_hdr[2] = (0x0200 << 16) | (tag << 8) | 0xFF;
  dut->rx_st_hdr[1] = 0;
  dut->rx_st_hdr[0] = addr & ~3;
  dut->rx_st_sop = 1;
  dut->rx_st_eop = 1;
  dut->rx_st_hvalid = 1;
  dut->rx_st_dvalid = 0;
  dut->rx_st_bar = 0;
  tick();
  // Clear valid signals after presenting TLP
  dut->rx_st_sop = 0;
  dut->rx_st_eop = 0;
  dut->rx_st_hvalid = 0;
  dut->rx_st_dvalid = 0;
}

bool wait_cpld(uint8_t exp_tag, uint64_t exp_data, int timeout = 30,
               bool debug = false) {
  for (int i = 0; i < timeout; i++) {
    tick();
    if (dut->tx_st_hvalid && dut->tx_st_sop) {
      uint32_t dw0 = dut->tx_st_hdr[3];
      uint8_t fmt = (dw0 >> 29) & 0x7;
      uint8_t type = (dw0 >> 24) & 0x1F;
      if (fmt == 0b010 && type == 0b01010) {
        uint8_t tag = (dut->tx_st_hdr[1] >> 8) & 0xFF;
        uint64_t data =
            ((uint64_t)dut->tx_st_data[1] << 32) | dut->tx_st_data[0];
        if (debug) {
          printf("    CplD: tag=0x%02x (exp 0x%02x), data=0x%016lx (exp "
                 "0x%016lx)\n",
                 tag, exp_tag, data, exp_data);
        }
        return (tag == exp_tag && data == exp_data);
      }
    }
  }
  if (debug)
    printf("    Timeout waiting for CplD\n");
  return false;
}

// Version that just checks we got a completion (any data)
bool wait_cpld_any(uint8_t exp_tag, uint64_t *out_data = nullptr,
                   int timeout = 30) {
  for (int i = 0; i < timeout; i++) {
    tick();
    if (dut->tx_st_hvalid && dut->tx_st_sop) {
      uint32_t dw0 = dut->tx_st_hdr[3];
      uint8_t fmt = (dw0 >> 29) & 0x7;
      uint8_t type = (dw0 >> 24) & 0x1F;
      if (fmt == 0b010 && type == 0b01010) {
        uint8_t tag = (dut->tx_st_hdr[1] >> 8) & 0xFF;
        uint64_t data =
            ((uint64_t)dut->tx_st_data[1] << 32) | dut->tx_st_data[0];
        printf("    CplD: tag=0x%02x (exp 0x%02x), data=0x%016lx\n", tag,
               exp_tag, data);
        if (out_data)
          *out_data = data;
        return (tag == exp_tag);
      }
    }
  }
  printf("    Timeout waiting for CplD (tag=0x%02x)\n", exp_tag);
  return false;
}

// Wait for multi-DW CplD and return all data
bool wait_cpld_multi(uint8_t exp_tag, uint64_t *out_data, int num_qw,
                     int timeout = 50) {
  for (int i = 0; i < timeout; i++) {
    tick();
    if (dut->tx_st_hvalid && dut->tx_st_sop) {
      uint32_t dw0 = dut->tx_st_hdr[3];
      uint8_t fmt = (dw0 >> 29) & 0x7;
      uint8_t type = (dw0 >> 24) & 0x1F;
      uint16_t len = dw0 & 0x3FF;
      if (fmt == 0b010 && type == 0b01010) {
        uint8_t tag = (dut->tx_st_hdr[1] >> 8) & 0xFF;
        printf("    CplD: tag=0x%02x (exp 0x%02x), len=%d DW\n", tag, exp_tag,
               len);
        // Extract data from tx_st_data (256 bits = 8 DW = 4 QW)
        for (int q = 0; q < num_qw && q < 4; q++) {
          out_data[q] = ((uint64_t)dut->tx_st_data[q * 2 + 1] << 32) |
                        dut->tx_st_data[q * 2];
          printf("      QW%d: 0x%016lx\n", q, out_data[q]);
        }
        return (tag == exp_tag && len >= num_qw * 2);
      }
    }
  }
  printf("    Timeout waiting for multi-DW CplD (tag=0x%02x)\n", exp_tag);
  return false;
}

// 1-DW MWr exactly as a CPU writel() produces it: Length=1, First BE=F,
// Last BE=0, payload in data DW0 regardless of address bit 2.
void send_mwr32(uint32_t addr, uint32_t data) {
  while (!dut->rx_st_ready)
    tick();
  dut->rx_st_hdr[3] = (0b011 << 29) | (0b00000 << 24) | 1;
  dut->rx_st_hdr[2] = (0x0200 << 16) | 0x0F; // LBE=0, FBE=F
  dut->rx_st_hdr[1] = 0;
  dut->rx_st_hdr[0] = addr & ~3;
  for (int i = 0; i < 8; i++)
    dut->rx_st_data[i] = 0;
  dut->rx_st_data[0] = data;
  dut->rx_st_sop = 1;
  dut->rx_st_eop = 1;
  dut->rx_st_hvalid = 1;
  dut->rx_st_dvalid = 1;
  dut->rx_st_bar = 0;
  tick();
  dut->rx_st_sop = 0;
  dut->rx_st_eop = 0;
  dut->rx_st_hvalid = 0;
  dut->rx_st_dvalid = 0;
}

// 1-DW MRd as a CPU readl() produces it: Length=1, First BE=F, Last BE=0
void send_mrd32(uint32_t addr, uint8_t tag) {
  while (!dut->rx_st_ready)
    tick();
  dut->rx_st_hdr[3] = (0b001 << 29) | (0b00000 << 24) | 1;
  dut->rx_st_hdr[2] = (0x0200 << 16) | (tag << 8) | 0x0F;
  dut->rx_st_hdr[1] = 0;
  dut->rx_st_hdr[0] = addr & ~3;
  dut->rx_st_sop = 1;
  dut->rx_st_eop = 1;
  dut->rx_st_hvalid = 1;
  dut->rx_st_dvalid = 0;
  dut->rx_st_bar = 0;
  tick();
  dut->rx_st_sop = 0;
  dut->rx_st_eop = 0;
  dut->rx_st_hvalid = 0;
  dut->rx_st_dvalid = 0;
}

// Completion header fields as the root complex checks them
struct CplInfo {
  uint8_t tag;
  uint16_t len_dw;
  uint16_t byte_count;
  uint8_t lower_addr;
  uint32_t dw[8];
};

bool wait_cpl_info(uint8_t exp_tag, CplInfo &ci, int timeout = 60) {
  for (int i = 0; i < timeout; i++) {
    tick();
    if (dut->tx_st_hvalid && dut->tx_st_sop) {
      uint32_t dw0 = dut->tx_st_hdr[3];
      if (((dw0 >> 29) & 7) == 0b010 && ((dw0 >> 24) & 0x1F) == 0b01010) {
        ci.tag = (dut->tx_st_hdr[1] >> 8) & 0xFF;
        ci.len_dw = dw0 & 0x3FF;
        ci.byte_count = dut->tx_st_hdr[2] & 0xFFF;
        ci.lower_addr = dut->tx_st_hdr[1] & 0x7F;
        for (int d = 0; d < 8; d++)
          ci.dw[d] = dut->tx_st_data[d];
        return ci.tag == exp_tag;
      }
    }
  }
  return false;
}

// Read one DW with a 1-DW MRd; checks the CplD is exactly 1 DW
bool read_dw(uint32_t addr, uint8_t tag, uint32_t &val) {
  CplInfo ci;
  send_mrd32(addr, tag);
  if (!wait_cpl_info(tag, ci))
    return false;
  val = ci.dw[0];
  return ci.len_dw == 1 && ci.byte_count == 4 && ci.lower_addr == (addr & 0x7F);
}

// Index of the first logged MSI message at or after 'from', -1 if none
int find_msi(size_t from) {
  for (size_t i = from; i < mwr_log.size(); i++)
    if (is_msi_addr(mwr_log[i].addr))
      return (int)i;
  return -1;
}

// Program MSI-X table entry v the way Linux does: 32-bit writel() per DW
void msix_program(int v, uint64_t addr, uint32_t data, bool masked) {
  uint32_t e = 0x8000 + v * 16;
  send_mwr32(e + 0x0, (uint32_t)addr);
  send_mwr32(e + 0x4, (uint32_t)(addr >> 32));
  send_mwr32(e + 0x8, data);
  send_mwr32(e + 0xC, masked ? 1 : 0);
  for (int i = 0; i < 10; i++)
    tick();
}

void dma_start(uint64_t host, uint32_t local, uint32_t len, uint32_t ctrl) {
  send_mwr(0x0010, host);
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0018, local);
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0020, len);
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0000, ctrl);
}

int main(int argc, char **argv) {
  Verilated::commandArgs(argc, argv);
  dut = new Vtop;
  trace = new VerilatedVcdC;
  Verilated::traceEverOn(true);
  dut->trace(trace, 99);
  trace->open("pcie_axi_tb.vcd");

  // Init
  dut->clk = 0;
  dut->rst_n = 0;
  for (int i = 0; i < 4; i++)
    dut->rx_st_hdr[i] = 0;
  for (int i = 0; i < 8; i++)
    dut->rx_st_data[i] = 0;
  dut->rx_st_sop = 0;
  dut->rx_st_eop = 0;
  dut->rx_st_hvalid = 0;
  dut->rx_st_dvalid = 0;
  dut->rx_st_bar = 0;
  dut->tx_st_ready = 1;
  dut->tx_hcrdt_init = 0;
  dut->tx_hcrdt_update = 0;
  dut->tx_dcrdt_init = 0;
  dut->tx_dcrdt_update = 0;
  dut->link_up = 1;
  dut->ltssm_state = 0x11;

  for (int i = 0; i < 10; i++)
    tick();
  dut->rst_n = 1;
  for (int i = 0; i < 50; i++)
    tick();

  // Credits
  dut->tx_hcrdt_init = 0b111;
  dut->tx_dcrdt_init = 0b111;
  tick();
  for (int i = 0; i < 10; i++) {
    dut->tx_hcrdt_update = 0b111;
    dut->tx_hcrdt_update_cnt = 50;
    dut->tx_dcrdt_update = 0b111;
    dut->tx_dcrdt_update_cnt = 500;
    tick();
  }
  dut->tx_hcrdt_update = 0;
  dut->tx_dcrdt_update = 0;
  dut->tx_hcrdt_init = 0;
  dut->tx_dcrdt_init = 0;

  int pass = 0, fail = 0;
  printf("=== PCIe-to-AXI Bridge + DMA Testbench ===\n");
  printf("Address map: 0x0xxx=DMA, 0x1xxx=RAM\n\n");

  //=========================================================================
  // New address map:
  //   0x0000-0x0FFF: DMA registers
  //   0x1000-0x1FFF: RAM (4KB)
  //=========================================================================

  // Test 1: RAM write/read (basic PCIe connectivity test)
  printf("Test 1: RAM write/read\n");
  send_mwr(0x1000, 0xCAFEBABE12345678);
  for (int i = 0; i < 10; i++)
    tick();
  send_mrd(0x1000, 0x10);
  if (wait_cpld(0x10, 0xCAFEBABE12345678)) {
    printf("  PASS\n");
    pass++;
  } else {
    printf("  FAIL\n");
    fail++;
  }

  // Test 2: RAM multiple addresses
  printf("Test 2: RAM multiple addresses\n");
  send_mwr(0x1008, 0x1111222233334444);
  for (int i = 0; i < 10; i++)
    tick();
  send_mrd(0x1008, 0x20);
  if (wait_cpld(0x20, 0x1111222233334444, 30, true)) {
    printf("  PASS\n");
    pass++;
  } else {
    printf("  FAIL\n");
    fail++;
  }

  // Test 3: Debug registers (sniffer at 0x2xxx)
  printf("Test 3: Debug register read (sniffer)\n");
  // Test multiple addresses to verify address decode
  struct {
    uint32_t addr;
    const char *name;
  } dbg_tests[] = {
      {0x2000, "status"},
      {0x2010, "write_ptr"},
      {0x2018, "rx_count"},
  };
  bool dbg_ok = true;
  for (auto &t : dbg_tests) {
    send_mrd(t.addr, 0x25);
    uint64_t dbg_data;
    bool got_cpl = wait_cpld_any(0x25, &dbg_data, 50);
    if (got_cpl) {
      printf("    %s (0x%04x): 0x%016lx\n", t.name, t.addr, dbg_data);
    } else {
      printf("    %s (0x%04x): TIMEOUT\n", t.name, t.addr);
      dbg_ok = false;
    }
  }
  if (dbg_ok) {
    printf("  PASS (debug reads completed)\n");
    pass++;
  } else {
    printf("  FAIL (debug read timeout)\n");
    fail++;
  }

  // Test 4: DMA C2H (RAM -> Host)
  // New register map: 0x10=host_addr(64-bit), 0x18=local_addr, 0x20=length
  printf("Test 4: DMA C2H (RAM -> Host)\n");
  send_mwr(0x1100, 0xAAAABBBBCCCCDDDD); // Put data in RAM at 0x1100
  for (int i = 0; i < 10; i++)
    tick();
  send_mwr(0x0010, 0x80000000); // host_addr (full 64-bit, single write)
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0018, 0x1100); // local_addr
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0020, 8); // length
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0000, 0x3); // start C2H
  for (int i = 0; i < 100; i++)
    tick();
  if (host_mem[0x80000000] == 0xAAAABBBBCCCCDDDD) {
    printf("  [OK] PASS\n");
    pass++;
  } else {
    printf("  [X] FAIL (got 0x%lx)\n", host_mem[0x80000000]);
    fail++;
  }

  // Test 5: DMA H2C (Host -> RAM)
  printf("Test 5: DMA H2C (Host -> RAM)\n");
  host_mem[0x90000000] = 0xDEADBEEF12345678;
  send_mwr(0x0010, 0x90000000); // host_addr (full 64-bit, single write)
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0018, 0x1200); // local_addr
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0020, 8); // length
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0000, 0x1); // start H2C
  for (int i = 0; i < 100; i++)
    tick();
  send_mrd(0x1200, 0x30); // Read from RAM at 0x1200
  if (wait_cpld(0x30, 0xDEADBEEF12345678)) {
    printf("  [OK] PASS\n");
    pass++;
  } else {
    printf("  [X] FAIL\n");
    fail++;
  }

  // Test 6: Multi-DW BAR read (4 DW = 16 bytes = 2 AXI beats)
  printf("Test 6: Multi-DW BAR read (4 DW)\n");
  // Write pattern to RAM at consecutive addresses
  send_mwr(0x1400, 0xAAAABBBBCCCCDDDD);
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x1408, 0x1111222233334444);
  for (int i = 0; i < 10; i++)
    tick();
  // Request 4 DW read (16 bytes)
  send_mrd(0x1400, 0x40, 4); // addr, tag, len=4 DW
  uint64_t multi_data[2];
  if (wait_cpld_multi(0x40, multi_data, 2)) {
    bool ok = (multi_data[0] == 0xAAAABBBBCCCCDDDD) &&
              (multi_data[1] == 0x1111222233334444);
    if (ok) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL (data mismatch)\n");
      fail++;
    }
  } else {
    printf("  [X] FAIL (no CplD)\n");
    fail++;
  }

  // Test 7: Multi-CplD test (64 bytes = 16 DW = 2 CplDs)
  printf("Test 7: Multi-CplD BAR read (64 bytes)\n");
  // Write 64 bytes of test pattern to RAM at 0x1500
  send_mwr(0x1500, 0x0001000200030004); // QW0
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x1508, 0x0005000600070008); // QW1
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x1510, 0x0009000A000B000C); // QW2
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x1518, 0x000D000E000F0010); // QW3
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x1520, 0x0011001200130014); // QW4
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x1528, 0x0015001600170018); // QW5
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x1530, 0x0019001A001B001C); // QW6
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x1538, 0x001D001E001F0020); // QW7
  for (int i = 0; i < 10; i++)
    tick();

  // Request 16 DW (64 bytes) - should get 2 CplDs of 8 DW each
  send_mrd(0x1500, 0x50, 16);
  uint64_t cpl1[4], cpl2[4];
  bool got_cpl1 = wait_cpld_multi(0x50, cpl1, 4);
  bool got_cpl2 = wait_cpld_multi(0x50, cpl2, 4);
  if (got_cpl1 && got_cpl2) {
    bool ok =
        (cpl1[0] == 0x0001000200030004) && (cpl1[3] == 0x000D000E000F0010) &&
        (cpl2[0] == 0x0011001200130014) && (cpl2[3] == 0x001D001E001F0020);
    if (ok) {
      printf("  [OK] PASS (2 CplDs received)\n");
      pass++;
    } else {
      printf("  [X] FAIL (data mismatch)\n");
      printf("    Expected cpl1[0]=0x0001000200030004, got 0x%016lx\n",
             cpl1[0]);
      printf("    Expected cpl2[0]=0x0011001200130014, got 0x%016lx\n",
             cpl2[0]);
      fail++;
    }
  } else {
    printf("  [X] FAIL (didn't receive 2 CplDs)\n");
    fail++;
  }

  // Test 8: 256-byte read (64 DW = 8 CplDs)
  printf("Test 8: Large multi-CplD BAR read (256 bytes)\n");
  // Write pattern: address offset as data at each 8-byte location
  for (int i = 0; i < 32; i++) {
    send_mwr(0x1600 + i * 8, 0x1600 + i * 8); // Store address as data
    for (int j = 0; j < 3; j++)
      tick();
  }
  for (int i = 0; i < 10; i++)
    tick();

  // Request 64 DW (256 bytes) - should get 8 CplDs of 8 DW (32 bytes) each
  send_mrd(0x1600, 0x60, 64);
  int cpld_count = 0;
  bool data_ok = true;
  for (int cpl = 0; cpl < 8 && data_ok; cpl++) {
    uint64_t data[4];
    if (wait_cpld_multi(0x60, data, 4, 100)) {
      cpld_count++;
      // Check first QW of each CplD
      uint64_t expected = 0x1600 + cpl * 32; // Each CplD covers 32 bytes
      if (data[0] != expected) {
        printf("    CplD %d: expected first QW=0x%lx, got 0x%016lx\n", cpl,
               expected, data[0]);
        data_ok = false;
      }
    } else {
      printf("    Timeout waiting for CplD %d\n", cpl);
      data_ok = false;
    }
  }
  if (cpld_count == 8 && data_ok) {
    printf("  [OK] PASS (%d CplDs received)\n", cpld_count);
    pass++;
  } else {
    printf("  [X] FAIL (got %d CplDs, data_ok=%d)\n", cpld_count, data_ok);
    fail++;
  }

  // Test 9: Odd-length read (10 DW = 40 bytes = 1 full CplD + 1 partial)
  printf("Test 9: Odd-length BAR read (10 DW = 40 bytes)\n");
  // Reuse data from 0x1600 area
  send_mrd(0x1600, 0x70, 10); // 10 DW = 40 bytes
  uint64_t odd1[4], odd2[4];
  bool got_odd1 = wait_cpld_multi(0x70, odd1, 4); // First CplD: 8 DW
  bool got_odd2 = wait_cpld_multi(0x70, odd2, 1); // Second CplD: 2 DW
  if (got_odd1 && got_odd2) {
    // First CplD should have 8 DW, second should have 2 DW
    bool ok = (odd1[0] == 0x1600) && (odd2[0] == 0x1620);
    if (ok) {
      printf("  [OK] PASS (8 DW + 2 DW CplDs)\n");
      pass++;
    } else {
      printf("  [X] FAIL (data mismatch: odd1[0]=0x%lx, odd2[0]=0x%lx)\n",
             odd1[0], odd2[0]);
      fail++;
    }
  } else {
    printf("  [X] FAIL (didn't get 2 CplDs: got1=%d got2=%d)\n", got_odd1,
           got_odd2);
    fail++;
  }

  // Test 10: MSI-X interrupt on C2H DMA completion
  // Vector 0 is programmed like Linux does (32-bit writes), then a C2H DMA
  // with irq_en must produce one spec-correct MSI-X MWr AFTER all data MWrs.
  printf("Test 10: DMA with MSI-X interrupt\n");
  {
    bool ok = true;
    // Reset state of the table: vector masked, address/data 0
    uint32_t v = 0xFFFFFFFF;
    ok &= read_dw(0x800C, 0x50, v) && v == 1;
    msix_program(0, 0xFEE01000, 0x42, false);
    uint32_t lo = 0, hi = 1, dat = 0, ctl = 1;
    ok &= read_dw(0x8000, 0x51, lo) && lo == 0xFEE01000;
    ok &= read_dw(0x8004, 0x52, hi) && hi == 0;
    ok &= read_dw(0x8008, 0x53, dat) && dat == 0x42;
    ok &= read_dw(0x800C, 0x54, ctl) && ctl == 0;
    printf("    table[0]: addr=0x%08x_%08x data=0x%x ctrl=0x%x\n", hi, lo, dat,
           ctl);

    for (int q = 0; q < 4; q++) {
      send_mwr(0x1300 + q * 8, 0x5151000000000000ULL | q);
      for (int i = 0; i < 5; i++)
        tick();
    }
    size_t log0 = mwr_log.size();
    dma_start(0xA0000000, 0x1300, 32, 0x7); // start + C2H + irq_en
    for (int i = 0; i < 300 && find_msi(log0) < 0; i++)
      tick();
    int m = find_msi(log0);
    if (m < 0) {
      printf("    no MSI-X message\n");
      ok = false;
    } else {
      const MwrLog &e = mwr_log[m];
      printf("    MSI-X: %s addr=0x%lx len=%u FBE=0x%x LBE=0x%x data=0x%x\n",
             e.hdr4dw ? "4DW" : "3DW", e.addr, e.len_dw, e.fbe, e.lbe, e.dw0);
      ok &= !e.hdr4dw && e.addr == 0xFEE01000 && e.len_dw == 1 &&
            e.fbe == 0xF && e.lbe == 0 && e.dw0 == 0x42;
      // Ordering: every data MWr of this DMA was sent before the message
      int data_mwrs = 0;
      for (size_t i = log0; i < mwr_log.size(); i++) {
        if (!is_msi_addr(mwr_log[i].addr)) {
          data_mwrs++;
          if ((int)i > m) {
            printf("    data MWr after MSI-X!\n");
            ok = false;
          }
        }
      }
      printf("    %d data MWr(s) before the interrupt\n", data_mwrs);
      ok &= data_mwrs > 0;
      // Data must have landed (posted ordering)
      for (int q = 0; q < 4; q++)
        ok &= host_mem[0xA0000000 + q * 8] == (0x5151000000000000ULL | q);
      // Exactly one message
      for (int i = 0; i < 50; i++)
        tick();
      ok &= find_msi(m + 1) < 0;
    }
    if (ok) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL\n");
      fail++;
    }
  }

  // Test 11: PCIe Sniffer control write (clear/start/stop)
  // New interface: control/status both at 0x2000
  // Write [0]=start, [1]=stop, [2]=clear
  // Read  [0]=running, [1]=full
  printf("Test 11: PCIe Sniffer control\n");
  send_mwr(0x2000, 0x4); // Clear
  for (int i = 0; i < 10; i++)
    tick();
  send_mwr(0x2000, 0x1); // Start
  for (int i = 0; i < 10; i++)
    tick();
  // Now read status at 0x2000 - should show running=1 in bit 0
  send_mrd(0x2000, 0x80);
  uint64_t status_data;
  if (wait_cpld_any(0x80, &status_data)) {
    uint32_t status = (uint32_t)status_data;
    bool running = status & 1;
    printf("    Status: 0x%08x, running=%d\n", status, running);
    if (running) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL (sniffer not running after start)\n");
      fail++;
    }
  } else {
    printf("  [X] FAIL (no status response)\n");
    fail++;
  }
  send_mwr(0x2000, 0x2); // Stop
  for (int i = 0; i < 10; i++)
    tick();

  // Test 12: AXI Slave Sniffer (watches BAR access)
  printf("Test 12: AXI Slave Sniffer\n");
  // Clear and start AXI slave sniffer at 0x4000
  send_mwr(0x4000, 0x4); // Clear
  for (int i = 0; i < 10; i++)
    tick();
  send_mwr(0x4000, 0x1); // Start
  for (int i = 0; i < 10; i++)
    tick();

  // Check running
  send_mrd(0x4000, 0x81);
  if (wait_cpld_any(0x81, &status_data)) {
    bool running = status_data & 1;
    printf("    Status: 0x%lx, running=%d\n", status_data, running);
    if (!running) {
      printf("  [X] FAIL (not running after start)\n");
      fail++;
      goto test13;
    }
  } else {
    printf("  [X] FAIL (no status response)\n");
    fail++;
    goto test13;
  }

  // Do a RAM write - this should be captured
  send_mwr(0x1000, 0xABCD1234);
  for (int i = 0; i < 10; i++)
    tick();

  // Stop and check entry count
  send_mwr(0x4000, 0x2); // Stop
  for (int i = 0; i < 10; i++)
    tick();

  send_mrd(0x4010, 0x82); // Read entry_count
  if (wait_cpld_any(0x82, &status_data)) {
    printf("    Entry count: %lu\n", status_data);
    if (status_data > 0) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL (no entries captured)\n");
      fail++;
    }
  } else {
    printf("  [X] FAIL (no entry_count response)\n");
    fail++;
  }

test13:
  // Test 13: AXI Master Sniffer (watches DMA to host)
  printf("Test 13: AXI Master Sniffer\n");
  // Clear and start AXI master sniffer at 0x6000
  send_mwr(0x6000, 0x4); // Clear
  for (int i = 0; i < 10; i++)
    tick();
  send_mwr(0x6000, 0x1); // Start
  for (int i = 0; i < 10; i++)
    tick();

  // Check running
  send_mrd(0x6000, 0x83);
  if (wait_cpld_any(0x83, &status_data)) {
    bool running = status_data & 1;
    printf("    Status: 0x%lx, running=%d\n", status_data, running);
    if (!running) {
      printf("  [X] FAIL (not running after start)\n");
      fail++;
      goto done;
    }
  } else {
    printf("  [X] FAIL (no status response)\n");
    fail++;
    goto done;
  }

  // Trigger a DMA C2H (this generates AXI master traffic)
  // C2H = Card to Host = read from local RAM, write to host memory
  // Setup: write pattern to RAM, configure DMA, start
  send_mwr(0x1000, 0xD0AD0AD0); // Data to transfer
  for (int i = 0; i < 10; i++)
    tick();
  send_mwr(0x0010, 0x200000); // host_addr
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0018, 0x1000); // local_addr (RAM)
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0020, 8); // length = 8 bytes
  for (int i = 0; i < 5; i++)
    tick();
  send_mwr(0x0000, 0x3); // Start C2H (dir=1, start=1)
  for (int i = 0; i < 200; i++)
    tick(); // Wait longer for DMA

  // Stop and check counts
  send_mwr(0x6000, 0x2); // Stop
  for (int i = 0; i < 10; i++)
    tick();

  // Check aw_count (AW transactions seen)
  send_mrd(0x6018, 0x85); // Read aw_count
  if (wait_cpld_any(0x85, &status_data)) {
    printf("    AW count: %lu\n", status_data);
  }

  send_mrd(0x6010, 0x84); // Read entry_count
  if (wait_cpld_any(0x84, &status_data)) {
    printf("    Entry count: %lu\n", status_data);
    if (status_data > 0) {
      // Read first trace entry to verify new burst fields
      // Entry 0 is at 0x6040 (0x6000 + 0x40)
      // QW0: {24'b0, len[7:0], addr[31:0]}
      // QW2: {beat_num[15:0], timestamp[31:0], 16'b0}
      // QW3: {48'b0, last, channel, phase[1:0], strb_resp[7:0]}

      uint64_t qw0, qw2, qw3;
      send_mrd(0x6040, 0x86); // QW0
      if (wait_cpld_any(0x86, &qw0)) {
        uint32_t addr = qw0 & 0xFFFFFFFF;
        uint8_t len = (qw0 >> 32) & 0xFF;
        printf("    Entry 0 QW0: addr=0x%08x, len=%d (burst=%d beats)\n", addr,
               len, len + 1);
      }

      send_mrd(0x6050, 0x87); // QW2
      if (wait_cpld_any(0x87, &qw2)) {
        uint32_t timestamp = (qw2 >> 16) & 0xFFFFFFFF;
        uint16_t beat_num = (qw2 >> 48) & 0xFFFF;
        printf("    Entry 0 QW2: timestamp=%u, beat_num=%d\n", timestamp,
               beat_num);
      }

      send_mrd(0x6058, 0x88); // QW3
      if (wait_cpld_any(0x88, &qw3)) {
        uint8_t strb_resp = qw3 & 0xFF;
        uint8_t phase = (qw3 >> 8) & 0x3;
        uint8_t channel = (qw3 >> 10) & 0x1;
        uint8_t last = (qw3 >> 11) & 0x1;
        const char *phase_str[] = {"addr", "data", "resp", "?"};
        const char *chan_str[] = {"Write", "Read"};
        printf("    Entry 0 QW3: %s %s, last=%d, strb/resp=0x%02x\n",
               chan_str[channel], phase_str[phase], last, strb_resp);
      }

      printf("  [OK] PASS\n");
      pass++;
    } else {
      // Check if host_mem got the DMA write
      if (host_mem.count(0x200000) && host_mem[0x200000] != 0) {
        printf("    Note: DMA worked (host_mem[0x200000]=0x%lx) but sniffer "
               "didn't capture\n",
               host_mem[0x200000]);
      }
      printf("  [X] FAIL (no DMA entries captured)\n");
      fail++;
    }
  } else {
    printf("  [X] FAIL (no entry_count response)\n");
    fail++;
  }

  // Test 14: 32-bit BAR access (CPU writel/readl)
  // 1-DW requests must hit the right DW of the 64-bit word, and the CplD for
  // a 1-DW read must have Length=1, Byte Count=4, Lower Address = offset.
  printf("Test 14: 32-bit BAR access (1-DW MWr/MRd)\n");
  {
    bool ok = true;
    send_mwr(0x1500, 0x1111111122222222ULL);
    for (int i = 0; i < 10; i++)
      tick();
    send_mwr32(0x1504, 0xAAAAAAAA); // upper DW only
    for (int i = 0; i < 10; i++)
      tick();
    send_mwr32(0x1500, 0xBBBBBBBB); // lower DW only
    for (int i = 0; i < 10; i++)
      tick();
    send_mrd(0x1500, 0x60);
    uint64_t q = 0;
    ok &= wait_cpld_any(0x60, &q) && q == 0xAAAAAAAABBBBBBBBULL;
    uint32_t lo = 0, hi = 0;
    ok &= read_dw(0x1500, 0x61, lo) && lo == 0xBBBBBBBB;
    ok &= read_dw(0x1504, 0x62, hi) && hi == 0xAAAAAAAA;
    printf("    QW=0x%016lx DW0=0x%08x DW1=0x%08x\n", q, lo, hi);
    if (ok) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL\n");
      fail++;
    }
  }

  // Test 15: Completion header fields for multi-CplD and odd-length reads
  printf("Test 15: CplD Length/Byte Count/Lower Address\n");
  {
    bool ok = true;
    CplInfo a, b, c;
    // 64 B read at 0x1000 -> 2 CplDs: (8 DW, BC 64, LA 0x00), (8, 32, 0x20)
    send_mrd(0x1000, 0x63, 16);
    ok &= wait_cpl_info(0x63, a) && a.len_dw == 8 && a.byte_count == 64 &&
          a.lower_addr == 0x00;
    ok &= wait_cpl_info(0x63, b) && b.len_dw == 8 && b.byte_count == 32 &&
          b.lower_addr == 0x20;
    printf("    64B: [len=%u bc=%u la=0x%02x] [len=%u bc=%u la=0x%02x]\n",
           a.len_dw, a.byte_count, a.lower_addr, b.len_dw, b.byte_count,
           b.lower_addr);
    // 3 DW read -> one CplD of exactly 3 DW
    send_mrd(0x1500, 0x64, 3);
    ok &= wait_cpl_info(0x64, c) && c.len_dw == 3 && c.byte_count == 12;
    printf("    3DW: [len=%u bc=%u]\n", c.len_dw, c.byte_count);
    if (ok) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL\n");
      fail++;
    }
  }

  // Test 16: Masked vector -> pending bit; unmask -> message, pending clear
  printf("Test 16: MSI-X mask and Pending Bit Array\n");
  {
    bool ok = true;
    msix_program(0, 0xFEE02000, 0x77, true);
    host_mem[0xB0000000] = 0x1234;
    size_t log0 = mwr_log.size();
    dma_start(0xB0000000, 0x1600, 8, 0x5); // H2C + irq_en
    for (int i = 0; i < 300; i++)
      tick();
    ok &= find_msi(log0) < 0;
    uint32_t pba = 0;
    ok &= read_dw(0x8800, 0x65, pba) && pba == 1;
    printf("    masked: msi=%s PBA=0x%x\n",
           find_msi(log0) < 0 ? "none" : "SENT", pba);
    send_mwr32(0x800C, 0); // unmask
    for (int i = 0; i < 50 && find_msi(log0) < 0; i++)
      tick();
    int m = find_msi(log0);
    ok &= m >= 0 && mwr_log[m].dw0 == 0x77 && mwr_log[m].addr == 0xFEE02000;
    ok &= read_dw(0x8800, 0x66, pba) && pba == 0;
    printf("    unmasked: msi=%s PBA=0x%x\n", m >= 0 ? "sent" : "none", pba);
    if (ok) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL\n");
      fail++;
    }
  }

  // Test 17: irq_en=0 -> no message; 64-bit message address -> 4DW header
  printf("Test 17: irq_en gating and 64-bit MSI-X address\n");
  {
    bool ok = true;
    msix_program(0, 0x00000001FEE03000ULL, 0x99, false);
    size_t log0 = mwr_log.size();
    dma_start(0xB0000000, 0x1600, 8, 0x1); // H2C, irq_en=0
    for (int i = 0; i < 300; i++)
      tick();
    bool none = true;
    for (size_t i = log0; i < mwr_log.size(); i++)
      none &= mwr_log[i].dw0 != 0x99;
    ok &= none;
    dma_start(0xB0000000, 0x1600, 8, 0x5); // H2C + irq_en
    const MwrLog *e = nullptr;
    for (int i = 0; i < 300 && !e; i++) {
      tick();
      for (size_t j = log0; j < mwr_log.size(); j++)
        if (mwr_log[j].addr == 0x00000001FEE03000ULL)
          e = &mwr_log[j];
    }
    ok &= e && e->hdr4dw && e->len_dw == 1 && e->fbe == 0xF && e->lbe == 0 &&
          e->dw0 == 0x99;
    printf("    irq_en=0: %s; 64-bit: %s\n", none ? "no msg" : "MSG SENT",
           e ? (e->hdr4dw ? "4DW ok" : "3DW (wrong)") : "none");
    if (ok) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL\n");
      fail++;
    }
  }

  // Test 18: Address decode - 0x8000 no longer aliases DMA, unmapped reads 0
  printf("Test 18: Address decode (MSI-X region, unmapped space)\n");
  {
    bool ok = true;
    send_mwr(0x0010, 0x1122334455667788ULL); // DMA host_addr
    for (int i = 0; i < 10; i++)
      tick();
    send_mwr(0x8010, 0xFFFFFFFF00000000ULL); // table[1] addr, not DMA
    for (int i = 0; i < 10; i++)
      tick();
    send_mwr(0x9000, 0xDEADDEADDEADDEADULL); // unmapped: ignored
    for (int i = 0; i < 10; i++)
      tick();
    uint64_t q = 0;
    send_mrd(0x0010, 0x67);
    ok &= wait_cpld_any(0x67, &q) && q == 0x1122334455667788ULL;
    send_mrd(0x9000, 0x68);
    ok &= wait_cpld_any(0x68, &q) && q == 0;
    send_mrd(0xF008, 0x69);
    ok &= wait_cpld_any(0x69, &q) && q == 0;
    if (ok) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL\n");
      fail++;
    }
  }

  // Test 19: C2H with completion write-back
  // Record {seq, dir=1, done=1} lands at wb_addr after every data MWr.
  printf("Test 19: C2H completion write-back\n");
  {
    bool ok = true;
    const uint64_t WB = 0x1C0000000ULL;
    uint64_t seq0 = 0;
    send_mrd(0x0038, 0x70);
    ok &= wait_cpld_any(0x70, &seq0);
    for (int q = 0; q < 16; q++) {
      send_mwr(0x1700 + q * 8, 0x1919000000000000ULL | q);
      for (int i = 0; i < 5; i++)
        tick();
    }
    host_mem.erase(WB);
    send_mwr(0x0030, WB);
    for (int i = 0; i < 5; i++)
      tick();
    size_t log0 = mwr_log.size();
    dma_start(0x1A0000000ULL, 0x1700, 128, 0xB); // start + C2H + wb_en
    int wb_idx = -1;
    for (int i = 0; i < 300 && wb_idx < 0; i++) {
      tick();
      for (size_t j = log0; j < mwr_log.size(); j++)
        if (mwr_log[j].addr == WB)
          wb_idx = (int)j;
    }
    uint64_t exp = ((seq0 + 1) << 32) | 0x3;
    ok &= wb_idx >= 0 && host_mem.count(WB) && host_mem[WB] == exp;
    int data_before = 0;
    for (size_t j = log0; j < mwr_log.size(); j++) {
      if (mwr_log[j].addr == WB || is_msi_addr(mwr_log[j].addr))
        continue;
      if ((int)j > wb_idx)
        ok = false; // data after the record
      else
        data_before++;
    }
    ok &= data_before == 4; // 128 B = 4 x 32 B MWr
    for (int q = 0; q < 16; q++)
      ok &= host_mem[0x1A0000000ULL + q * 8] == (0x1919000000000000ULL | q);
    uint64_t seq1 = 0, st = 0;
    send_mrd(0x0038, 0x71);
    ok &= wait_cpld_any(0x71, &seq1) && seq1 == seq0 + 1;
    send_mrd(0x0008, 0x72);
    ok &= wait_cpld_any(0x72, &st) && (st & 2);
    printf("    record=0x%016lx (exp 0x%016lx), %d data MWr before it, "
           "seq %lu->%lu\n",
           host_mem.count(WB) ? host_mem[WB] : 0, exp, data_before, seq0, seq1);
    if (ok) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL\n");
      fail++;
    }
  }

  // Test 20: H2C with write-back and MSI-X: data -> record -> interrupt
  printf("Test 20: H2C write-back + MSI-X ordering\n");
  {
    bool ok = true;
    const uint64_t WB = 0x1C0000040ULL;
    msix_program(0, 0xFEE04000, 0x55, false);
    host_mem[0x1B0000000ULL] = 0x2020202020202020ULL;
    host_mem.erase(WB);
    send_mwr(0x0030, WB);
    for (int i = 0; i < 5; i++)
      tick();
    uint64_t seq0 = 0;
    send_mrd(0x0038, 0x73);
    ok &= wait_cpld_any(0x73, &seq0);
    size_t log0 = mwr_log.size();
    dma_start(0x1B0000000ULL, 0x1780, 8, 0xD); // start + H2C + irq + wb
    for (int i = 0; i < 400 && find_msi(log0) < 0; i++)
      tick();
    int msi = find_msi(log0), wb_idx = -1;
    for (size_t j = log0; j < mwr_log.size(); j++)
      if (mwr_log[j].addr == WB)
        wb_idx = (int)j;
    ok &= wb_idx >= 0 && msi > wb_idx;
    ok &= host_mem.count(WB) && host_mem[WB] == (((seq0 + 1) << 32) | 0x1);
    ok &= msi >= 0 && mwr_log[msi].dw0 == 0x55;
    uint64_t q = 0;
    send_mrd(0x1780, 0x74);
    ok &= wait_cpld_any(0x74, &q) && q == 0x2020202020202020ULL;
    printf("    record@%d MSI-X@%d record=0x%016lx\n", wb_idx, msi,
           host_mem.count(WB) ? host_mem[WB] : 0);
    if (ok) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL\n");
      fail++;
    }
  }

  // Test 21: wb_en=0 -> no record write (n-1 behaviour), seq still counts
  printf("Test 21: write-back disabled\n");
  {
    bool ok = true;
    const uint64_t WB = 0x1C0000080ULL;
    host_mem.erase(WB);
    send_mwr(0x0030, WB);
    for (int i = 0; i < 5; i++)
      tick();
    uint64_t seq0 = 0, seq1 = 0, st = 0;
    send_mrd(0x0038, 0x75);
    ok &= wait_cpld_any(0x75, &seq0);
    size_t log0 = mwr_log.size();
    dma_start(0x1A0000000ULL, 0x1700, 32, 0x3); // C2H, no wb, no irq
    for (int i = 0; i < 300; i++)
      tick();
    for (size_t j = log0; j < mwr_log.size(); j++)
      ok &= mwr_log[j].addr != WB && !is_msi_addr(mwr_log[j].addr);
    ok &= !host_mem.count(WB);
    send_mrd(0x0008, 0x76);
    ok &= wait_cpld_any(0x76, &st) && (st & 2);
    send_mrd(0x0038, 0x77);
    ok &= wait_cpld_any(0x77, &seq1) && seq1 == seq0 + 1;
    if (ok) {
      printf("  [OK] PASS\n");
      pass++;
    } else {
      printf("  [X] FAIL\n");
      fail++;
    }
  }

done:
  printf("\n=== Results: %d passed, %d failed ===\n", pass, fail);

  trace->close();
  delete trace;
  delete dut;
  return fail > 0 ? 1 : 0;
}
