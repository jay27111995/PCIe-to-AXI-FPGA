//=============================================================================
// sim_server.cpp - Hardware-faithful co-simulation server
//
// Runs the Verilator model of the SAME top that goes into the bitstream
// (fpga/axi_bridge_hw.sv: R-Tile 4-segment wrapper + core) and models the
// R-Tile + host around it. Host tools (dump_debug, dma_test, ...) connect over
// a UNIX socket and run unchanged against "sim" or real hardware.
//
// R-Tile / host behaviour modelled (defaults = hardware values):
//   * RX Avalon-ST readyLatency = 27  (from generated IP .sopcinfo, p0_rx_st*)
//       a TLP may be presented at cycle k only if rx_st_ready was high at
//       cycle k-27; the DUT must accept whatever is presented.
//   * TX Avalon-ST readyLatency = 3   (from .sopcinfo, p0_tx_st*)
//       a TX beat at cycle k is only legal if tx_st_ready was high at k-3;
//       violations are counted and reported.
//   * Up to 4 RX TLPs per cycle (one per segment) when several are queued.
//   * RX credits per the R-Tile init/ack protocol (Intel example app):
//     packed per-type counts, 0 initial credits = infinite; exhaustion of a
//     credit type blocks delivery and is reported.
//   * Host latencies: BAR MMIO read ~850-900 ns, MMIO write ~400-500 ns,
//     DMA host-memory read completion 3-4 us (docs/performance.md).
//   * Completion timeout: a BAR read with no CplD returns all-ones, exactly
//     like a real root complex, and is reported as COMPLETION TIMEOUT.
//
// Usage: ./sim_server [-v] [-s socket] [options]   (see -h)
//=============================================================================
#include "Vaxi_bridge_hw.h"
#include "sim_protocol.h"
#include <verilated.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

//=============================================================================
// Model parameters (cycles @ 500 MHz)
//=============================================================================
struct Params {
  int rx_rl = 27;         // RX readyLatency (R-Tile -> app)
  int tx_rl = 3;          // TX readyLatency (app -> R-Tile)
  int rx_segs = 4;        // max TLPs delivered per cycle
  int h2d = 200;          // host MMIO request -> device
  int d2h = 200;          // device completion -> host CPU
  int wr_gap = 200;       // host CPU time per posted MMIO write
  int cpl_lat = 1750;     // device MRd -> host CplD (3-4 us)
  int cto = 25000;        // completion timeout for BAR reads (50 us)
  int rcb = 64;           // root complex read completion boundary (bytes)
  bool crdt_count = true; // enforce RX credits granted by the DUT
  int tx_bp_pct = 0;      // % of cycles tx_st_ready is low (stress)
  unsigned seed = 1;
};
static Params P;
static bool verbose = false;

//=============================================================================
// DUT + time
//=============================================================================
static Vaxi_bridge_hw *dut;
static uint64_t cycle = 0;

//=============================================================================
// TLPs
//=============================================================================
enum TlpClass { TC_P = 0, TC_NP = 1, TC_CPL = 2 };

struct Tlp {
  uint32_t hdr[4] = {0, 0, 0, 0}; // Verilator word order: hdr[3] = DW0
  uint32_t data[8] = {0};
  bool dvalid = false;
  uint8_t bar = 0;
  TlpClass cls = TC_P;
  int data_bytes = 0;
  const char *what = "";
};

struct Timed {
  uint64_t due;
  Tlp tlp;
};

static std::deque<Timed> rx_pending; // in flight host -> R-Tile (time ordered)
static std::deque<Tlp> rx_q;         // at R-Tile, waiting for ready/credits

//=============================================================================
// Host memory / BAR read tracking
//=============================================================================
static std::map<uint64_t, uint64_t> host_mem;

struct BarRead {
  uint8_t tag;
  bool done = false;
  uint64_t data = 0;
  uint64_t done_cycle = 0;
};
static std::map<uint8_t, BarRead> bar_reads;
static uint8_t next_tag = 0x80;

//=============================================================================
// Statistics (printed per client and on exit)
//=============================================================================
struct Stats {
  uint64_t rx_tlps = 0, rx_multi_seg_cycles = 0, rx_while_not_ready = 0;
  uint64_t tx_tlps = 0, tx_violations = 0, tx_extra_seg = 0;
  uint64_t cto = 0, crdt_stall_cycles = 0;
  uint64_t dma_mrd = 0, dma_mwr = 0, bar_rd = 0, bar_wr = 0;
} st;

static void print_stats(const char *when) {
  printf("[SIM] ---- stats (%s) @ cycle %lu ----\n", when, cycle);
  printf("[SIM]   BAR rd/wr: %lu/%lu   DMA MRd/MWr: %lu/%lu\n", st.bar_rd,
         st.bar_wr, st.dma_mrd, st.dma_mwr);
  printf("[SIM]   RX TLPs: %lu  multi-TLP cycles: %lu  delivered while "
         "DUT not ready: %lu\n",
         st.rx_tlps, st.rx_multi_seg_cycles, st.rx_while_not_ready);
  printf("[SIM]   TX TLPs: %lu  TX readyLatency violations: %lu  TX on "
         "seg1-3: %lu\n",
         st.tx_tlps, st.tx_violations, st.tx_extra_seg);
  printf("[SIM]   COMPLETION TIMEOUTS: %lu   credit-stall cycles: %lu\n",
         st.cto, st.crdt_stall_cycles);
}

//=============================================================================
// RX credits granted by the DUT (R-Tile protocol, per Intel's example app
// altpcied_hwtcl.sv):
//   * per type (P, NP, CPL) the app holds *_init[t] until the HIP acks it,
//   * updates while init is high (after the ack) form the initial grant,
//   * an initial grant of 0 means INFINITE credits for that type,
//   * updates after init drops are runtime credit returns,
//   * counts are packed: hdr update_cnt[t*2 +: 2], data update_cnt[t*4 +: 4].
//   Until init completes for a type, the HIP delivers nothing of that type.
//=============================================================================
struct CrdtState {
  bool acked = false, done = false, infinite = false;
  int64_t avail = 0;
  int ack_dly = 0;
};
static CrdtState crdt_h[3], crdt_d[3];
static bool crdt_warned[3] = {false, false, false};

static void crdt_track(CrdtState &c, bool init, bool upd, uint32_t cnt) {
  if (init && !c.done) {
    if (!c.acked && ++c.ack_dly > 2)
      c.acked = true; // HIP acks a few cycles after init
    if (c.acked && upd)
      c.avail += cnt;
  } else if (c.acked && !c.done) { // init dropped -> initial grant complete
    c.done = true;
    c.infinite = (c.avail == 0);
  } else if (c.done && upd) {
    c.avail += cnt; // runtime return
  }
}

static void track_rx_credits() {
  uint32_t hc = dut->rx_st_hcrdt_update_cnt_o,
           dc = dut->rx_st_dcrdt_update_cnt_o;
  uint8_t hu = dut->rx_st_hcrdt_update_o, du = dut->rx_st_dcrdt_update_o;
  uint8_t hi = dut->rx_st_hcrdt_init_o, di = dut->rx_st_dcrdt_init_o;
  uint8_t hack = 0, dack = 0;
  for (int t = 0; t < 3; t++) {
    crdt_track(crdt_h[t], hi >> t & 1, hu >> t & 1, (hc >> (2 * t)) & 0x3);
    crdt_track(crdt_d[t], di >> t & 1, du >> t & 1, (dc >> (4 * t)) & 0xF);
    if (crdt_h[t].acked && (hi >> t & 1))
      hack |= 1 << t;
    if (crdt_d[t].acked && (di >> t & 1))
      dack |= 1 << t;
  }
  dut->rx_st_hcrdt_init_ack_i = hack;
  dut->rx_st_dcrdt_init_ack_i = dack;
}

static bool have_credits(const Tlp &t) {
  if (!P.crdt_count)
    return true;
  const CrdtState &h = crdt_h[t.cls], &d = crdt_d[t.cls];
  if (!h.done || !d.done)
    return false;                    // credit init not finished for this type
  int dc = (t.data_bytes + 15) / 16; // 1 data credit = 4 DW
  return (h.infinite || h.avail >= 1) && (d.infinite || d.avail >= dc);
}

static void use_credits(const Tlp &t) {
  if (!P.crdt_count)
    return;
  if (!crdt_h[t.cls].infinite)
    crdt_h[t.cls].avail -= 1;
  if (!crdt_d[t.cls].infinite)
    crdt_d[t.cls].avail -= (t.data_bytes + 15) / 16;
}

static const char *crdt_str(const CrdtState &c) {
  static char buf[8][32];
  static int k = 0;
  char *b = buf[k++ & 7];
  if (!c.done)
    snprintf(b, 32, "init-not-done");
  else if (c.infinite)
    snprintf(b, 32, "inf");
  else
    snprintf(b, 32, "%ld", (long)c.avail);
  return b;
}

//=============================================================================
// Signal plumbing for the 4 RX / TX segments of axi_bridge_hw
//=============================================================================
#define RX_SEG(n)                                                              \
  {&dut->rx_st##n##_header_i[0], &dut->rx_st##n##_payload_i[0],                \
   &dut->rx_st##n##_sop_i,       &dut->rx_st##n##_eop_i,                       \
   &dut->rx_st##n##_hvalid_i,    &dut->rx_st##n##_dvalid_i,                    \
   &dut->rx_st##n##_bar_i}
struct RxSeg {
  uint32_t *hdr;
  uint32_t *data;
  uint8_t *sop, *eop, *hvalid, *dvalid, *bar;
};
static RxSeg rx_seg[4];

static void rx_seg_clear(RxSeg &s) {
  for (int i = 0; i < 4; i++)
    s.hdr[i] = 0;
  for (int i = 0; i < 8; i++)
    s.data[i] = 0;
  *s.sop = *s.eop = *s.hvalid = *s.dvalid = 0;
  *s.bar = 0;
}

static void rx_seg_drive(RxSeg &s, const Tlp &t) {
  for (int i = 0; i < 4; i++)
    s.hdr[i] = t.hdr[i];
  for (int i = 0; i < 8; i++)
    s.data[i] = t.data[i];
  *s.sop = *s.eop = *s.hvalid = 1;
  *s.dvalid = t.dvalid;
  *s.bar = t.bar;
}

//=============================================================================
// ready history rings (index by cycle)
//=============================================================================
static const int HIST = 64;
static bool rx_ready_hist[HIST], tx_ready_hist[HIST];

//=============================================================================
// TX side: decode TLPs the DUT sends to the host
//=============================================================================
static void schedule_cpl(uint64_t due, uint8_t tag, uint64_t addr,
                         int bytes_total) {
  // Split at RCB boundaries like a real root complex
  int remaining = bytes_total;
  uint64_t a = addr;
  while (remaining > 0) {
    int to_rcb = P.rcb - (int)(a % P.rcb);
    int n = remaining < to_rcb ? remaining : to_rcb;
    if (n > 32) {
      printf("[SIM] MODEL ERROR: CplD > 32 B does not fit one segment\n");
      n = 32;
    }
    Timed e;
    e.due = due;
    Tlp &t = e.tlp;
    int dws = n / 4;
    t.hdr[3] = (0b010u << 29) | (0b01010u << 24) | dws;
    t.hdr[2] = (0x0100u << 16) | (uint32_t)remaining; // completer, byte count
    t.hdr[1] = (0x0100u << 16) | ((uint32_t)tag << 8) | (uint32_t)(a & 0x7F);
    t.hdr[0] = 0;
    for (int q = 0; q < n / 8; q++) {
      uint64_t v = host_mem.count(a + q * 8) ? host_mem[a + q * 8] : 0;
      t.data[q * 2] = (uint32_t)v;
      t.data[q * 2 + 1] = (uint32_t)(v >> 32);
    }
    t.dvalid = true;
    t.cls = TC_CPL;
    t.data_bytes = n;
    t.what = "CplD(DMA)";
    rx_pending.push_back(e);
    a += n;
    remaining -= n;
  }
}

static void tx_sample() {
  // Extra TX segments must stay idle (DUT only uses segment 0)
  if (dut->tx_st1_hvalid_o || dut->tx_st2_hvalid_o || dut->tx_st3_hvalid_o)
    st.tx_extra_seg++;

  if (!(dut->tx_st0_hvalid_o && dut->tx_st0_sop_o))
    return;

  // readyLatency check: beat at cycle k needs ready at k - tx_rl
  bool allowed = (cycle >= (uint64_t)P.tx_rl)
                     ? tx_ready_hist[(cycle - P.tx_rl) % HIST]
                     : false;
  if (!allowed) {
    st.tx_violations++;
    if (verbose)
      printf("[SIM] TX readyLatency VIOLATION at cycle %lu (beat dropped)\n",
             cycle);
    return; // R-Tile would not accept this beat
  }
  st.tx_tlps++;

  const uint32_t *h = &dut->tx_st0_header_o[0];
  const uint32_t *d = &dut->tx_st0_payload_o[0];
  uint32_t dw0 = h[3];
  uint8_t fmt = (dw0 >> 29) & 0x7;
  uint8_t type = (dw0 >> 24) & 0x1F;
  int len_dw = dw0 & 0x3FF;

  if (fmt == 0b001 && type == 0) { // MRd64 from DMA
    uint8_t tag = (h[2] >> 8) & 0xFF;
    uint64_t addr = ((uint64_t)h[1] << 32) | (h[0] & ~3u);
    st.dma_mrd++;
    schedule_cpl(cycle + P.cpl_lat, tag, addr, len_dw * 4);
    if (verbose)
      printf("[SIM] %lu TX MRd64 addr=0x%lx tag=0x%02x len=%d\n", cycle, addr,
             tag, len_dw);
  } else if (fmt == 0b011 && type == 0) { // MWr64 (DMA or MSI-X)
    uint64_t addr = ((uint64_t)h[1] << 32) | (h[0] & ~3u);
    for (int q = 0; q < (len_dw + 1) / 2 && q < 4; q++)
      host_mem[addr + q * 8] = ((uint64_t)d[q * 2 + 1] << 32) | d[q * 2];
    st.dma_mwr++;
    if (verbose)
      printf("[SIM] %lu TX MWr64 addr=0x%lx len=%d\n", cycle, addr, len_dw);
  } else if (fmt == 0b010 && type == 0b01010) { // CplD for a BAR read
    uint8_t tag = (h[1] >> 8) & 0xFF;
    auto it = bar_reads.find(tag);
    if (it != bar_reads.end() && !it->second.done) {
      it->second.done = true;
      it->second.data = ((uint64_t)d[1] << 32) | d[0];
      it->second.done_cycle = cycle;
    } else if (verbose) {
      printf("[SIM] %lu TX CplD with unexpected tag 0x%02x\n", cycle, tag);
    }
  } else if (verbose) {
    printf("[SIM] %lu TX unknown TLP fmt=%d type=0x%x\n", cycle, fmt, type);
  }
}

//=============================================================================
// One clock cycle
//=============================================================================
static uint32_t lcg() {
  P.seed = P.seed * 1103515245u + 12345u;
  return (P.seed >> 16) & 0x7FFF;
}

static void tick() {
  // Rising edge with the inputs prepared for this cycle
  dut->Clk_i = 0;
  dut->eval();
  dut->Clk_i = 1;
  dut->eval();
  cycle++;

  // ---- Outputs now hold the values presented at edge 'cycle' ----
  rx_ready_hist[cycle % HIST] = dut->rx_st_ready_o;
  track_rx_credits();
  tx_sample();

  // ---- Prepare inputs for edge 'cycle' ----
  // TX ready (optionally with random backpressure)
  bool txr = !(P.tx_bp_pct > 0 && (int)(lcg() % 100) < P.tx_bp_pct);
  dut->tx_st_ready_i = txr;
  tx_ready_hist[cycle % HIST] = txr;

  // Host -> R-Tile arrivals
  while (!rx_pending.empty() && rx_pending.front().due <= cycle) {
    rx_q.push_back(rx_pending.front().tlp);
    rx_pending.pop_front();
  }

  // R-Tile -> DUT delivery, gated by readyLatency and credits
  for (int s = 0; s < 4; s++)
    rx_seg_clear(rx_seg[s]);
  bool allowed = (cycle >= (uint64_t)P.rx_rl)
                     ? rx_ready_hist[(cycle - P.rx_rl) % HIST]
                     : false;
  if (allowed) {
    int n = 0;
    while (n < P.rx_segs && !rx_q.empty()) {
      if (!have_credits(rx_q.front())) {
        int c = rx_q.front().cls;
        if (!crdt_warned[c]) {
          printf("[SIM] RX CREDITS EXHAUSTED for %s at cycle %lu (hdr=%s "
                 "data=%s) - R-Tile would stop delivering this type\n",
                 c == TC_P    ? "P"
                 : c == TC_NP ? "NP"
                              : "CPL",
                 cycle, crdt_str(crdt_h[c]), crdt_str(crdt_d[c]));
          crdt_warned[c] = true;
        }
        st.crdt_stall_cycles++;
        break;
      }
      use_credits(rx_q.front());
      rx_seg_drive(rx_seg[n], rx_q.front());
      if (verbose)
        printf("[SIM] %lu RX seg%d %s\n", cycle, n, rx_q.front().what);
      rx_q.pop_front();
      n++;
    }
    st.rx_tlps += n;
    if (n > 1)
      st.rx_multi_seg_cycles++;
    if (n > 0 && !dut->rx_st_ready_o)
      st.rx_while_not_ready += n;
  }
}

//=============================================================================
// Reset + TX credit init (R-Tile side)
//=============================================================================
static void reset() {
  dut->Rstn_i = 0;
  for (int s = 0; s < 4; s++)
    rx_seg_clear(rx_seg[s]);
  dut->tx_st_ready_i = 1;
  dut->tx_st_hcrdt_init_i = 0;
  dut->tx_st_hcrdt_update_i = 0;
  dut->tx_st_hcrdt_update_cnt_i = 0;
  dut->tx_st_dcrdt_init_i = 0;
  dut->tx_st_dcrdt_update_i = 0;
  dut->tx_st_dcrdt_update_cnt_i = 0;
  dut->rx_st_hcrdt_init_ack_i = 0;
  dut->rx_st_dcrdt_init_ack_i = 0;
  for (int i = 0; i < HIST; i++)
    rx_ready_hist[i] = tx_ready_hist[i] = false;
  for (int t = 0; t < 3; t++) {
    crdt_h[t] = crdt_d[t] = CrdtState();
    crdt_warned[t] = false;
  }
  rx_pending.clear();
  rx_q.clear();
  bar_reads.clear();
  host_mem.clear();
  next_tag = 0x80;

  for (int i = 0; i < 10; i++)
    tick();
  dut->Rstn_i = 1;

  // R-Tile TX credit init: assert init until acked, then grant credits
  dut->tx_st_hcrdt_init_i = 0x7;
  dut->tx_st_dcrdt_init_i = 0x7;
  for (int i = 0; i < 100 && !(dut->tx_st_hcrdt_init_ack_o == 0x7 &&
                               dut->tx_st_dcrdt_init_ack_o == 0x7);
       i++)
    tick();
  dut->tx_st_hcrdt_init_i = 0;
  dut->tx_st_dcrdt_init_i = 0;
  dut->tx_st_hcrdt_update_i = 0x7;
  dut->tx_st_hcrdt_update_cnt_i = 63;
  dut->tx_st_dcrdt_update_i = 0x7;
  dut->tx_st_dcrdt_update_cnt_i = 4095;
  tick();
  dut->tx_st_hcrdt_update_i = 0;
  dut->tx_st_dcrdt_update_i = 0;

  // Let the DUT finish its RX credit init
  for (int i = 0; i < 100; i++)
    tick();
  memset(&st, 0, sizeof(st));
  printf("[SIM] Reset done @%lu. RX credits granted by DUT: P h=%s d=%s | "
         "NP h=%s d=%s | CPL h=%s d=%s  (%s)\n",
         cycle, crdt_str(crdt_h[0]), crdt_str(crdt_d[0]), crdt_str(crdt_h[1]),
         crdt_str(crdt_d[1]), crdt_str(crdt_h[2]), crdt_str(crdt_d[2]),
         P.crdt_count ? "enforced" : "not enforced");
}

//=============================================================================
// Host CPU MMIO
//=============================================================================
static Tlp make_bar_mwr(uint32_t addr, uint64_t data) {
  Tlp t;
  t.hdr[3] = (0b011u << 29) | (0b00000u << 24) | 2; // MWr 4DW hdr, 2 DW
  t.hdr[2] = (0x0100u << 16) | 0xFF;
  t.hdr[1] = 0;
  t.hdr[0] = addr & ~3u;
  if (addr & 4) {
    t.data[1] = (uint32_t)data;
  } else {
    t.data[0] = (uint32_t)data;
    t.data[1] = (uint32_t)(data >> 32);
  }
  t.dvalid = true;
  t.cls = TC_P;
  t.data_bytes = 8;
  t.what = "MWr(BAR)";
  return t;
}

static void host_mmio_write(uint32_t addr, uint64_t data) {
  st.bar_wr++;
  rx_pending.push_back({cycle + P.h2d, make_bar_mwr(addr, data)});
  // Posted: the CPU only spends wr_gap cycles before its next access
  for (int i = 0; i < P.wr_gap; i++)
    tick();
}

static uint64_t host_mmio_read(uint32_t addr) {
  st.bar_rd++;
  uint8_t tag = next_tag++;
  if (next_tag < 0x80)
    next_tag = 0x80;
  BarRead br;
  br.tag = tag;
  bar_reads[tag] = br;

  Tlp t;
  t.hdr[3] = (0b001u << 29) | (0b00000u << 24) | 2; // MRd 4DW hdr, 2 DW
  t.hdr[2] = (0x0100u << 16) | ((uint32_t)tag << 8) | 0xFF;
  t.hdr[1] = 0;
  t.hdr[0] = addr & ~3u;
  t.cls = TC_NP;
  t.what = "MRd(BAR)";
  rx_pending.push_back({cycle + P.h2d, t});

  // CPU stalls until the completion arrives (or the root complex times out)
  uint64_t start = cycle;
  while (!bar_reads[tag].done && cycle - start < (uint64_t)P.cto)
    tick();
  uint64_t v;
  if (!bar_reads[tag].done) {
    st.cto++;
    printf("[SIM] COMPLETION TIMEOUT: BAR read addr=0x%04x tag=0x%02x "
           "@%lu -> all-ones (on hardware: CTO, AER, possible host hang)\n",
           addr, tag, cycle);
    v = ~0ULL;
  } else {
    v = bar_reads[tag].data;
    for (int i = 0; i < P.d2h; i++) // completion travels back to the CPU
      tick();
  }
  bar_reads.erase(tag);
  return v;
}

//=============================================================================
// Socket protocol
//=============================================================================
static int server_fd = -1;
static volatile bool running = true;

static void signal_handler(int) {
  running = false;
  if (server_fd >= 0)
    shutdown(server_fd, SHUT_RDWR); // unblock accept()
}

static void handle_request(const SimRequest &req, SimResponse &resp) {
  resp.status = SIM_OK;
  resp.data = 0;
  uint64_t iova = req.offset | ((uint64_t)(req.reserved[0]) << 32);

  switch (req.cmd) {
  case SIM_CMD_READ64:
    resp.data = host_mmio_read(req.offset);
    break;
  case SIM_CMD_WRITE64:
    host_mmio_write(req.offset, req.data);
    break;
  case SIM_CMD_READ32: {
    uint64_t v = host_mmio_read(req.offset & ~7u);
    resp.data = (req.offset & 4) ? (v >> 32) : (v & 0xFFFFFFFFu);
    break;
  }
  case SIM_CMD_WRITE32: {
    uint64_t v = (req.offset & 4) ? ((req.data & 0xFFFFFFFFu) << 32)
                                  : (req.data & 0xFFFFFFFFu);
    host_mmio_write(req.offset & ~7u, v);
    break;
  }
  case SIM_CMD_RESET:
    reset();
    break;
  case SIM_CMD_STATUS:
    resp.data = cycle;
    break;
  case SIM_CMD_EXIT:
    running = false;
    break;
  case SIM_CMD_DMA_MAP:
    for (uint64_t off = 0; off < req.data; off += 8)
      if (!host_mem.count(iova + off))
        host_mem[iova + off] = 0;
    resp.data = req.data;
    break;
  case SIM_CMD_DMA_UNMAP:
    break;
  case SIM_CMD_DMA_READ:
    resp.data = host_mem.count(iova) ? host_mem[iova] : 0xDEADDEADDEADDEADULL;
    break;
  case SIM_CMD_DMA_WRITE:
    host_mem[iova] = req.data;
    break;
  default:
    resp.status = SIM_ERR_BADCMD;
    break;
  }
}

static void usage(const char *p) {
  Params d;
  printf("Usage: %s [-v] [-s socket] [options]\n", p);
  printf("  -rx_rl N    RX readyLatency          (default %d, R-Tile)\n",
         d.rx_rl);
  printf("  -tx_rl N    TX readyLatency          (default %d, R-Tile)\n",
         d.tx_rl);
  printf("  -segs N     max RX TLPs per cycle    (default %d)\n", d.rx_segs);
  printf("  -cpl N      DMA read completion lat. (default %d cycles)\n",
         d.cpl_lat);
  printf("  -h2d N      host->device MMIO lat.   (default %d cycles)\n", d.h2d);
  printf("  -d2h N      device->host cpl lat.    (default %d cycles)\n", d.d2h);
  printf("  -wgap N     CPU cycles per MMIO wr   (default %d cycles)\n",
         d.wr_gap);
  printf("  -cto N      BAR read timeout         (default %d cycles)\n", d.cto);
  printf("  -txbp PCT   TX backpressure percent  (default %d)\n", d.tx_bp_pct);
  printf("  -nocrdt     do not enforce RX credits\n");

  printf("  -ideal      old idealised model (rl=0, 1 seg, short latencies)\n");
}

int main(int argc, char **argv) {
  const char *socket_path = SIM_SOCKET_PATH;
  for (int i = 1; i < argc; i++) {
    auto num = [&](int &v) {
      if (i + 1 < argc)
        v = atoi(argv[++i]);
    };
    if (!strcmp(argv[i], "-v"))
      verbose = true;
    else if (!strcmp(argv[i], "-s") && i + 1 < argc)
      socket_path = argv[++i];
    else if (!strcmp(argv[i], "-rx_rl"))
      num(P.rx_rl);
    else if (!strcmp(argv[i], "-tx_rl"))
      num(P.tx_rl);
    else if (!strcmp(argv[i], "-segs"))
      num(P.rx_segs);
    else if (!strcmp(argv[i], "-cpl"))
      num(P.cpl_lat);
    else if (!strcmp(argv[i], "-h2d"))
      num(P.h2d);
    else if (!strcmp(argv[i], "-d2h"))
      num(P.d2h);
    else if (!strcmp(argv[i], "-wgap"))
      num(P.wr_gap);
    else if (!strcmp(argv[i], "-cto"))
      num(P.cto);
    else if (!strcmp(argv[i], "-txbp"))
      num(P.tx_bp_pct);
    else if (!strcmp(argv[i], "-nocrdt"))
      P.crdt_count = false;

    else if (!strcmp(argv[i], "-ideal")) {
      P.rx_rl = 0;
      P.tx_rl = 0;
      P.rx_segs = 1;
      P.cpl_lat = 9;
      P.h2d = P.d2h = 1;
      P.wr_gap = 10;
      P.crdt_count = false;
    } else {
      usage(argv[0]);
      return (!strcmp(argv[i], "-h")) ? 0 : 1;
    }
  }
  if (P.rx_rl >= HIST || P.tx_rl >= HIST || P.rx_segs < 1 || P.rx_segs > 4) {
    fprintf(stderr, "bad parameters\n");
    return 1;
  }

  Verilated::commandArgs(argc, argv);
  dut = new Vaxi_bridge_hw;
  RxSeg segs[4] = {RX_SEG(0), RX_SEG(1), RX_SEG(2), RX_SEG(3)};
  for (int s = 0; s < 4; s++)
    rx_seg[s] = segs[s];

  printf("[SIM] PCIe-AXI co-sim (top = axi_bridge_hw, R-Tile model)\n");
  printf("[SIM] rx_rl=%d tx_rl=%d segs=%d cpl=%d h2d=%d d2h=%d wgap=%d "
         "cto=%d txbp=%d%% credits=%s\n",
         P.rx_rl, P.tx_rl, P.rx_segs, P.cpl_lat, P.h2d, P.d2h, P.wr_gap, P.cto,
         P.tx_bp_pct, P.crdt_count ? "enforced" : "off");

  signal(SIGINT, signal_handler);
  signal(SIGTERM, signal_handler);

  server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (server_fd < 0) {
    perror("socket");
    return 1;
  }
  unlink(socket_path);
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);
  if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      listen(server_fd, 1) < 0) {
    perror("bind/listen");
    close(server_fd);
    return 1;
  }

  reset();
  printf("[SIM] Ready, waiting for connections...\n");
  fflush(stdout);

  while (running) {
    int client_fd = accept(server_fd, NULL, NULL);
    if (client_fd < 0)
      continue;
    while (running) {
      SimRequest req;
      ssize_t n = read(client_fd, &req, sizeof(req));
      if (n != (ssize_t)sizeof(req))
        break;
      SimResponse resp;
      handle_request(req, resp);
      if (write(client_fd, &resp, sizeof(resp)) != (ssize_t)sizeof(resp))
        break;
    }
    close(client_fd);
    print_stats("client disconnected");
    fflush(stdout);
  }

  close(server_fd);
  unlink(socket_path);
  print_stats("exit");
  delete dut;
  return 0;
}
