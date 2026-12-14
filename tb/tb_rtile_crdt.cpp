// rtile_crdt Unit Test
//
// Checks the R-Tile credit protocol as implemented by Intel's R-Tile example
// application (altpcied_hwtcl.sv):
//   RX: per type, init held until init_ack; then one update advertising 0
//       (= infinite) credits; then init deasserted.
//   TX: init acked; CPL credits tracked from PACKED counts
//       (hdr update_cnt[5:4], data update_cnt[11:8] for CPL).

#include "Vrtile_crdt.h"
#include <cstdint>
#include <cstdio>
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
  dut->tx_cpl_hdr_dec = 0;
  dut->tx_cpl_data_dec = 0;
  dut->tx_cpl_data_amt = 0;
  for (int i = 0; i < 5; i++)
    tick();
  dut->rst_n = 1;
  tick();
}

static void check(const char *name, bool ok, const char *detail = "") {
  printf("  %s %s %s\n", ok ? "[OK] PASS" : "[X] FAIL", name, detail);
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

  //-------------------------------------------------------------------------
  printf("\nTest 5: TX CPL credits use the packed CPL fields only\n");
  reset();
  {
    // P and NP fields fully set, CPL field = 0 -> no CPL credits
    dut->tx_hcrdt_update = 0x7;
    dut->tx_hcrdt_update_cnt = 0x0F; // P=3, NP=3, CPL=0
    dut->tx_dcrdt_update = 0x7;
    dut->tx_dcrdt_update_cnt = 0x0FF; // P=15, NP=15, CPL=0
    tick();
    dut->tx_hcrdt_update = dut->tx_dcrdt_update = 0;
    tick();
    bool none = !dut->tx_cpl_hdr_ok && !dut->tx_cpl_data_ok;
    // CPL field: hdr 3, data 15
    dut->tx_hcrdt_update = 0x4;
    dut->tx_hcrdt_update_cnt = 3 << 4;
    dut->tx_dcrdt_update = 0x4;
    dut->tx_dcrdt_update_cnt = 15 << 8;
    tick();
    dut->tx_hcrdt_update = dut->tx_dcrdt_update = 0;
    tick();
    check("P/NP fields ignored, CPL field counted",
          none && dut->tx_cpl_hdr_ok && dut->tx_cpl_data_ok);
  }

  //-------------------------------------------------------------------------
  printf("\nTest 6: TX CPL credits accumulate and drain exactly\n");
  reset();
  {
    for (int i = 0; i < 5; i++) { // 5 x 3 = 15 header credits
      dut->tx_hcrdt_update = 0x4;
      dut->tx_hcrdt_update_cnt = 3 << 4;
      tick();
      dut->tx_hcrdt_update = 0;
      tick();
    }
    int n = 0;
    while (dut->tx_cpl_hdr_ok && n < 100) {
      dut->tx_cpl_hdr_dec = 1;
      tick();
      dut->tx_cpl_hdr_dec = 0;
      tick();
      n++;
    }
    char d[64];
    snprintf(d, sizeof(d), "(drained %d, expected 15)", n);
    check("5 x 3 header credits", n == 15, d);
  }

  //-------------------------------------------------------------------------
  printf("\nTest 7: TX CPL data credits decrement by amount\n");
  reset();
  {
    for (int i = 0; i < 2; i++) { // 2 x 15 = 30 data credits
      dut->tx_dcrdt_update = 0x4;
      dut->tx_dcrdt_update_cnt = 15 << 8;
      tick();
      dut->tx_dcrdt_update = 0;
      tick();
    }
    dut->tx_cpl_data_dec = 1;
    dut->tx_cpl_data_amt = 20;
    tick();
    dut->tx_cpl_data_dec = 0;
    tick();
    bool left = dut->tx_cpl_data_ok;
    dut->tx_cpl_data_dec = 1;
    dut->tx_cpl_data_amt = 10;
    tick();
    dut->tx_cpl_data_dec = 0;
    tick();
    check("30 - 20 leaves credits, - 10 more exhausts",
          left && !dut->tx_cpl_data_ok);
  }

  printf("\n=== Results: %d passed, %d failed ===\n", pass, fail);
  delete dut;
  return fail > 0 ? 1 : 0;
}
