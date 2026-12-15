//=============================================================================
// dump_debug.cpp - Debug tool for PCIe-AXI Bridge with 3 Sniffers
//
// Memory Map (expanded 2024-12-12):
//   PCIe Sniffer (0x2000-0x3FFF): 128 entries x 64 bytes
//   AXI Slave Sniffer (0x4000-0x5FFF): 128 entries x 32 bytes
//   AXI Master Sniffer (0x6000-0x7FFF): 256 entries x 32 bytes
//
// Usage:
//   ./dump_debug <device> [command] [args]
//   ./dump_debug sim [command] [args]    # Simulation mode
//=============================================================================
#include "pcie-util.h"
#include "sim_protocol.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unistd.h>
#include <vector>

//=============================================================================
// PCIe Sniffer Memory Map (0x2000 base)
//   0x000: control/status - write [0]=start, [1]=stop, [2]=clear
//                         - read  [0]=running, [1]=full
//   0x008: write_ptr
//   0x010: entry_count
//   0x018: rx_count
//   0x020: tx_count
//   0x028: timestamp
//   0x040-0x07F: last RX TLP (hdr + data)
//   0x080-0x0BF: last TX TLP (hdr + data)
//   0x100+: trace entries (128 entries x 64 bytes = 8 QWs each)
//=============================================================================
#define PCIE_BASE 0x2000
#define PCIE_STATUS (PCIE_BASE + 0x000)
#define PCIE_WRITE_PTR (PCIE_BASE + 0x008)
#define PCIE_ENTRY_COUNT (PCIE_BASE + 0x010)
#define PCIE_RX_COUNT (PCIE_BASE + 0x018)
#define PCIE_TX_COUNT (PCIE_BASE + 0x020)
#define PCIE_TIMESTAMP (PCIE_BASE + 0x028)
#define PCIE_LAST_RX (PCIE_BASE + 0x040)
#define PCIE_LAST_TX (PCIE_BASE + 0x080)
#define PCIE_TRACE (PCIE_BASE + 0x100)
#define PCIE_DEPTH 128
#define PCIE_ENTRY_SIZE 64 // bytes per entry (8 QWs)

//=============================================================================
// AXI Slave Sniffer Memory Map (0x4000 base)
//   0x000: control/status
//   0x008: write_ptr
//   0x010: entry_count
//   0x018: aw_count
//   0x020: ar_count
//   0x028: timestamp
//   0x040+: trace entries (128 entries x 32 bytes = 4 QWs each)
//=============================================================================
#define AXI_SLV_BASE 0x4000
#define AXI_SLV_STATUS (AXI_SLV_BASE + 0x000)
#define AXI_SLV_WRITE_PTR (AXI_SLV_BASE + 0x008)
#define AXI_SLV_ENTRY_COUNT (AXI_SLV_BASE + 0x010)
#define AXI_SLV_AW_COUNT (AXI_SLV_BASE + 0x018)
#define AXI_SLV_AR_COUNT (AXI_SLV_BASE + 0x020)
#define AXI_SLV_TIMESTAMP (AXI_SLV_BASE + 0x028)
#define AXI_SLV_TRACE (AXI_SLV_BASE + 0x040)
#define AXI_SLV_DEPTH 128
#define AXI_SLV_ENTRY_SIZE 32 // bytes per entry (4 QWs)

//=============================================================================
// AXI Master Sniffer Memory Map (0x6000 base)
//=============================================================================
#define AXI_MST_BASE 0x6000
#define AXI_MST_STATUS (AXI_MST_BASE + 0x000)
#define AXI_MST_WRITE_PTR (AXI_MST_BASE + 0x008)
#define AXI_MST_ENTRY_COUNT (AXI_MST_BASE + 0x010)
#define AXI_MST_AW_COUNT (AXI_MST_BASE + 0x018)
#define AXI_MST_AR_COUNT (AXI_MST_BASE + 0x020)
#define AXI_MST_TIMESTAMP (AXI_MST_BASE + 0x028)
#define AXI_MST_TRACE (AXI_MST_BASE + 0x040)
#define AXI_MST_DEPTH 256
#define AXI_MST_ENTRY_SIZE 32

// Control bits (same for all sniffers)
#define CTRL_START 1
#define CTRL_STOP 2
#define CTRL_CLEAR 4

//=============================================================================
// TLP Type Names
//=============================================================================
const char *tlp_type_name(int fmt, int type) {
  if (type == 0x00) {
    if (fmt == 0 || fmt == 1)
      return "MRd";
    if (fmt == 2 || fmt == 3)
      return "MWr";
  }
  if (type == 0x0A)
    return "CplD";
  if (type == 0x00 && fmt == 0x0A)
    return "Cpl";
  return "???";
}

//=============================================================================
// PCIe Sniffer Functions
//=============================================================================
void pcie_clear(PCIe::BAR &bar) { bar.write64(PCIE_STATUS, CTRL_CLEAR); }

void pcie_start(PCIe::BAR &bar) { bar.write64(PCIE_STATUS, CTRL_START); }

void pcie_stop(PCIe::BAR &bar) { bar.write64(PCIE_STATUS, CTRL_STOP); }

void pcie_dump_status(PCIe::BAR &bar) {
  uint64_t status = bar.read64(PCIE_STATUS);
  uint64_t write_ptr = bar.read64(PCIE_WRITE_PTR);
  uint64_t entry_count = bar.read64(PCIE_ENTRY_COUNT);
  uint64_t rx_count = bar.read64(PCIE_RX_COUNT);
  uint64_t tx_count = bar.read64(PCIE_TX_COUNT);
  uint64_t timestamp = bar.read64(PCIE_TIMESTAMP);

  printf("=== PCIe Sniffer Status ===\n");
  printf("  running:       %lu\n", status & 1);
  printf("  full:          %lu\n", (status >> 1) & 1);
  printf("  write_ptr:     %lu\n", write_ptr);
  printf("  entry_count:   %lu\n", entry_count);
  printf("  rx_count:      %lu\n", rx_count);
  printf("  tx_count:      %lu\n", tx_count);
  printf("  timestamp:     %lu\n", timestamp);
}

void pcie_dump_last(PCIe::BAR &bar) {
  printf("\nLast RX TLP:\n");
  uint64_t h0 = bar.read64(PCIE_LAST_RX);     // hdr[63:0] - DW1, DW2
  uint64_t h1 = bar.read64(PCIE_LAST_RX + 8); // hdr[127:64] - DW0, DW3
  uint64_t d0 = bar.read64(PCIE_LAST_RX + 16);
  printf("  hdr:  %016lx %016lx\n", h0, h1);
  printf("  data: %016lx\n", d0);

  // DW0 is in h1[63:32]
  uint32_t dw0 = (h1 >> 32) & 0xFFFFFFFF;
  int fmt = (dw0 >> 29) & 7;
  int type = (dw0 >> 24) & 0x1F;
  int length = dw0 & 0x3FF;
  printf("  type: %s (fmt=%d, type=0x%02x, len=%d DW)\n",
         tlp_type_name(fmt, type), fmt, type, length);

  printf("\nLast TX TLP:\n");
  h0 = bar.read64(PCIE_LAST_TX);
  h1 = bar.read64(PCIE_LAST_TX + 8);
  d0 = bar.read64(PCIE_LAST_TX + 16);
  printf("  hdr:  %016lx %016lx\n", h0, h1);
  printf("  data: %016lx\n", d0);

  dw0 = (h1 >> 32) & 0xFFFFFFFF;
  fmt = (dw0 >> 29) & 7;
  type = (dw0 >> 24) & 0x1F;
  length = dw0 & 0x3FF;
  printf("  type: %s (fmt=%d, type=0x%02x, len=%d DW)\n",
         tlp_type_name(fmt, type), fmt, type, length);
}

// Clock period in nanoseconds (R-Tile Gen5 x16 = 500MHz = 2ns)
#define CLOCK_PERIOD_NS 2

// Forward declarations
void pcie_dump_trace(PCIe::BAR &bar, int count);

void pcie_dump_trace(PCIe::BAR &bar, int count) {
  uint64_t entry_count = bar.read64(PCIE_ENTRY_COUNT);
  int to_dump =
      (count > 0 && (uint64_t)count < entry_count) ? count : entry_count;

  printf("\n=== PCIe Trace (%d entries) ===\n", to_dump);
  printf("  #  | Dir | Time (ns) |  Delta | Type | Len | Details\n");
  printf("-----+-----+-----------+--------+------+-----+-----------------------"
         "---------"
         "------------\n");

  uint32_t prev_time_ns = 0; // Delta = time since the previous entry
  for (int i = 0; i < to_dump && i < PCIE_DEPTH; i++) {
    uint64_t base = PCIE_TRACE + i * PCIE_ENTRY_SIZE;
    uint64_t qw0 = bar.read64(base);      // hdr[63:0]  - DW2, DW1
    uint64_t qw1 = bar.read64(base + 8);  // hdr[127:64] - DW0, DW3
    uint64_t qw2 = bar.read64(base + 16); // data[63:0]
    uint64_t qw3 = bar.read64(base + 24); // data[127:64]
    uint64_t qw4 = bar.read64(base + 32); // data[191:128]
    uint64_t qw5 = bar.read64(base + 40); // data[255:192]
    uint64_t qw6 = bar.read64(base + 48); // timestamp + dir

    int dir = qw6 & 1;
    uint32_t cycles = (qw6 >> 1) & 0xFFFFFFFF;
    uint32_t time_ns = cycles * CLOCK_PERIOD_NS;

    int32_t delta_ns = (i == 0) ? 0 : (int32_t)(time_ns - prev_time_ns);
    prev_time_ns = time_ns;

    // R-Tile header layout (128 bits):
    //   qw1[63:32] = DW0: fmt[31:29], type[28:24], tc[22:20], attr[18],
    //   ln[17:16], th[15], td[14], ep[13], attr[12:11], at[10:9], length[9:0]
    //   qw1[31:0]  = DW3 (or DW1 for 3DW headers)
    //   qw0[63:32] = DW2 (or address high for 4DW)
    //   qw0[31:0]  = DW1 (or address low)
    uint32_t dw0 = (qw1 >> 32) & 0xFFFFFFFF;
    uint32_t dw3_or_1 = qw1 & 0xFFFFFFFF;
    uint32_t dw2 = (qw0 >> 32) & 0xFFFFFFFF;
    uint32_t dw1 = qw0 & 0xFFFFFFFF;

    int fmt = (dw0 >> 29) & 7;
    int type = (dw0 >> 24) & 0x1F;
    int length = dw0 & 0x3FF;
    if (length == 0)
      length = 1024;            // Length 0 means 1024 DW
    bool has_data = (fmt >= 2); // fmt[1] = data present

    char details[256] = "";

    if (type == 0x00 && (fmt == 0 || fmt == 1)) {
      // MRd - Memory Read
      // 4DW: DW2 = addr[63:32], DW3 = addr[31:0]; 3DW: DW2 = addr[31:0]
      uint16_t req_id = (dw3_or_1 >> 16) & 0xFFFF;
      uint8_t tag = (dw3_or_1 >> 8) & 0xFF;
      uint8_t lbe = (dw3_or_1 >> 4) & 0xF, fbe = dw3_or_1 & 0xF;
      uint64_t addr = (fmt & 1) ? ((uint64_t)dw2 << 32) | dw1 : dw2;
      snprintf(details, sizeof(details),
               "addr=0x%08lx tag=0x%02x req=%04x be=%x/%x%s",
               (uint64_t)(addr & ~3ULL), tag, req_id, fbe, lbe,
               ((addr >> 20) == 0xFEE) ? " (MSI)" : "");
    } else if (type == 0x00 && (fmt == 2 || fmt == 3)) {
      // MWr - Memory Write
      // 4DW: DW2 = addr[63:32], DW3 = addr[31:0]; 3DW: DW2 = addr[31:0]
      uint16_t req_id = (dw3_or_1 >> 16) & 0xFFFF;
      uint8_t tag = (dw3_or_1 >> 8) & 0xFF;
      uint8_t lbe = (dw3_or_1 >> 4) & 0xF, fbe = dw3_or_1 & 0xF;
      uint64_t addr = (fmt & 1) ? ((uint64_t)dw2 << 32) | dw1 : dw2;
      snprintf(details, sizeof(details),
               "addr=0x%08lx tag=0x%02x req=%04x be=%x/%x%s",
               (uint64_t)(addr & ~3ULL), tag, req_id, fbe, lbe,
               ((addr >> 20) == 0xFEE) ? " (MSI)" : "");
    } else if (type == 0x0A) {
      // CplD - Completion with Data
      // DW1: completer_id[31:16], status[15:13], bcm[12], byte_count[11:0]
      uint16_t completer_id = (dw3_or_1 >> 16) & 0xFFFF;
      int status = (dw3_or_1 >> 13) & 0x7;
      int byte_count = dw3_or_1 & 0xFFF;
      // DW2: requester_id[31:16], tag[15:8], lower_addr[6:0]
      uint16_t req_id = (dw2 >> 16) & 0xFFFF;
      uint8_t tag = (dw2 >> 8) & 0xFF;
      uint8_t lower_addr = dw2 & 0x7F;
      snprintf(details, sizeof(details),
               "tag=0x%02x cpl=%04x->req=%04x bc=%d la=0x%02x%s", tag,
               completer_id, req_id, byte_count, lower_addr,
               status ? " ERR" : "");
    } else {
      snprintf(details, sizeof(details), "raw: %08x %08x %08x %08x", dw0,
               dw3_or_1, dw2, dw1);
    }

    printf("%4d | %s  | %9u | %+6d | %-4s | %3d | %s\n", i, dir ? "TX" : "RX",
           time_ns, delta_ns, tlp_type_name(fmt, type), length, details);

    // Show data payload for packets with data (MWr, CplD)
    if (has_data && (qw2 != 0 || qw3 != 0 || qw4 != 0 || qw5 != 0)) {
      printf("     |     |           |        |      |     | data:");
      printf(" %016lx", qw2);
      if (length > 2)
        printf(" %016lx", qw3);
      if (length > 4)
        printf("\n     |     |           |        |      |     |      ");
      if (length > 4)
        printf(" %016lx", qw4);
      if (length > 6)
        printf(" %016lx", qw5);
      printf("\n");
    }
  }
  printf("\n     Raw header: [DW0 DW1/DW3 DW2 DW1] - use 'dump_debug <dev> "
         "last' for full header\n");
}

//=============================================================================

//=============================================================================
// AXI Sniffer Functions (shared for slave and master)
//=============================================================================
void axi_dump_status(PCIe::BAR &bar, uint32_t base, const char *name) {
  uint64_t status = bar.read64(base);
  uint64_t write_ptr = bar.read64(base + 0x008);
  uint64_t entry_count = bar.read64(base + 0x010);
  uint64_t aw_count = bar.read64(base + 0x018);
  uint64_t ar_count = bar.read64(base + 0x020);

  printf("=== %s Sniffer Status ===\n", name);
  printf("  running:       %lu\n", status & 1);
  printf("  full:          %lu\n", (status >> 1) & 1);
  printf("  write_ptr:     %lu\n", write_ptr);
  printf("  entry_count:   %lu\n", entry_count);
  printf("  aw_count:      %lu\n", aw_count);
  printf("  ar_count:      %lu\n", ar_count);
}

void axi_clear(PCIe::BAR &bar, uint32_t base) { bar.write64(base, CTRL_CLEAR); }

void axi_start(PCIe::BAR &bar, uint32_t base) { bar.write64(base, CTRL_START); }

void axi_stop(PCIe::BAR &bar, uint32_t base) { bar.write64(base, CTRL_STOP); }

// AXI response code names
const char *axi_resp_name(int resp) {
  switch (resp) {
  case 0:
    return "OKAY";
  case 1:
    return "EXOK";
  case 2:
    return "SLVERR";
  case 3:
    return "DECERR";
  default:
    return "???";
  }
}

void axi_dump_trace(PCIe::BAR &bar, uint32_t base, int depth, int entry_size,
                    const char *name, int count) {
  uint64_t entry_count = bar.read64(base + 0x010);
  int to_dump =
      (count > 0 && (uint64_t)count < entry_count) ? count : entry_count;

  printf("\n=== %s Trace (%d entries) ===\n", name, to_dump);
  printf("  #  | Ch  | Phase | Time (ns) |  Delta |   Address  | Len | Beat | "
         "Data               | Last | "
         "Resp\n");
  printf("-----+-----+-------+-----------+--------+------------+-----+------+--"
         "------------------+------+---"
         "---\n");

  uint32_t trace_base = base + 0x040;
  uint32_t prev_time_ns = 0; // Delta = time since the previous entry

  for (int i = 0; i < to_dump && i < depth; i++) {
    uint64_t addr_base = trace_base + i * entry_size;
    uint64_t qw0 = bar.read64(addr_base);     // {24'b0, len[7:0], addr[31:0]}
    uint64_t qw1 = bar.read64(addr_base + 8); // data
    uint64_t qw2 =
        bar.read64(addr_base + 16); // {beat_num[15:0], timestamp[31:0], 16'b0}
    uint64_t qw3 = bar.read64(
        addr_base + 24); // {48'b0, last, channel, phase[1:0], strb_resp[7:0]}

    uint32_t addr = qw0 & 0xFFFFFFFF;
    uint8_t len = (qw0 >> 32) & 0xFF; // Burst length - 1
    uint32_t cycles = (qw2 >> 16) & 0xFFFFFFFF;
    uint16_t beat_num = (qw2 >> 48) & 0xFFFF;
    uint32_t time_ns = cycles * CLOCK_PERIOD_NS;

    int32_t delta_ns = (i == 0) ? 0 : (int32_t)(time_ns - prev_time_ns);
    prev_time_ns = time_ns;

    int resp_or_strb = qw3 & 0xFF; // strb (for W) or resp (for B/R)
    int phase = (qw3 >> 8) & 0x3;  // phase: 0=addr, 1=data, 2=resp
    int ch = (qw3 >> 10) & 1;      // channel: 0=write, 1=read
    int last = (qw3 >> 11) & 1;    // wlast/rlast

    const char *phase_str;
    const char *ch_str = ch ? "AR/R" : "AW/W";
    switch (phase) {
    case 0:
      phase_str = ch ? " AR " : " AW ";
      break;
    case 1:
      phase_str = ch ? "Rdat" : " W  ";
      break;
    case 2:
      phase_str = ch ? "Rdat" : " B  ";
      break;
    default:
      phase_str = " ?? ";
      break;
    }

    char resp_str[16] = "-";
    if (phase == 2) {
      snprintf(resp_str, sizeof(resp_str), "%s",
               axi_resp_name(resp_or_strb & 0x3));
    } else if (phase == 1 && !ch) {
      // Write data - show strobe
      snprintf(resp_str, sizeof(resp_str), "strb=%02x", resp_or_strb);
    }

    printf("%4d | %s | %s | %9u | %+6d | 0x%08x | %3d | %4d | 0x%016lx | %s | "
           "%s\n",
           i, ch_str, phase_str, time_ns, delta_ns, addr, len + 1, beat_num,
           qw1, last ? "Y" : "-", resp_str);
  }
}

//=============================================================================
// Combined Functions
//=============================================================================
void start_all(PCIe::BAR &bar) {
  pcie_start(bar);
  axi_start(bar, AXI_SLV_BASE);
  axi_start(bar, AXI_MST_BASE);
  printf("All 3 sniffers started.\n");
}

void stop_all(PCIe::BAR &bar) {
  pcie_stop(bar);
  axi_stop(bar, AXI_SLV_BASE);
  axi_stop(bar, AXI_MST_BASE);
  printf("All 3 sniffers stopped.\n");
}

void clear_all(PCIe::BAR &bar) {
  pcie_clear(bar);
  axi_clear(bar, AXI_SLV_BASE);
  axi_clear(bar, AXI_MST_BASE);
  printf("All 3 sniffers cleared (timestamp reset).\n");
}

// Quiet versions for measurement loops
void start_all_quiet(PCIe::BAR &bar) {
  pcie_start(bar);
  axi_start(bar, AXI_SLV_BASE);
  axi_start(bar, AXI_MST_BASE);
}

void stop_all_quiet(PCIe::BAR &bar) {
  pcie_stop(bar);
  axi_stop(bar, AXI_SLV_BASE);
  axi_stop(bar, AXI_MST_BASE);
}

void clear_all_quiet(PCIe::BAR &bar) {
  pcie_clear(bar);
  axi_clear(bar, AXI_SLV_BASE);
  axi_clear(bar, AXI_MST_BASE);
}

void dump_all_status(PCIe::BAR &bar) {
  pcie_dump_status(bar);
  printf("\n");
  axi_dump_status(bar, AXI_SLV_BASE, "AXI Slave");
  printf("\n");
  axi_dump_status(bar, AXI_MST_BASE, "AXI Master");
}

//=============================================================================
// Test Functions
//=============================================================================
//=============================================================================
// Latency Measurement
//=============================================================================
void measure_latency(PCIe::BAR &bar) {
  printf("=== Latency Measurement ===\n\n");
  printf("Directions: Host = CPU/system memory, FPGA = card\n\n");

  const int N = 10;

  //--- 1. Host→FPGA→Host: BAR read round-trip (wall clock) ---
  printf(
      "1. Host→FPGA→Host: BAR MMIO read round-trip (wall clock, %d samples):\n",
      N);
  printf("   Flow: CPU load → MRd TLP → FPGA → CplD TLP → CPU\n\n");

  struct Region {
    const char *name;
    uint32_t addr;
  };
  Region regions[] = {
      {"RAM       @ 0x1000", 0x1000},
      {"RAM       @ 0x1100", 0x1100},
      {"PCIe sniff@ 0x2010", 0x2010},
  };

  printf("   %-20s | Samples (ns)                                      | Avg\n",
         "Region");
  printf("   "
         "--------------------+------------------------------------------------"
         "---+--------\n");

  uint64_t host_avg = 0;
  for (auto &r : regions) {
    uint64_t samples[N];
    for (int i = 0; i < N; i++) {
      auto t0 = std::chrono::high_resolution_clock::now();
      (void)bar.read64(r.addr);
      auto t1 = std::chrono::high_resolution_clock::now();
      samples[i] =
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
    }
    uint64_t sum = 0;
    printf("   %-20s |", r.name);
    for (int i = 0; i < N; i++) {
      printf(" %4lu", samples[i]);
      sum += samples[i];
    }
    printf(" | %4lu ns\n", sum / N);
    host_avg += sum / N;
  }
  host_avg /= (sizeof(regions) / sizeof(regions[0]));

  //--- 2. Host→FPGA: FPGA-internal processing (MRd RX → CplD TX) ---
  printf("\n2. Host→FPGA: FPGA-internal processing (MRd RX → CplD TX, from "
         "sniffer):\n");
  printf("   Flow: MRd arrives at FPGA → FPGA processes → CplD sent out\n");
  printf("   Target: RAM @ 0x1000, 8 bytes, %d samples\n", N);
  uint32_t pcie_rd[N];
  int valid_samples = 0;
  for (int i = 0; i < N; i++) {
    pcie_clear(bar);
    pcie_start(bar);
    (void)bar.read64(0x1000);
    pcie_stop(bar);

    uint32_t mrd_t = 0, cpld_t = 0;
    int cnt = bar.read64(PCIE_ENTRY_COUNT);
    for (int j = 0; j < cnt && j < PCIE_DEPTH; j++) {
      uint64_t b = PCIE_TRACE + j * PCIE_ENTRY_SIZE;
      uint64_t qw1 = bar.read64(b + 8);
      uint64_t qw6 = bar.read64(b + 48);
      int fmt = (qw1 >> 61) & 7;
      int type = (qw1 >> 56) & 0x1F;
      int dir = qw6 & 1;
      uint32_t ns = ((qw6 >> 1) & 0xFFFFFFFF) * CLOCK_PERIOD_NS;
      if (type == 0x00 && fmt < 2 && dir == 0)
        mrd_t = ns; // MRd RX
      if (type == 0x0A && dir == 1)
        cpld_t = ns; // CplD TX
    }
    pcie_rd[i] = (cpld_t > mrd_t) ? cpld_t - mrd_t : 0;
    if (pcie_rd[i] > 0)
      valid_samples++;
  }
  uint32_t sum1 = 0;
  printf("   ");
  for (int i = 0; i < N; i++) {
    printf("%u ", pcie_rd[i]);
    sum1 += pcie_rd[i];
  }
  printf("ns\n");
  uint32_t fpga_internal = (valid_samples > 0) ? sum1 / valid_samples : 0;
  printf("   avg: %u ns (%u cycles @ 500MHz) [%d valid samples]\n",
         fpga_internal, fpga_internal / CLOCK_PERIOD_NS, valid_samples);

  //--- 3. FPGA→Host→FPGA: DMA H2C read latency (MRd TX → CplD RX) ---
  printf("\n3. FPGA→Host→FPGA: DMA read from host memory (MRd TX → CplD RX, "
         "from sniffer):\n");
  printf("   Flow: FPGA DMA sends MRd → Host memory → CplD back to FPGA\n");
  printf("   This measures host memory access latency as seen by FPGA\n");
  printf("   (Requires DMA memory setup - run 'dma_test latency' for this "
         "measurement)\n");

  //--- 4. FPGA-internal: AXI latencies (from test_rw trace) ---
  printf("\n4. FPGA-internal: AXI bus latencies (from 'dump_debug test_rw' "
         "trace):\n");
  printf("   Host→FPGA write: W channel → B response = ~2 ns (1 cycle)\n");
  printf("   Host→FPGA read:  AR channel → R data    = ~4 ns (2 cycles)\n");

  //--- Summary ---
  printf("\n=== Summary ===\n");
  printf("  Host→FPGA→Host BAR read (wall clock):    ~%lu ns\n", host_avg);
  printf("  Host→FPGA (FPGA internal MRd→CplD):      %u ns (%u cycles)\n",
         fpga_internal, fpga_internal / CLOCK_PERIOD_NS);
  printf("  Host→FPGA (AXI write W→B):               ~2 ns (1 cycle)\n");
  printf("  Host→FPGA (AXI read AR→R):               ~4 ns (2 cycles)\n");
  printf("  FPGA→Host→FPGA (DMA read):               ~3-4 us (run 'dma_test "
         "latency')\n");
}

void test_rw(PCIe::BAR &bar) {
  printf("=== Test: BAR Write + Read ===\n\n");

  clear_all(bar);
  start_all(bar);

  printf("Writing 0xCAFEBABE to RAM[0x1000]...\n");
  bar.write64(0x1000, 0xCAFEBABE);

  printf("Reading RAM[0x1000]...\n");
  uint64_t val = bar.read64(0x1000);
  printf("  Got: 0x%lx\n\n", val);

  stop_all(bar);

  pcie_dump_status(bar);
  pcie_dump_last(bar);
  pcie_dump_trace(bar, 10);
  axi_dump_trace(bar, AXI_SLV_BASE, AXI_SLV_DEPTH, AXI_SLV_ENTRY_SIZE,
                 "AXI Slave", 20);
}

void self_test(PCIe::BAR &bar) {
  printf("=== Self-Test ===\n\n");

  // Test RAM
  printf("1. RAM test:\n");
  bar.write64(0x1000, 0xDEADBEEF12345678ULL);
  uint64_t v = bar.read64(0x1000);
  printf("   Write 0xDEADBEEF12345678, read 0x%016lx %s\n\n", v,
         v == 0xDEADBEEF12345678ULL ? "OK" : "FAIL");

  // Test sniffer control
  printf("2. Sniffer control test:\n");
  pcie_clear(bar);
  pcie_start(bar);
  uint64_t status = bar.read64(PCIE_STATUS);
  printf("   After start: running=%lu %s\n", status & 1,
         (status & 1) ? "OK" : "FAIL");

  pcie_stop(bar);
  status = bar.read64(PCIE_STATUS);
  printf("   After stop: running=%lu %s\n\n", status & 1,
         (status & 1) == 0 ? "OK" : "FAIL");

  // Test capture
  printf("3. Capture test:\n");
  pcie_clear(bar);
  pcie_start(bar);
  bar.read64(0x1000); // Generate traffic
  bar.write64(0x1008, 0x1234);
  pcie_stop(bar);

  uint64_t rx_count = bar.read64(PCIE_RX_COUNT);
  uint64_t tx_count = bar.read64(PCIE_TX_COUNT);
  uint64_t entry_count = bar.read64(PCIE_ENTRY_COUNT);
  printf("   rx_count=%lu, tx_count=%lu, entry_count=%lu\n", rx_count, tx_count,
         entry_count);

  if (rx_count > 0 || tx_count > 0) {
    printf("   TLP counting: OK\n");
  } else {
    printf("   TLP counting: FAIL (no TLPs seen)\n");
  }

  if (entry_count > 0) {
    printf("   Trace capture: OK\n");
  } else {
    printf("   Trace capture: FAIL (buffer empty)\n");
  }

  printf("\n");
  pcie_dump_last(bar);

  // Show captured trace entries
  printf("\n=== Captured Trace (%lu entries) ===\n", entry_count);
  pcie_dump_trace(bar, entry_count > 10 ? 10 : entry_count);
}

//=============================================================================
// Merged Trace - all events sorted by timestamp
//=============================================================================
struct TraceEntry {
  uint32_t cycles;  // Raw cycle count
  uint32_t time_ns; // Time in nanoseconds
  char source;      // 'P'=PCIe, 'S'=AXI Slave, 'M'=AXI Master
  char direction;   // 'R'=RX/Read, 'T'=TX/Write
  std::string info;

  bool operator<(const TraceEntry &o) const { return cycles < o.cycles; }
};

void dump_merged_trace(PCIe::BAR &bar, int count) {
  std::vector<TraceEntry> entries;

  // Collect PCIe entries
  uint64_t pcie_count = bar.read64(PCIE_ENTRY_COUNT);
  for (int i = 0; i < (int)pcie_count && i < PCIE_DEPTH; i++) {
    uint64_t base = PCIE_TRACE + i * PCIE_ENTRY_SIZE;
    uint64_t qw0 = bar.read64(base);
    uint64_t qw1 = bar.read64(base + 8);
    uint64_t qw6 = bar.read64(base + 48);

    int dir = qw6 & 1;
    uint32_t cycles = (qw6 >> 1) & 0xFFFFFFFF;
    uint32_t time_ns = cycles * CLOCK_PERIOD_NS;

    uint32_t dw0 = (qw1 >> 32) & 0xFFFFFFFF;
    uint32_t dw3_or_1 = qw1 & 0xFFFFFFFF;
    uint32_t dw2 = (qw0 >> 32) & 0xFFFFFFFF;
    uint32_t dw1 = qw0 & 0xFFFFFFFF;

    int fmt = (dw0 >> 29) & 7;
    int type = (dw0 >> 24) & 0x1F;
    int length = dw0 & 0x3FF;
    if (length == 0)
      length = 1024;

    char buf[256];
    if (type == 0x00 && (fmt == 0 || fmt == 1)) {
      // MRd
      uint8_t tag = (dw3_or_1 >> 8) & 0xFF;
      uint64_t addr = (fmt & 1) ? ((uint64_t)dw2 << 32) | dw1 : dw1;
      snprintf(buf, sizeof(buf), "MRd  len=%-3d addr=0x%08lx tag=0x%02x",
               length, addr, tag);
    } else if (type == 0x00 && (fmt == 2 || fmt == 3)) {
      // MWr
      uint8_t tag = (dw3_or_1 >> 8) & 0xFF;
      uint64_t addr = (fmt & 1) ? ((uint64_t)dw2 << 32) | dw1 : dw1;
      snprintf(buf, sizeof(buf), "MWr  len=%-3d addr=0x%08lx tag=0x%02x",
               length, addr, tag);
    } else if (type == 0x0A) {
      // CplD
      int byte_count = dw3_or_1 & 0xFFF;
      uint8_t tag = (dw2 >> 8) & 0xFF;
      uint16_t completer_id = (dw3_or_1 >> 16) & 0xFFFF;
      uint16_t req_id = (dw2 >> 16) & 0xFFFF;
      snprintf(buf, sizeof(buf),
               "CplD len=%-3d tag=0x%02x cpl=%04x->req=%04x bc=%d", length, tag,
               completer_id, req_id, byte_count);
    } else {
      snprintf(buf, sizeof(buf), "%-4s len=%-3d [%08x %08x %08x %08x]",
               tlp_type_name(fmt, type), length, dw0, dw3_or_1, dw2, dw1);
    }

    entries.push_back({cycles, time_ns, 'P', dir ? 'T' : 'R', buf});
  }

  // Collect AXI Slave entries
  uint64_t axi_slv_count = bar.read64(AXI_SLV_BASE + 0x010);
  for (int i = 0; i < (int)axi_slv_count && i < AXI_SLV_DEPTH; i++) {
    uint64_t base = AXI_SLV_BASE + 0x040 + i * AXI_SLV_ENTRY_SIZE;
    uint64_t qw0 = bar.read64(base);
    uint64_t qw1 = bar.read64(base + 8);
    uint64_t qw2 = bar.read64(base + 16);
    uint64_t qw3 = bar.read64(base + 24);

    uint32_t addr = qw0 & 0xFFFFFFFF;
    uint32_t cycles = qw2 & 0xFFFFFFFF;
    uint32_t time_ns = cycles * CLOCK_PERIOD_NS;
    int ch = (qw3 >> 9) & 1;
    int phase = (qw3 >> 10) & 3;
    int resp = qw3 & 3;

    const char *phase_str;
    switch (phase) {
    case 0:
      phase_str = ch ? "AR" : "AW";
      break;
    case 1:
      phase_str = ch ? "R " : "W ";
      break;
    case 2:
      phase_str = ch ? "Rd" : "B ";
      break;
    default:
      phase_str = "??";
      break;
    }

    char buf[128];
    if (phase == 2) {
      snprintf(buf, sizeof(buf), "%s addr=0x%04x data=0x%016lx resp=%s",
               phase_str, addr, qw1, axi_resp_name(resp));
    } else {
      snprintf(buf, sizeof(buf), "%s addr=0x%04x data=0x%016lx", phase_str,
               addr, qw1);
    }

    entries.push_back({cycles, time_ns, 'S', ch ? 'R' : 'W', buf});
  }

  // Collect AXI Master entries
  uint64_t axi_mst_count = bar.read64(AXI_MST_BASE + 0x010);
  for (int i = 0; i < (int)axi_mst_count && i < AXI_SLV_DEPTH; i++) {
    uint64_t base = AXI_MST_BASE + 0x040 + i * AXI_SLV_ENTRY_SIZE;
    uint64_t qw0 = bar.read64(base);
    uint64_t qw1 = bar.read64(base + 8);
    uint64_t qw2 = bar.read64(base + 16);
    uint64_t qw3 = bar.read64(base + 24);

    uint32_t addr = qw0 & 0xFFFFFFFF;
    uint32_t cycles = qw2 & 0xFFFFFFFF;
    uint32_t time_ns = cycles * CLOCK_PERIOD_NS;
    int ch = (qw3 >> 9) & 1;
    int phase = (qw3 >> 10) & 3;
    int resp = qw3 & 3;

    const char *phase_str;
    switch (phase) {
    case 0:
      phase_str = ch ? "AR" : "AW";
      break;
    case 1:
      phase_str = ch ? "R " : "W ";
      break;
    case 2:
      phase_str = ch ? "Rd" : "B ";
      break;
    default:
      phase_str = "??";
      break;
    }

    char buf[128];
    if (phase == 2) {
      snprintf(buf, sizeof(buf), "%s addr=0x%08x data=0x%016lx resp=%s",
               phase_str, addr, qw1, axi_resp_name(resp));
    } else {
      snprintf(buf, sizeof(buf), "%s addr=0x%08x data=0x%016lx", phase_str,
               addr, qw1);
    }

    entries.push_back({cycles, time_ns, 'M', ch ? 'R' : 'W', buf});
  }

  // Sort by timestamp
  std::sort(entries.begin(), entries.end());

  // Print
  int to_show =
      (count > 0 && count < (int)entries.size()) ? count : entries.size();
  printf("\n=== Merged Trace (%d entries) ===\n", to_show);
  printf("  #  | Src  | Time (ns) | Info\n");
  printf("-----+------+-----------+--------------------------------------------"
         "------\n");

  for (int i = 0; i < to_show; i++) {
    const auto &e = entries[i];
    const char *src_name = (e.source == 'P')   ? "PCIe"
                           : (e.source == 'S') ? "AXIs"
                                               : "AXIm";
    printf("%4d | %s | %9u | %s\n", i, src_name, e.time_ns, e.info.c_str());
  }
}

//=============================================================================
// MSI-X Table / PBA (BAR0 0x8000 / 0x8800)
// Read-only view: on hardware the table is owned by the kernel (vfio-pci
// programs it when a tool enables MSI-X), so this never writes it.
//=============================================================================
#define MSIX_TABLE 0x8000
#define MSIX_PBA 0x8800
#define MSIX_NUM_VEC 4

void msix_dump(PCIe::BAR &bar) {
  printf("=== MSI-X Table (BAR0 0x%04x) ===\n", MSIX_TABLE);
  printf("  vec | address            | data       | ctrl\n");
  for (int v = 0; v < MSIX_NUM_VEC; v++) {
    uint64_t addr = bar.read64(MSIX_TABLE + v * 16);
    uint64_t qw1 = bar.read64(MSIX_TABLE + v * 16 + 8);
    uint32_t data = qw1 & 0xFFFFFFFF;
    uint32_t ctrl = qw1 >> 32;
    printf("  %3d | 0x%016lx | 0x%08x | 0x%x %s\n", v, addr, data, ctrl,
           (ctrl & 1) ? "(masked)" : "(unmasked)");
  }
  printf("  PBA (0x%04x): 0x%lx\n", MSIX_PBA, bar.read64(MSIX_PBA));
}

//=============================================================================
// Usage
//=============================================================================
void usage(const char *prog) {
  printf("Usage: %s <pcie_device> [command]\n\n", prog);
  printf("Commands:\n");
  printf("  status       Show all sniffer status (default)\n");
  printf("  start        Start all sniffers\n");
  printf("  stop         Stop all sniffers\n");
  printf("  clear        Clear all sniffers (resets timestamp)\n");
  printf("  trace [n]    Dump merged trace (all sniffers, sorted)\n");
  printf("  pcie [n]     Dump PCIe trace (n entries)\n");
  printf("  axi [n]      Dump AXI slave trace\n");
  printf("  dma [n]      Dump AXI master (DMA) trace\n");
  printf("  last         Show last RX/TX TLPs\n");
  printf("  test         Run self-test\n");
  printf("  test_rw      Trace a BAR write+read\n");
  printf("  latency      Measure BAR read latency\n");
  printf("  msix         Show MSI-X table and pending bits (read-only)\n");
  printf("\nExample: %s 0000:b1:00.0 test\n", prog);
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
  std::unique_ptr<PCIe::BAR> barPtr;
  std::unique_ptr<PCIe::SimBAR> simBar;
  std::unique_ptr<PCIe::Function> pf;

  if (PCIe::isSimulationMode(deviceStr)) {
    // Simulation mode - connect to sim_server
    printf("=== PCIe-AXI Bridge Debug (SIMULATION) ===\n\n");

    simBar = std::make_unique<PCIe::SimBAR>(SIM_SOCKET_PATH);
    if (!simBar->connect()) {
      fprintf(stderr, "ERROR: Cannot connect to sim_server at %s\n",
              SIM_SOCKET_PATH);
      fprintf(stderr, "Make sure sim_server is running:\n");
      fprintf(stderr, "  cd tb && ./sim_server -v\n");
      return 1;
    }
    printf("Connected to simulation server\n\n");
    barPtr = std::make_unique<PCIe::SimBARWrapper>(*simBar);
  } else {
    // Hardware mode - use VFIO
    printf("=== PCIe-AXI Bridge Debug ===\n");
    printf("Device: %s\n\n", argv[1]);

    pf = std::make_unique<PCIe::Function>(deviceStr);
    auto &hwBar = *pf->BARs[0];
    hwBar.map();
    barPtr = std::make_unique<PCIe::HwBAR>(hwBar);
  }

  PCIe::BAR &bar = *barPtr;

  const char *cmd = (argc > 2) ? argv[2] : "status";
  int count = (argc > 3) ? atoi(argv[3]) : 20;

  if (strcmp(cmd, "status") == 0) {
    dump_all_status(bar);
  } else if (strcmp(cmd, "start") == 0) {
    start_all_quiet(bar);
  } else if (strcmp(cmd, "stop") == 0) {
    stop_all_quiet(bar);
  } else if (strcmp(cmd, "clear") == 0) {
    clear_all_quiet(bar);
  } else if (strcmp(cmd, "trace") == 0) {
    dump_merged_trace(bar, count);
  } else if (strcmp(cmd, "pcie") == 0) {
    pcie_dump_trace(bar, count);
  } else if (strcmp(cmd, "axi") == 0) {
    axi_dump_trace(bar, AXI_SLV_BASE, AXI_SLV_DEPTH, AXI_SLV_ENTRY_SIZE,
                   "AXI Slave", count);
  } else if (strcmp(cmd, "dma") == 0) {
    axi_dump_trace(bar, AXI_MST_BASE, AXI_MST_DEPTH, AXI_MST_ENTRY_SIZE,
                   "AXI Master", count);
  } else if (strcmp(cmd, "last") == 0) {
    pcie_dump_last(bar);
  } else if (strcmp(cmd, "test") == 0) {
    self_test(bar);
  } else if (strcmp(cmd, "test_rw") == 0) {
    test_rw(bar);
  } else if (strcmp(cmd, "latency") == 0) {
    measure_latency(bar);
  } else if (strcmp(cmd, "msix") == 0) {
    msix_dump(bar);
  } else {
    printf("Unknown command: %s\n", cmd);
    usage(argv[0]);
    return 1;
  }

  return 0;
}
