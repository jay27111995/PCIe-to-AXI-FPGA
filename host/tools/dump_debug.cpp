//=============================================================================
// dump_debug.cpp - Debug tool for PCIe-AXI Bridge with 3 Sniffers
//
// New Memory Map (refactored 2024-11-25):
//   PCIe Sniffer (0x2000-0x2FFF): 32 entries x 64 bytes
//   AXI Slave Sniffer (0x3000-0x37FF): 64 entries x 32 bytes
//   AXI Master Sniffer (0x3800-0x3FFF): 64 entries x 32 bytes
//
// Usage:
//   ./dump_debug <device> [command] [args]
//   ./dump_debug sim [command] [args]    # Simulation mode
//=============================================================================
#include "pcie-util.h"
#include "sim_protocol.h"
#include <algorithm>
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
//   0x100+: trace entries (32 entries x 64 bytes = 8 QWs each)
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
#define PCIE_DEPTH 32
#define PCIE_ENTRY_SIZE 64 // bytes per entry (8 QWs)

//=============================================================================
// AXI Slave Sniffer Memory Map (0x3000 base)
//   0x000: control/status
//   0x008: write_ptr
//   0x010: entry_count
//   0x018: aw_count
//   0x020: ar_count
//   0x028: timestamp
//   0x040+: trace entries (64 entries x 32 bytes = 4 QWs each)
//=============================================================================
#define AXI_SLV_BASE 0x3000
#define AXI_SLV_STATUS (AXI_SLV_BASE + 0x000)
#define AXI_SLV_WRITE_PTR (AXI_SLV_BASE + 0x008)
#define AXI_SLV_ENTRY_COUNT (AXI_SLV_BASE + 0x010)
#define AXI_SLV_AW_COUNT (AXI_SLV_BASE + 0x018)
#define AXI_SLV_AR_COUNT (AXI_SLV_BASE + 0x020)
#define AXI_SLV_TIMESTAMP (AXI_SLV_BASE + 0x028)
#define AXI_SLV_TRACE (AXI_SLV_BASE + 0x040)
#define AXI_SLV_DEPTH 64
#define AXI_SLV_ENTRY_SIZE 32 // bytes per entry (4 QWs)

//=============================================================================
// AXI Master Sniffer Memory Map (0x3800 base)
//=============================================================================
#define AXI_MST_BASE 0x3800
#define AXI_MST_STATUS (AXI_MST_BASE + 0x000)
#define AXI_MST_WRITE_PTR (AXI_MST_BASE + 0x008)
#define AXI_MST_ENTRY_COUNT (AXI_MST_BASE + 0x010)
#define AXI_MST_AW_COUNT (AXI_MST_BASE + 0x018)
#define AXI_MST_AR_COUNT (AXI_MST_BASE + 0x020)
#define AXI_MST_TIMESTAMP (AXI_MST_BASE + 0x028)
#define AXI_MST_TRACE (AXI_MST_BASE + 0x040)
#define AXI_MST_DEPTH 64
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
  printf("-----+-----+-----------+--------+------+-----+--------------------------------"
         "------------\n");

  uint32_t first_time_ns = 0;
  for (int i = 0; i < to_dump && i < PCIE_DEPTH; i++) {
    uint64_t base = PCIE_TRACE + i * PCIE_ENTRY_SIZE;
    uint64_t qw0 = bar.read64(base);      // hdr[63:0]  - DW2, DW1
    uint64_t qw1 = bar.read64(base + 8);  // hdr[127:64] - DW0, DW3
    uint64_t qw2 = bar.read64(base + 16); // data[63:0]
    uint64_t qw3 = bar.read64(base + 24); // data[127:64]
    uint64_t qw6 = bar.read64(base + 48); // timestamp + dir

    int dir = qw6 & 1;
    uint32_t cycles = (qw6 >> 1) & 0xFFFFFFFF;
    uint32_t time_ns = cycles * CLOCK_PERIOD_NS;

    if (i == 0) first_time_ns = time_ns;
    uint32_t delta_ns = time_ns - first_time_ns;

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
      length = 1024; // Length 0 means 1024 DW
    bool has_data = (fmt >= 2); // fmt[1] = data present

    char details[256] = "";

    if (type == 0x00 && (fmt == 0 || fmt == 1)) {
      // MRd - Memory Read
      uint16_t req_id = (dw3_or_1 >> 16) & 0xFFFF;
      uint8_t tag = (dw3_or_1 >> 8) & 0xFF;
      uint64_t addr = (fmt & 1) ? ((uint64_t)dw2 << 32) | dw1 : dw1;
      snprintf(details, sizeof(details), "addr=0x%08lx tag=0x%02x req=%04x",
               addr, tag, req_id);
    } else if (type == 0x00 && (fmt == 2 || fmt == 3)) {
      // MWr - Memory Write
      uint16_t req_id = (dw3_or_1 >> 16) & 0xFFFF;
      uint8_t tag = (dw3_or_1 >> 8) & 0xFF;
      uint64_t addr = (fmt & 1) ? ((uint64_t)dw2 << 32) | dw1 : dw1;
      snprintf(details, sizeof(details), "addr=0x%08lx tag=0x%02x req=%04x",
               addr, tag, req_id);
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

    printf("%4d | %s  | %9u | %+6d | %-4s | %3d | %s\n", i, dir ? "TX" : "RX", time_ns,
           delta_ns, tlp_type_name(fmt, type), length, details);

    // Show data payload for packets with data (MWr, CplD)
    if (has_data && (qw2 != 0 || qw3 != 0)) {
      printf("     |     |           |        |      |     | data: %016lx", qw2);
      if (length > 2)
        printf(" %016lx", qw3);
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
  printf("  #  | Ch  | Phase | Time (ns) |  Delta |   Address  | Data               | "
         "Resp\n");
  printf("-----+-----+-------+-----------+--------+------------+--------------------+---"
         "---\n");

  uint32_t trace_base = base + 0x040;
  uint32_t first_time_ns = 0;

  for (int i = 0; i < to_dump && i < depth; i++) {
    uint64_t addr_base = trace_base + i * entry_size;
    uint64_t qw0 = bar.read64(addr_base);      // addr
    uint64_t qw1 = bar.read64(addr_base + 8);  // data
    uint64_t qw2 = bar.read64(addr_base + 16); // timestamp (cycles)
    uint64_t qw3 = bar.read64(addr_base + 24); // meta

    uint32_t addr = qw0 & 0xFFFFFFFF;
    uint32_t cycles = qw2 & 0xFFFFFFFF;
    uint32_t time_ns = cycles * CLOCK_PERIOD_NS;

    if (i == 0) first_time_ns = time_ns;
    uint32_t delta_ns = time_ns - first_time_ns;

    int ch = (qw3 >> 9) & 1;     // channel: 0=write, 1=read
    int phase = (qw3 >> 10) & 3; // phase: 0=addr, 1=data, 2=resp
    int resp = qw3 & 3;          // AXI response code (for phase=2)

    const char *phase_str;
    const char *ch_str = ch ? "AR/R" : "AW/W";
    switch (phase) {
    case 0:
      phase_str = ch ? " AR " : " AW ";
      break;
    case 1:
      phase_str = ch ? " R  " : " W  ";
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
      snprintf(resp_str, sizeof(resp_str), "%s", axi_resp_name(resp));
    }

    printf("%4d | %s | %s | %9u | %+6d | 0x%08x | 0x%016lx | %s\n", i, ch_str,
           phase_str, time_ns, delta_ns, addr, qw1, resp_str);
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

  const int NUM_SAMPLES = 10;

  // Measure BAR read latency (MRd -> CplD)
  printf("1. BAR Read Latency (Host -> FPGA -> Host):\n");
  printf("   Measures MRd to CplD turnaround in FPGA\n\n");

  uint32_t read_latencies[NUM_SAMPLES];
  for (int i = 0; i < NUM_SAMPLES; i++) {
    clear_all_quiet(bar);
    start_all_quiet(bar);
    bar.read64(0x1000);  // Read from RAM
    stop_all_quiet(bar);

    // Find MRd and CplD in trace
    uint32_t mrd_time = 0, cpld_time = 0;
    uint64_t entry_count = bar.read64(PCIE_ENTRY_COUNT);
    for (int j = 0; j < (int)entry_count && j < PCIE_DEPTH; j++) {
      uint64_t base = PCIE_TRACE + j * PCIE_ENTRY_SIZE;
      uint64_t qw1 = bar.read64(base + 8);
      uint64_t qw6 = bar.read64(base + 48);

      uint32_t dw0 = (qw1 >> 32) & 0xFFFFFFFF;
      int fmt = (dw0 >> 29) & 7;
      int type = (dw0 >> 24) & 0x1F;
      int dir = qw6 & 1;
      uint32_t cycles = (qw6 >> 1) & 0xFFFFFFFF;
      uint32_t time_ns = cycles * CLOCK_PERIOD_NS;

      if (type == 0x00 && (fmt == 0 || fmt == 1) && dir == 0) {
        mrd_time = time_ns;  // MRd (RX)
      } else if (type == 0x0A && dir == 1) {
        cpld_time = time_ns;  // CplD (TX)
      }
    }
    read_latencies[i] = (cpld_time > mrd_time) ? (cpld_time - mrd_time) : 0;
  }

  uint32_t min_rd = read_latencies[0], max_rd = read_latencies[0], sum_rd = 0;
  for (int i = 0; i < NUM_SAMPLES; i++) {
    if (read_latencies[i] < min_rd) min_rd = read_latencies[i];
    if (read_latencies[i] > max_rd) max_rd = read_latencies[i];
    sum_rd += read_latencies[i];
  }
  printf("   Samples: ");
  for (int i = 0; i < NUM_SAMPLES; i++) printf("%uns ", read_latencies[i]);
  printf("\n");
  printf("   Min: %uns, Max: %uns, Avg: %uns\n\n", min_rd, max_rd, sum_rd / NUM_SAMPLES);

  // Measure BAR write latency (MWr -> AXI B response)
  printf("2. BAR Write Latency (MWr -> AXI completion):\n");
  printf("   Measures PCIe MWr to AXI B channel response\n\n");

  uint32_t write_latencies[NUM_SAMPLES];
  for (int i = 0; i < NUM_SAMPLES; i++) {
    clear_all_quiet(bar);
    start_all_quiet(bar);
    bar.write64(0x1000, 0xDEADBEEF);
    stop_all_quiet(bar);

    // Find MWr in PCIe trace
    uint32_t mwr_time = 0;
    uint64_t entry_count = bar.read64(PCIE_ENTRY_COUNT);
    for (int j = 0; j < (int)entry_count && j < PCIE_DEPTH; j++) {
      uint64_t base = PCIE_TRACE + j * PCIE_ENTRY_SIZE;
      uint64_t qw0 = bar.read64(base);
      uint64_t qw1 = bar.read64(base + 8);
      uint64_t qw6 = bar.read64(base + 48);

      uint32_t dw0 = (qw1 >> 32) & 0xFFFFFFFF;
      uint32_t dw1 = qw0 & 0xFFFFFFFF;
      int fmt = (dw0 >> 29) & 7;
      int type = (dw0 >> 24) & 0x1F;
      uint32_t cycles = (qw6 >> 1) & 0xFFFFFFFF;
      uint32_t time_ns = cycles * CLOCK_PERIOD_NS;

      // MWr to RAM address (0x1000) - check address ends in 0x1000
      if (type == 0x00 && (fmt == 2 || fmt == 3) && (dw1 & 0xFFFF) == 0x1000) {
        mwr_time = time_ns;
        break;
      }
    }

    // Find W phase to 0x1000 in AXI trace, then B response
    uint32_t w_time = 0, b_time = 0;
    uint64_t axi_count = bar.read64(AXI_SLV_BASE + 0x010);
    for (int j = 0; j < (int)axi_count && j < AXI_SLV_DEPTH; j++) {
      uint64_t base = AXI_SLV_BASE + 0x040 + j * AXI_SLV_ENTRY_SIZE;
      uint64_t qw0 = bar.read64(base);       // address
      uint64_t qw2 = bar.read64(base + 16);
      uint64_t qw3 = bar.read64(base + 24);

      int phase = (qw3 >> 10) & 3;
      int ch = (qw3 >> 9) & 1;
      uint32_t addr = qw0 & 0xFFFF;
      uint32_t cycles = qw2 & 0xFFFFFFFF;
      uint32_t time_ns = cycles * CLOCK_PERIOD_NS;

      // W phase to 0x1000
      if (ch == 0 && phase == 1 && (addr & 0xFFFF) == 0x1000) {
        w_time = time_ns;
      }
      // B channel after W
      if (ch == 0 && phase == 2 && w_time > 0 && time_ns > w_time) {
        b_time = time_ns;
        break;
      }
    }
    write_latencies[i] = (b_time > w_time) ? (b_time - w_time) : 0;
  }

  uint32_t min_wr = write_latencies[0], max_wr = write_latencies[0], sum_wr = 0;
  for (int i = 0; i < NUM_SAMPLES; i++) {
    if (write_latencies[i] < min_wr) min_wr = write_latencies[i];
    if (write_latencies[i] > max_wr) max_wr = write_latencies[i];
    sum_wr += write_latencies[i];
  }
  printf("   Samples: ");
  for (int i = 0; i < NUM_SAMPLES; i++) printf("%uns ", write_latencies[i]);
  printf("\n");
  printf("   Min: %uns, Max: %uns, Avg: %uns\n\n", min_wr, max_wr, sum_wr / NUM_SAMPLES);

  // Measure AXI read latency (AR -> R)
  printf("3. AXI Read Latency (AR -> R data):\n");
  printf("   Internal AXI bus latency for RAM read\n\n");

  uint32_t axi_rd_latencies[NUM_SAMPLES];
  for (int i = 0; i < NUM_SAMPLES; i++) {
    clear_all_quiet(bar);
    start_all_quiet(bar);
    bar.read64(0x1000);
    stop_all_quiet(bar);

    uint32_t ar_time = 0, r_time = 0;
    uint64_t axi_count = bar.read64(AXI_SLV_BASE + 0x010);
    for (int j = 0; j < (int)axi_count && j < AXI_SLV_DEPTH; j++) {
      uint64_t base = AXI_SLV_BASE + 0x040 + j * AXI_SLV_ENTRY_SIZE;
      uint64_t qw0 = bar.read64(base);       // address
      uint64_t qw2 = bar.read64(base + 16);
      uint64_t qw3 = bar.read64(base + 24);

      int phase = (qw3 >> 10) & 3;
      int ch = (qw3 >> 9) & 1;
      uint32_t addr = qw0 & 0xFFFF;
      uint32_t cycles = qw2 & 0xFFFFFFFF;
      uint32_t time_ns = cycles * CLOCK_PERIOD_NS;

      // AR to 0x1000
      if (ch == 1 && phase == 0 && (addr & 0xFFFF) == 0x1000) ar_time = time_ns;
      // R data after AR
      if (ch == 1 && phase == 2 && ar_time > 0) r_time = time_ns;
      if (ch == 1 && phase == 2) r_time = time_ns;   // R data
    }
    axi_rd_latencies[i] = (r_time > ar_time) ? (r_time - ar_time) : 0;
  }

  uint32_t min_axi = axi_rd_latencies[0], max_axi = axi_rd_latencies[0], sum_axi = 0;
  for (int i = 0; i < NUM_SAMPLES; i++) {
    if (axi_rd_latencies[i] < min_axi) min_axi = axi_rd_latencies[i];
    if (axi_rd_latencies[i] > max_axi) max_axi = axi_rd_latencies[i];
    sum_axi += axi_rd_latencies[i];
  }
  printf("   Samples: ");
  for (int i = 0; i < NUM_SAMPLES; i++) printf("%uns ", axi_rd_latencies[i]);
  printf("\n");
  printf("   Min: %uns, Max: %uns, Avg: %uns\n\n", min_axi, max_axi, sum_axi / NUM_SAMPLES);

  // Summary
  printf("=== Summary ===\n");
  printf("  BAR Read (MRd->CplD):  %u ns avg (%u cycles)\n", sum_rd / NUM_SAMPLES, (sum_rd / NUM_SAMPLES) / CLOCK_PERIOD_NS);
  printf("  BAR Write (MWr->B):    %u ns avg (%u cycles)\n", sum_wr / NUM_SAMPLES, (sum_wr / NUM_SAMPLES) / CLOCK_PERIOD_NS);
  printf("  AXI Read (AR->R):      %u ns avg (%u cycles)\n", sum_axi / NUM_SAMPLES, (sum_axi / NUM_SAMPLES) / CLOCK_PERIOD_NS);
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
  axi_dump_trace(bar, AXI_SLV_BASE, AXI_SLV_DEPTH, AXI_SLV_ENTRY_SIZE, "AXI Slave", 20);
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
  } else {
    printf("Unknown command: %s\n", cmd);
    usage(argv[0]);
    return 1;
  }

  return 0;
}
