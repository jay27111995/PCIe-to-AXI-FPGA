// rtile_model unit test: segment packer / reassembler, TLP checker, memory
// byte enables. No RTL involved: this validates the model the co-sim and the
// RTL tests rely on.
#include "rtile_model.h"
#include <cstdio>
#include <cstdlib>

using namespace rtile;

static int pass = 0, fail = 0;
static void check(const char *name, bool ok, const std::string &detail = "") {
  printf("  %s %s %s\n", ok ? "[OK] PASS" : "[X] FAIL", name, detail.c_str());
  (ok ? pass : fail)++;
}

static uint32_t rng_state = 12345;
static uint32_t rnd() {
  rng_state = rng_state * 1664525u + 1013904223u;
  return rng_state >> 8;
}

static bool same(const Tlp &a, const Tlp &b, bool cmp_bar) {
  for (int i = 0; i < 4; i++)
    if (a.hdr[i] != b.hdr[i])
      return false;
  if (cmp_bar && a.bar != b.bar)
    return false;
  return a.payload == b.payload;
}

// kind 0: MRd (no data), 1: MWr, 2: CplD
static Tlp rand_tlp(int kind, int len_dw) {
  Tlp t;
  if (kind == 0) {
    t = make_mem_tlp(false, true, 0x100000000ULL + (rnd() & 0xFFC), len_dw, 0xF,
                     len_dw > 1 ? 0xF : 0);
  } else if (kind == 1) {
    t = make_mem_tlp(true, true, 0x100000000ULL + (rnd() & 0xFC0), len_dw, 0xF,
                     len_dw > 1 ? 0xF : 0);
    for (auto &d : t.payload)
      d = rnd() * 2654435761u;
  } else {
    t.hdr[3] = (2u << 29) | (0x0Au << 24) | (len_dw & 0x3FF);
    t.hdr[2] = (0x0100u << 16) | (len_dw * 4);
    t.hdr[1] = (0x0200u << 16) | ((rnd() & 0xFF) << 8);
    t.payload.assign(len_dw, 0);
    for (auto &d : t.payload)
      d = rnd() * 2654435761u;
  }
  t.bar = rnd() & 7;
  return t;
}

static int sops_in(const Cycle &c) {
  int n = 0;
  for (auto &b : c)
    n += (b.hvalid && b.sop);
  return n;
}

int main() {
  printf("=== rtile_model unit test ===\n");

  //---------------------------------------------------------------------------
  printf("Test 1: TX packing, every length 1..128 DW, round trip\n");
  {
    bool ok = true;
    int bad_sop = 0, viol = 0, cycles = 0;
    for (int len = 1; len <= 128; len++) {
      Packer p(TX_START_MASK, 1);
      Reassembler r(Reassembler::TX);
      Tlp t = rand_tlp(1, len);
      p.push(t);
      Cycle c;
      while (!p.idle()) {
        p.pack(c);
        cycles++;
        for (int s = 1; s < NSEG; s += 2)
          bad_sop += c[s].sop;
        r.feed(c, true);
      }
      viol += (int)r.violations.size();
      ok &= r.done.size() == 1 && same(r.done[0], t, false);
    }
    check("payload and header identical, no violations, SOP only on st0/st2",
          ok && viol == 0 && bad_sop == 0,
          "(" + std::to_string(cycles) + " cycles)");
  }

  //---------------------------------------------------------------------------
  printf("Test 2: TX packing, EOP segment follows the length\n");
  {
    bool ok = true;
    std::string detail;
    // len DW -> (cycle index, segment) of EOP when starting on st0
    struct {
      int len, eop_cycle, eop_seg;
    } ex[] = {{1, 0, 0},  {8, 0, 0},  {9, 0, 1},  {18, 0, 2},
              {32, 0, 3}, {33, 1, 0}, {72, 2, 0}, {128, 3, 3}};
    for (auto &e : ex) {
      Packer p(TX_START_MASK, 1);
      p.push(rand_tlp(1, e.len));
      Cycle c;
      int cyc = 0, eseg = -1, ecyc = -1;
      while (!p.idle()) {
        p.pack(c);
        for (int s = 0; s < NSEG; s++)
          if (c[s].eop) {
            eseg = s;
            ecyc = cyc;
          }
        cyc++;
      }
      bool this_ok = (ecyc == e.eop_cycle && eseg == e.eop_seg);
      ok &= this_ok;
      if (!this_ok)
        detail += " len=" + std::to_string(e.len) + " got cyc" +
                  std::to_string(ecyc) + "/st" + std::to_string(eseg);
    }
    check("1, 8, 9, 18, 32, 33, 72, 128 DW end on the expected segment", ok,
          detail);
  }

  //---------------------------------------------------------------------------
  printf("Test 3: RX packing, random mix, any start segment, wraps\n");
  {
    bool ok = true;
    int max_sops = 0, starts[NSEG] = {0, 0, 0, 0}, wraps = 0, viol = 0,
        total = 0;
    for (int round = 0; round < 200; round++) {
      Packer p(RX_START_MASK, RX_MAX_SOPS);
      Reassembler r(Reassembler::RX);
      std::vector<Tlp> sent;
      int n = 1 + rnd() % 12;
      for (int i = 0; i < n; i++) {
        int kind = rnd() % 3;
        int len = (kind == 0) ? (1 + rnd() % 128) : (1 + rnd() % 32);
        sent.push_back(rand_tlp(kind, len));
        p.push(sent.back());
      }
      Cycle c;
      while (!p.idle()) {
        p.pack(c);
        max_sops = std::max(max_sops, sops_in(c));
        for (int s = 0; s < NSEG; s++)
          if (c[s].hvalid && c[s].sop)
            starts[s]++;
        // data on st0 without a header = a TLP continuing from the last cycle
        if (c[0].dvalid && !c[0].hvalid)
          wraps++;
        r.feed(c, false);
      }
      viol += (int)r.violations.size();
      ok &= r.done.size() == sent.size();
      for (size_t i = 0; i < sent.size() && i < r.done.size(); i++)
        ok &= same(r.done[i], sent[i], true);
      total += (int)sent.size();
    }
    check("200 random queues rebuilt in order, no violations", ok && viol == 0,
          "(" + std::to_string(total) + " TLPs)");
    check("never more than 3 SOPs per cycle",
          max_sops <= RX_MAX_SOPS && max_sops >= 2,
          "(max " + std::to_string(max_sops) + ")");
    check("TLPs start on every segment",
          starts[0] && starts[1] && starts[2] && starts[3],
          "(st0 " + std::to_string(starts[0]) + " st1 " +
              std::to_string(starts[1]) + " st2 " + std::to_string(starts[2]) +
              " st3 " + std::to_string(starts[3]) + ")");
    check("TLPs continue into the next cycle (wrap)", wraps > 0,
          "(" + std::to_string(wraps) + " wraps)");
  }

  //---------------------------------------------------------------------------
  printf("Test 4: reassembler catches rule violations (TX mode)\n");
  {
    auto count = [](Reassembler &r) { return (int)r.violations.size(); };
    Cycle c;
    // a) TLP starts on st1
    {
      Reassembler r(Reassembler::TX);
      Packer p(RX_START_MASK, 3);
      p.push(rand_tlp(0, 1)); // header only on st0
      p.push(rand_tlp(0, 1)); // second one lands on st1
      p.pack(c);
      r.feed(c, true);
      check("TLP starting on st1", count(r) >= 1);
    }
    // b) EOP too early / on the wrong segment
    {
      Reassembler r(Reassembler::TX);
      Packer p(TX_START_MASK, 1);
      p.push(rand_tlp(1, 16)); // two data segments
      p.pack(c);
      c[1].eop = false;
      c[0].eop = true; // EOP after one segment of a 16 DW TLP
      r.feed(c, true);
      check("EOP before the last data segment", count(r) >= 1);
    }
    // c) valid dropped inside a TLP
    {
      Reassembler r(Reassembler::TX);
      Packer p(TX_START_MASK, 1);
      p.push(rand_tlp(1, 40)); // 32 DW in cycle 0, 8 DW in cycle 1
      p.pack(c);
      r.feed(c, true);
      Cycle empty;
      r.feed(empty, true);
      check("gap inside a TLP while ready", count(r) >= 1);
      Reassembler r2(Reassembler::TX);
      Packer p2(TX_START_MASK, 1);
      p2.push(rand_tlp(1, 40));
      p2.pack(c);
      r2.feed(c, true);
      r2.feed(empty, false); // IP deasserted ready: gap is legal
      p2.pack(c);
      r2.feed(c, true);
      check("same gap while not ready is legal",
            count(r2) == 0 && r2.done.size() == 1);
    }
    // d) data without a TLP / hvalid without SOP / SOP inside a TLP
    {
      Reassembler r(Reassembler::TX);
      Cycle d;
      d[0].dvalid = true;
      r.feed(d, true);
      check("data valid with no TLP", count(r) >= 1);
      Reassembler r2(Reassembler::TX);
      Cycle h;
      h[0].hvalid = true;
      r2.feed(h, true);
      check("hvalid without SOP", count(r2) >= 1);
      Reassembler r3(Reassembler::TX);
      Packer p(TX_START_MASK, 1);
      p.push(rand_tlp(1, 40));
      p.pack(c);
      r3.feed(c, true);
      Packer p2(TX_START_MASK, 1);
      p2.push(rand_tlp(0, 1));
      p2.pack(c);
      r3.feed(c, true);
      check("SOP while a TLP is in progress", count(r3) >= 1);
    }
  }

  //---------------------------------------------------------------------------
  printf("Test 5: TLP rule checker\n");
  {
    Limits L;
    auto n = [&](const Tlp &t) { return (int)check_request(t, L).size(); };
    check("MWr 128 B aligned, 4DW, F/F",
          n(make_mem_tlp(true, true, 0x100001000ULL, 32, 0xF, 0xF)) == 0);
    check("MRd 512 B aligned",
          n(make_mem_tlp(false, true, 0x100001000ULL, 128, 0xF, 0xF)) == 0);
    check("MWr 1 DW, First BE F, Last BE 0",
          n(make_mem_tlp(true, false, 0xFEE01000ULL, 1, 0xF, 0)) == 0);
    check("MWr 1 DW non-contiguous BE 1010b",
          n(make_mem_tlp(true, true, 0x100000000ULL, 1, 0xA, 0)) == 0);
    check("MWr 2 DW QW-aligned non-contiguous BEs",
          n(make_mem_tlp(true, true, 0x100000008ULL, 2, 0xA, 0x5)) == 0);
    check("MWr 70 B: 18 DW, First F, Last 0011b",
          n(make_mem_tlp(true, true, 0x100000000ULL, 18, 0xF, 0x3)) == 0);
    check("crossing 4 KB flagged",
          n(make_mem_tlp(true, true, 0x100000FC0ULL, 32, 0xF, 0xF)) == 1);
    check("ending exactly on 4 KB is fine",
          n(make_mem_tlp(true, true, 0x100000F80ULL, 32, 0xF, 0xF)) == 0);
    check("payload over MPS flagged (MPS 128 B: 33 DW bad, 32 DW fine)", [&] {
      Limits s;
      s.mps = 128;
      return check_request(
                 make_mem_tlp(true, true, 0x100000000ULL, 33, 0xF, 0xF), s)
                     .size() == 1 &&
             check_request(
                 make_mem_tlp(true, true, 0x100000000ULL, 32, 0xF, 0xF), s)
                     .size() == 0;
    }());
    check("read over MRRS flagged", [&] {
      Limits s;
      s.mrrs = 256;
      return check_request(
                 make_mem_tlp(false, true, 0x100000000ULL, 128, 0xF, 0xF), s)
                 .size() == 1;
    }());
    check("Length 1 with Last BE != 0 flagged",
          n(make_mem_tlp(true, true, 0x100000000ULL, 1, 0xF, 0xF)) == 1);
    check("Length > 1 with Last BE = 0 flagged",
          n(make_mem_tlp(true, true, 0x100000000ULL, 4, 0xF, 0)) == 1);
    check("3 DW with non-contiguous BE flagged",
          n(make_mem_tlp(true, true, 0x100000000ULL, 3, 0xA, 0xF)) == 1);
    check("4DW header for a 32-bit address flagged",
          n(make_mem_tlp(true, true, 0xFEE00000ULL, 1, 0xF, 0)) == 1);
  }

  //---------------------------------------------------------------------------
  printf("Test 6: byte-enable aware host memory writes\n");
  {
    MemMap m;
    // 3 DW at 0x1004: First BE 1100b (bytes 2,3 of DW0), Last BE 0011b
    Tlp t = make_mem_tlp(true, true, 0x100001004ULL, 3, 0xC, 0x3);
    t.payload = {0xAABBCCDD, 0x11223344, 0x55667788};
    mem_apply_write(m, t);
    check("first DW: only bytes 2,3 written",
          mem_read_dw(m, 0x100001004ULL) == 0xAABB0000u);
    check("middle DW fully written",
          mem_read_dw(m, 0x100001008ULL) == 0x11223344u);
    check("last DW: only bytes 0,1 written",
          mem_read_dw(m, 0x10000100CULL) == 0x00007788u);
    check("neighbours untouched", mem_read_dw(m, 0x100001000ULL) == 0 &&
                                      mem_read_dw(m, 0x100001010ULL) == 0);
    Tlp w = make_mem_tlp(true, true, 0x100002000ULL, 1, 0x5, 0);
    w.payload = {0xFFFFFFFF};
    mem_apply_write(m, w);
    check("1 DW with BE 0101b writes bytes 0 and 2",
          mem_read_dw(m, 0x100002000ULL) == 0x00FF00FFu);
  }

  //---------------------------------------------------------------------------
  printf("Test 7: host completion splitting follows PCIe 6.0 2.3.1.1\n");
  {
    bool ok = true;
    std::string detail;
    int cases = 0, multi = 0;
    for (int policy = 0; policy < 3; policy++)
      for (int rcb : {64, 128})
        for (int mps : {128, 256, 512})
          for (int it = 0; it < 400; it++) {
            uint64_t addr = 0x100000000ULL + (rnd() % 1024) * 4;
            int bytes = 4 + (rnd() % 128) * 4; // 4..512
            if (bytes > mps)
              bytes = mps;
            auto v = split_completions(addr, bytes, rcb, mps, policy,
                                       [] { return rnd(); });
            cases++;
            int sum = 0;
            uint64_t a = addr;
            bool good = !v.empty();
            for (size_t i = 0; i < v.size(); i++) {
              sum += v[i];
              a += v[i];
              good &= v[i] > 0 && v[i] <= mps;
              if (i + 1 < v.size())
                good &=
                    (a % rcb) == 0; // all but the last end on an RCB multiple
            }
            good &= sum == bytes;
            bool crosses = (addr % rcb) + bytes > (uint64_t)rcb;
            if (!crosses)
              good &= v.size() == 1; // inside one RCB block: one CplD
            if (policy == 0 && crosses)
              good &= (int)v.size() ==
                      (int)((addr + bytes - 1) / rcb - addr / rcb + 1);
            multi += v.size() > 1;
            if (!good && detail.empty())
              detail = "addr=" + std::to_string(addr) +
                       " bytes=" + std::to_string(bytes) +
                       " rcb=" + std::to_string(rcb) +
                       " mps=" + std::to_string(mps) +
                       " policy=" + std::to_string(policy);
            ok &= good;
          }
    check("sum, MPS, RCB multiples, single CplD inside one RCB block", ok,
          "(" + std::to_string(cases) + " cases, " + std::to_string(multi) +
              " split) " + detail);
    // policy 1 must produce different splittings for the same request
    bool varies = false;
    std::vector<int> first;
    for (int i = 0; i < 50; i++) {
      auto v = split_completions(0x100000000ULL, 512, 64, 512, 1,
                                 [] { return rnd(); });
      if (i == 0)
        first = v;
      else if (v != first)
        varies = true;
    }
    check("random policy produces varying splits", varies);
    // policy 2 returns a 128 B aligned read as one CplD (allowed: ends at the
    // request end)
    auto w = split_completions(0x100000000ULL, 128, 64, 512, 2,
                               [] { return rnd(); });
    check("whole-request policy: aligned 128 B read is one CplD",
          w.size() == 1 && w[0] == 128);
  }

  printf("\n=== Results: %d passed, %d failed ===\n", pass, fail);
  return fail > 0 ? 1 : 0;
}
