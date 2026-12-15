// msix_table Unit Test
//
// Checks the MSI-X Table / PBA against PCIe Base Spec 6.8.2:
//   * reset: every vector masked, address/data 0, PBA 0
//   * DW-granular programming via wstrb (Linux writes the table with writel)
//   * Message Address bits [1:0] are read-only 0
//   * masked or unprogrammed vector: request is held in the PBA, no message
//   * unmask: held request is sent exactly once, PBA bit clears
//   * message waits for msix_ready (bridge TX busy) and stays stable
//   * several vectors pending: lowest-numbered first, each sent once
//   * a request in the cycle its message is accepted is kept (2nd message);
//     requests while the bit is already pending coalesce (PBA is one bit)

#include "Vmsix_table.h"
#include <cstdint>
#include <cstdio>
#include <vector>
#include <verilated.h>

static Vmsix_table *dut;
static int pass = 0, fail = 0;

struct Msg {
  uint64_t addr;
  uint32_t data;
};
static std::vector<Msg> msgs;
static bool auto_ready = true; // bridge accepts messages immediately
static bool unstable = false;  // valid/addr/data changed while waiting

static uint64_t held_addr;
static uint32_t held_data;
static bool held_valid = false;

static void tick() {
  dut->clk = 0;
  dut->eval();
  // Model the bridge: one-cycle msix_ready pulse a cycle after valid
  bool accept = dut->msix_valid && dut->msix_ready;
  if (accept)
    msgs.push_back({dut->msix_addr, dut->msix_data});
  if (held_valid && !accept &&
      (!dut->msix_valid || dut->msix_addr != held_addr ||
       dut->msix_data != held_data))
    unstable = true;
  held_valid = dut->msix_valid && !accept;
  held_addr = dut->msix_addr;
  held_data = dut->msix_data;
  dut->clk = 1;
  dut->eval();
  dut->msix_ready = auto_ready && dut->msix_valid && !dut->msix_ready;
  dut->irq = 0;
}

static void ticks(int n) {
  for (int i = 0; i < n; i++)
    tick();
}

static void check(const char *name, bool ok) {
  printf("  %s %s\n", ok ? "[OK] PASS" : "[X] FAIL", name);
  (ok ? pass : fail)++;
}

// AXI-Lite write: one beat, wait for B
static void axi_write(uint32_t addr, uint64_t data, uint8_t strb) {
  dut->s_axi_awaddr = addr;
  dut->s_axi_wdata = data;
  dut->s_axi_wstrb = strb;
  dut->s_axi_awvalid = 1;
  dut->s_axi_wvalid = 1;
  dut->s_axi_bready = 1;
  for (int i = 0; i < 20 && !dut->s_axi_awready; i++)
    tick();
  tick();
  dut->s_axi_awvalid = 0;
  dut->s_axi_wvalid = 0;
  for (int i = 0; i < 20 && !dut->s_axi_bvalid; i++)
    tick();
  tick();
  dut->s_axi_bready = 0;
}

// 32-bit writel(): the bridge puts a DW at offset +4 in wdata[63:32]
static void writel(uint32_t addr, uint32_t v) {
  if (addr & 4)
    axi_write(addr & ~7u, (uint64_t)v << 32, 0xF0);
  else
    axi_write(addr & ~7u, v, 0x0F);
}

static uint64_t axi_read(uint32_t addr) {
  dut->s_axi_araddr = addr;
  dut->s_axi_arvalid = 1;
  dut->s_axi_rready = 1;
  for (int i = 0; i < 20 && !dut->s_axi_arready; i++)
    tick();
  tick();
  dut->s_axi_arvalid = 0;
  for (int i = 0; i < 20 && !dut->s_axi_rvalid; i++)
    tick();
  uint64_t v = dut->s_axi_rdata;
  tick();
  dut->s_axi_rready = 0;
  return v;
}

static uint32_t readl(uint32_t addr) {
  uint64_t q = axi_read(addr & ~7u);
  return (addr & 4) ? (uint32_t)(q >> 32) : (uint32_t)q;
}

static void program(int v, uint64_t addr, uint32_t data, bool masked) {
  uint32_t e = v * 16;
  writel(e + 0, (uint32_t)addr);
  writel(e + 4, (uint32_t)(addr >> 32));
  writel(e + 8, data);
  writel(e + 12, masked ? 1 : 0);
}

static void irq(unsigned mask) {
  dut->irq = mask;
  tick();
}

int main(int argc, char **argv) {
  Verilated::commandArgs(argc, argv);
  dut = new Vmsix_table;

  dut->rst_n = 0;
  dut->s_axi_awvalid = dut->s_axi_wvalid = dut->s_axi_arvalid = 0;
  dut->s_axi_bready = dut->s_axi_rready = 0;
  dut->irq = 0;
  dut->msix_ready = 0;
  ticks(5);
  dut->rst_n = 1;
  ticks(2);

  printf("Test 1: reset state\n");
  {
    bool ok = true;
    for (int v = 0; v < 4; v++) {
      ok &= readl(v * 16 + 0) == 0 && readl(v * 16 + 4) == 0;
      ok &= readl(v * 16 + 8) == 0 && readl(v * 16 + 12) == 1;
    }
    ok &= axi_read(0x800) == 0;
    check("all vectors masked, address/data 0, PBA 0", ok);
  }

  printf("Test 2: DW-granular programming (writel)\n");
  {
    program(1, 0x00000012FEE0100FULL, 0xCAFE0001, true);
    bool ok = readl(16 + 0) == 0xFEE0100C; // bits [1:0] read 0
    ok &= readl(16 + 4) == 0x12;
    ok &= readl(16 + 8) == 0xCAFE0001;
    ok &= readl(16 + 12) == 1;
    // Other entries untouched
    ok &= readl(0) == 0 && readl(32 + 8) == 0;
    // 64-bit write of QW0 and byte write to data
    axi_write(32, 0x00000000FEE02000ULL, 0xFF);
    axi_write(40, 0xAB, 0x01);
    ok &= axi_read(32) == 0x00000000FEE02000ULL && readl(40) == 0xAB;
    check("entry DWs, Message Address [1:0] = 0, byte strobes", ok);
  }

  printf("Test 3: masked vector holds request in PBA\n");
  {
    msgs.clear();
    program(0, 0xFEE00000, 0x10, true);
    irq(1);
    ticks(20);
    bool ok = msgs.empty() && axi_read(0x800) == 1;
    check("no message, PBA bit 0 set", ok);

    writel(12, 0); // unmask
    ticks(20);
    ok = msgs.size() == 1 && msgs[0].addr == 0xFEE00000 && msgs[0].data == 0x10;
    ok &= axi_read(0x800) == 0;
    check("unmask sends it once, PBA bit 0 clears", ok);
  }

  printf("Test 4: unprogrammed (address 0) vector is never sent\n");
  {
    msgs.clear();
    program(3, 0, 0x33, false);
    irq(1 << 3);
    ticks(20);
    bool ok = msgs.empty() && axi_read(0x800) == 0x8;
    program(3, 0xFEE03000, 0x33, false);
    ticks(20);
    ok &= msgs.size() == 1 && msgs[0].data == 0x33 && axi_read(0x800) == 0;
    check("held until an address is programmed", ok);
  }

  printf("Test 5: message waits for msix_ready and stays stable\n");
  {
    msgs.clear();
    unstable = false;
    auto_ready = false;
    irq(1);
    ticks(30);
    bool ok = msgs.empty() && dut->msix_valid && axi_read(0x800) == 1;
    // Reprogramming while the message waits must not change it
    writel(8, 0x99);
    ticks(5);
    auto_ready = true;
    ticks(10);
    ok &= msgs.size() == 1 && msgs[0].data == 0x10 && !unstable;
    ok &= axi_read(0x800) == 0;
    check("held valid with stable addr/data until accepted", ok);
    writel(8, 0x10);
  }

  printf("Test 6: several vectors pending -> lowest first, each once\n");
  {
    msgs.clear();
    writel(16 + 12, 0); // unmask vector 1
    writel(32 + 12, 0); // unmask vector 2 (addr 0xFEE02000, data 0xAB)
    auto_ready = false;
    irq(0x7);
    ticks(5);
    auto_ready = true;
    ticks(30);
    bool ok = msgs.size() == 3;
    ok = ok && msgs[0].data == 0x10 && msgs[1].data == 0xCAFE0001 &&
         msgs[2].data == 0xAB;
    ok &= axi_read(0x800) == 0;
    check("order 0,1,2 and PBA clear", ok);
  }

  printf("Test 7: requests while pending coalesce; request in the accept "
         "cycle is kept\n");
  {
    msgs.clear();
    auto_ready = false;
    irq(1);
    ticks(3);
    irq(1); // pending bit already set: coalesces (PBA is one bit)
    auto_ready = true;
    ticks(30);
    bool ok = msgs.size() == 1;

    msgs.clear();
    auto_ready = false;
    irq(1);
    ticks(3);
    // Bridge accepts exactly when a new request arrives
    dut->msix_ready = 1;
    dut->irq = 1;
    tick();
    auto_ready = true;
    ticks(30);
    ok &= msgs.size() == 2 && axi_read(0x800) == 0;
    check("coalesced = 1 message; accept-cycle request = 2nd message", ok);
  }

  printf("Test 8: unmapped offsets read 0, writes ignored\n");
  {
    axi_write(0x100, ~0ULL, 0xFF);
    axi_write(0x800, ~0ULL, 0xFF); // PBA is read-only
    bool ok =
        axi_read(0x100) == 0 && axi_read(0x800) == 0 && axi_read(0xFF8) == 0;
    check("0x100 / PBA write / 0xFF8", ok);
  }

  printf("\n=== Results: %d passed, %d failed ===\n", pass, fail);
  delete dut;
  return fail > 0 ? 1 : 0;
}
