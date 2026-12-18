// rtile_crdt Unit Test
//
// Checks the R-Tile credit protocol as implemented by Intel's R-Tile example
// application (altpcied_hwtcl.sv):
//   RX: per type, init held until init_ack; then one update advertising 0
//       (= infinite) credits; then init deasserted.
//   TX: init acked; CPL credits tracked from PACKED counts
//       (hdr update_cnt[5:4], data update_cnt[11:8] for CPL).

#include "Vrtile_crdt.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <verilated.h>

static Vrtile_crdt *dut;
static int cycle = 0;
static int pass = 0, fail = 0;

static void tick() {
  dut->clk = 0;
  dut->eval();
  dut->clk = 1;
  dut->eval();
  cycle++;
}

static void reset() {
  dut->rst_n = 0;
  dut->rx_hcrdt_init_ack = 0;
  dut->rx_dcrdt_init_ack = 0;
  dut->tx_hcrdt_init = 0;
  dut->tx_hcrdt_update = 0;
  dut->tx_hcrdt_update_cnt = 0;
  dut->tx_dcrdt_init = 0;
  dut->tx_dcrdt_update = 0;
  dut->tx_dcrdt_update_cnt = 0;
  dut->tx_use = 0;
  dut->tx_use_type = 0;
  dut->tx_use_d = 0;
  for (int i = 0; i < 5; i++)
    tick();
  dut->rst_n = 1;
  tick();
}

static void check(const char *name, bool ok, const std::string &detail = "") {
  printf("  %s %s %s\n", ok ? "[OK] PASS" : "[X] FAIL", name, detail.c_str());
  (ok ? pass : fail)++;
}

// Ack init like the HIP: ack follows init (combinationally sampled here)
static void hip_ack(uint8_t hmask, uint8_t dmask) {
  dut->rx_hcrdt_init_ack = dut->rx_hcrdt_init & hmask;
  dut->rx_dcrdt_init_ack = dut->rx_dcrdt_init & dmask;
}

// Run the RX credit init with the given ack masks; records what was advertised
struct RxObs {
  int h_updates[3] = {0, 0, 0}, d_updates[3] = {0, 0, 0};
  bool nonzero_cnt = false, update_before_ack = false;
};

static RxObs run_rx_init(int cycles, uint8_t hmask, uint8_t dmask,
                         int ack_after = 0) {
  RxObs o;
  uint8_t hacked = 0, dacked = 0;
  for (int i = 0; i < cycles; i++) {
    if (i >= ack_after)
      hip_ack(hmask, dmask);
    else
      hip_ack(0, 0);
    dut->eval();
    for (int t = 0; t < 3; t++) {
      if (dut->rx_hcrdt_update >> t & 1) {
        o.h_updates[t]++;
        if (!(hacked >> t & 1))
          o.update_before_ack = true;
      }
      if (dut->rx_dcrdt_update >> t & 1) {
        o.d_updates[t]++;
        if (!(dacked >> t & 1))
          o.update_before_ack = true;
      }
    }
    if (dut->rx_hcrdt_update_cnt || dut->rx_dcrdt_update_cnt)
      o.nonzero_cnt = true;
    hacked |= dut->rx_hcrdt_init & dut->rx_hcrdt_init_ack;
    dacked |= dut->rx_dcrdt_init & dut->rx_dcrdt_init_ack;
    tick();
  }
  return o;
}

int main(int argc, char **argv) {
  Verilated::commandArgs(argc, argv);
  dut = new Vrtile_crdt;
  printf("=== rtile_crdt Unit Test ===\n\n");

  //-------------------------------------------------------------------------
  printf("Test 1: RX init is held until the HIP acks (no early updates)\n");
  reset();
  {
    RxObs o = run_rx_init(40, 0, 0); // never ack
    bool held = dut->rx_hcrdt_init == 0x7 && dut->rx_dcrdt_init == 0x7;
    int ups = 0;
    for (int t = 0; t < 3; t++)
      ups += o.h_updates[t] + o.d_updates[t];
    check("init held, no updates, not done",
          held && ups == 0 && !dut->init_done);
  }

  //-------------------------------------------------------------------------
  printf("\nTest 2: after ack: one update per type advertising 0 (infinite)\n");
  reset();
  {
    RxObs o = run_rx_init(40, 0x7, 0x7, 10);
    bool one_each = true;
    for (int t = 0; t < 3; t++)
      one_each &= (o.h_updates[t] == 1 && o.d_updates[t] == 1);
    char d[128];
    snprintf(d, sizeof(d), "(h=%d/%d/%d d=%d/%d/%d nonzero_cnt=%d early=%d)",
             o.h_updates[0], o.h_updates[1], o.h_updates[2], o.d_updates[0],
             o.d_updates[1], o.d_updates[2], o.nonzero_cnt,
             o.update_before_ack);
    check("exactly one update/type, cnt 0, none before ack",
          one_each && !o.nonzero_cnt && !o.update_before_ack, d);
    check("init deasserted and init_done",
          dut->rx_hcrdt_init == 0 && dut->rx_dcrdt_init == 0 && dut->init_done);
  }

  //-------------------------------------------------------------------------
  printf("\nTest 3: credit types complete independently\n");
  reset();
  {
    RxObs o = run_rx_init(40, 0x2, 0x2, 0); // only NP acked
    bool ok = o.h_updates[1] == 1 && o.d_updates[1] == 1 &&
              o.h_updates[0] == 0 && o.h_updates[2] == 0 &&
              (dut->rx_hcrdt_init == 0x5) && (dut->rx_dcrdt_init == 0x5) &&
              !dut->init_done;
    check("NP done, P/CPL still waiting for ack", ok);
  }

  //-------------------------------------------------------------------------
  printf("\nTest 4: TX credit init ack\n");
  reset();
  dut->tx_hcrdt_init = 0x7;
  dut->tx_dcrdt_init = 0x7;
  tick();
  check("tx init acked",
        dut->tx_hcrdt_init_ack == 0x7 && dut->tx_dcrdt_init_ack == 0x7);
  dut->tx_hcrdt_init = 0;
  dut->tx_dcrdt_init = 0;
  tick();

  // TX credit helpers: per-type state as the TX arbiter sees it
  auto h_ok = [&](int t) { return (dut->tx_h_ok >> t) & 1; };
  auto d_inf = [&](int t) { return (dut->tx_d_inf >> t) & 1; };
  auto d_av = [&](int t) {
    return (int)((dut->tx_d_avail >> (16 * t)) & 0xFFFF);
  };
  auto status_h = [&](int t) {
    uint64_t w = ((uint64_t)dut->tx_status[1] << 32) | dut->tx_status[0];
    return (int)((w >> (t * 20 + 10)) & 0x3F);
  };
  auto early = [&]() { return (int)(dut->tx_status[2] & 0xFFFF); };
  auto use = [&](int t, int d) {
    dut->tx_use = 1;
    dut->tx_use_type = t;
    dut->tx_use_d = d;
    tick();
    dut->tx_use = 0;
    tick();
  };
  // UG-20316 4.3.1.2.2 init for all types: init, (ack), updates while init
  // is high (hdr[t] / data[t] credits, 0 = one update of 0 = infinite), drop
  // init 2 cycles after the last update
  auto tx_init = [&](const int hdr[3], const int dat[3]) {
    dut->tx_hcrdt_init = dut->tx_dcrdt_init = 0x7;
    tick();
    int h[3] = {hdr[0], hdr[1], hdr[2]}, d[3] = {dat[0], dat[1], dat[2]};
    bool first = true;
    for (;;) {
      uint32_t hu = 0, hc = 0, du = 0, dc = 0;
      for (int t = 0; t < 3; t++) {
        if (first || h[t] > 0) {
          int n = std::min(h[t], 3);
          hu |= 1u << t;
          hc |= (uint32_t)n << (2 * t);
          h[t] -= n;
        }
        if (first || d[t] > 0) {
          int n = std::min(d[t], 15);
          du |= 1u << t;
          dc |= (uint32_t)n << (4 * t);
          d[t] -= n;
        }
      }
      first = false;
      if (!hu && !du)
        break;
      dut->tx_hcrdt_update = hu;
      dut->tx_hcrdt_update_cnt = hc;
      dut->tx_dcrdt_update = du;
      dut->tx_dcrdt_update_cnt = dc;
      tick();
    }
    dut->tx_hcrdt_update = dut->tx_dcrdt_update = 0;
    tick();
    tick();
    dut->tx_hcrdt_init = dut->tx_dcrdt_init = 0;
    tick();
    tick();
  };

  //-------------------------------------------------------------------------
  printf("\nTest 5: TX before credit init: allowed and counted\n");
  reset();
  {
    bool all_ok =
        h_ok(0) && h_ok(1) && h_ok(2) && d_inf(0) && d_inf(1) && d_inf(2);
    use(0, 32);
    use(2, 1);
    check("TLPs allowed before init, early counter = 2",
          all_ok && early() == 2);
  }

  //-------------------------------------------------------------------------
  printf("\nTest 6: TX infinite credits (one update of 0 during init)\n");
  reset();
  {
    const int z[3] = {0, 0, 0};
    tx_init(z, z);
    bool ok = true;
    for (int i = 0; i < 100; i++) {
      use(0, 32);
      ok &= h_ok(0) && d_inf(0);
    }
    check("never blocks, no early TLPs",
          ok && h_ok(1) && h_ok(2) && early() == 0);
  }

  //-------------------------------------------------------------------------
  printf("\nTest 7: TX finite credits per type, consume and return\n");
  reset();
  {
    const int hdr[3] = {5, 2, 7}, dat[3] = {40, 1, 30};
    tx_init(hdr, dat);
    bool init_ok = !d_inf(0) && d_av(0) == 40 && d_av(1) == 1 &&
                   d_av(2) == 30 && status_h(0) == 5 && status_h(1) == 2 &&
                   status_h(2) == 7;
    check("packed counts per type during init", init_ok,
          "P " + std::to_string(status_h(0)) + "/" + std::to_string(d_av(0)) +
              " NP " + std::to_string(status_h(1)) + "/" +
              std::to_string(d_av(1)) + " CPL " + std::to_string(status_h(2)) +
              "/" + std::to_string(d_av(2)));
    use(0, 32); // 512 B MWr
    bool after1 = h_ok(0) && d_av(0) == 8;
    check("512 B MWr takes 1 header and 32 data credits", after1);
    use(1, 0);
    use(1, 0);
    check("NP header credits run out after 2", !h_ok(1));
    // return 1 NP header, 32 P data at runtime (init low)
    dut->tx_hcrdt_update = 0x2;
    dut->tx_hcrdt_update_cnt = 1 << 2;
    tick();
    dut->tx_hcrdt_update = 0;
    for (int i = 0; i < 2; i++) {
      dut->tx_dcrdt_update = 0x1;
      dut->tx_dcrdt_update_cnt = 15;
      tick();
    }
    dut->tx_dcrdt_update_cnt = 2;
    tick();
    dut->tx_dcrdt_update = 0;
    tick();
    check("runtime updates return credits", h_ok(1) && d_av(0) == 40);
    check("no early TLPs after init", early() == 0);
  }

  //-------------------------------------------------------------------------
  printf("\nTest 8: TX credit re-init (finite -> infinite)\n");
  {
    const int z[3] = {0, 0, 0};
    tx_init(z, z);
    use(1, 0);
    use(1, 0);
    use(1, 0);
    check("re-init with 0 = infinite again", h_ok(1) && d_inf(0) && d_inf(2));
  }

  printf("\n=== Results: %d passed, %d failed ===\n", pass, fail);
  delete dut;
  return fail > 0 ? 1 : 0;
}
