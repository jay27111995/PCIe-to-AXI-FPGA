//-----------------------------------------------------------------------------
// tb_rx_seg_fifo.cpp - Unit test for rx_seg_fifo
//
// Acts as a worst-case R-Tile RX source with readyLatency = RL: a TLP may be
// presented at cycle k only if rx_ready was high at cycle k-RL, and up to 4
// TLPs (one per segment) can be presented per cycle. The consumer (core) is
// randomly not ready. Every TLP carries a sequence number; the test checks
// that all TLPs come out exactly once, in order, with payload intact, and that
// the FIFO never overflows.
//-----------------------------------------------------------------------------
#include "Vrx_seg_fifo.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <verilated.h>

static Vrx_seg_fifo *dut;
static const int RL = 27;
static const int HIST = 64;
static bool ready_hist[HIST];
static uint64_t cycle = 0;
static uint32_t seed = 12345;

static uint32_t rnd() {
  seed = seed * 1103515245u + 12345u;
  return (seed >> 16) & 0x7FFF;
}

// Segment i of a packed [3:0][W] port lives at word offset i*(W/32)
static void set_seg(int seg, uint32_t seq, bool valid) {
  for (int w = 0; w < 4; w++)
    dut->in_hdr[seg * 4 + w] = valid ? (seq ^ (0x11111111u * w)) : 0;
  for (int w = 0; w < 8; w++)
    dut->in_data[seg * 8 + w] = valid ? (seq * 7u + w) : 0;
  uint8_t m = 1u << seg;
  dut->in_hvalid = valid ? (dut->in_hvalid | m) : (dut->in_hvalid & ~m);
  dut->in_sop = valid ? (dut->in_sop | m) : (dut->in_sop & ~m);
  dut->in_eop = valid ? (dut->in_eop | m) : (dut->in_eop & ~m);
  dut->in_dvalid = (seq & 1) && valid ? (dut->in_dvalid | m) : (dut->in_dvalid & ~m);
}

struct Result {
  uint64_t sent = 0, got = 0, errors = 0, max_burst_cycles = 0;
};

// mode: 0 = random traffic, 1 = max-rate bursts with slow consumer
static Result run(int mode, uint64_t cycles, int ready_pct) {
  Result r;
  uint32_t next_seq = 1, expect_seq = 1;
  dut->rst_n = 0;
  dut->in_hvalid = dut->in_sop = dut->in_eop = dut->in_dvalid = 0;
  dut->out_ready = 0;
  for (int i = 0; i < HIST; i++)
    ready_hist[i] = false;
  for (int i = 0; i < 5; i++) {
    dut->clk = 0; dut->eval(); dut->clk = 1; dut->eval(); cycle++;
  }
  dut->rst_n = 1;

  uint64_t end = cycle + cycles, drain_until = end + 200000;
  while (cycle < drain_until) {
    // ---- choose inputs for this cycle ----
    bool allowed = ready_hist[(cycle + HIST - RL) % HIST];
    int n = 0;
    if (allowed && cycle < end) {
      if (mode == 0)
        n = rnd() % 5;                      // 0..4 TLPs
      else
        n = ((cycle / 200) % 2) ? 4 : 0;    // 100-cycle bursts at max rate
    }
    for (int s = 0; s < 4; s++)
      set_seg(s, next_seq + s, s < n);
    next_seq += n;
    r.sent += n;
    dut->out_ready = (int)(rnd() % 100) < ready_pct;

    // ---- clock ----
    dut->clk = 0; dut->eval();
    // Check what the core takes at this edge (combinational outputs)
    if (dut->out_hvalid) {
      uint32_t h0 = dut->out_hdr[0];
      bool ok = (h0 == expect_seq) && dut->out_sop && dut->out_eop &&
                (dut->out_data[0] == expect_seq * 7u) &&
                (dut->out_data[7] == expect_seq * 7u + 7) &&
                (dut->out_hdr[3] == (expect_seq ^ 0x33333333u)) &&
                (dut->out_dvalid == (expect_seq & 1));
      if (!ok) {
        if (r.errors < 5)
          printf("    ERROR cycle %lu: got seq 0x%x expected 0x%x\n", cycle, h0,
                 expect_seq);
        r.errors++;
        expect_seq = h0 + 1;
      } else {
        expect_seq++;
      }
      r.got++;
    }
    dut->clk = 1; dut->eval();
    cycle++;
    ready_hist[cycle % HIST] = dut->rx_ready;
    if (dut->overflow) {
      printf("    ERROR: overflow at cycle %lu\n", cycle);
      r.errors++;
      break;
    }
    if (cycle >= end && r.got == r.sent)
      break;
  }
  if (r.got != r.sent) {
    printf("    ERROR: sent %lu, received %lu\n", r.sent, r.got);
    r.errors++;
  }
  return r;
}

int main(int argc, char **argv) {
  Verilated::commandArgs(argc, argv);
  dut = new Vrx_seg_fifo;
  int pass = 0, fail = 0;
  struct {
    const char *name;
    int mode;
    uint64_t cycles;
    int ready_pct;
  } tests[] = {
      {"random 0-4 TLP/cycle, consumer 90% ready", 0, 200000, 90},
      {"random 0-4 TLP/cycle, consumer 20% ready", 0, 200000, 20},
      {"max-rate 4 TLP/cycle bursts, consumer 10% ready", 1, 200000, 10},
      {"max-rate 4 TLP/cycle bursts, consumer 0.5% ready", 1, 100000, 1},
  };
  for (auto &t : tests) {
    printf("Test: %s\n", t.name);
    Result r = run(t.mode, t.cycles, t.ready_pct);
    printf("    sent=%lu received=%lu errors=%lu  %s\n", r.sent, r.got, r.errors,
           r.errors ? "[X] FAIL" : "[OK] PASS");
    (r.errors ? fail : pass)++;
  }
  printf("\n=== Results: %d passed, %d failed ===\n", pass, fail);
  delete dut;
  return fail ? 1 : 0;
}
