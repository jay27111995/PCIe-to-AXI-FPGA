// sim_server.cpp - Co-simulation server for PCIe-AXI bridge
//
// This runs the Verilator model and accepts socket connections from host tools.
// Host tools send read/write commands, this converts them to PCIe TLPs,
// runs simulation, and returns results.
//
// Build: (see run_sim_server.sh)
// Usage: ./sim_server [-v] [-s socket_path]
//   -v: verbose mode (print all transactions)
//   -s: socket path (default: /tmp/pcie_sim.sock)

#include "../host/sim_protocol.h"
#include "Vtop.h"
#include <verilated.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

Vtop *dut;
uint64_t cycle = 0;
bool verbose = false;

// Host memory for DMA (simulated)
std::map<uint64_t, uint64_t> host_mem;

// Pending completion tracking
struct PendingCpl {
  uint8_t tag;
  bool valid;
  uint64_t data;
  bool done;
};
std::vector<PendingCpl> pending_cpls;
uint8_t next_tag =
    0x80; // Start tags at 0x80 to distinguish from integration tests

//=============================================================================
// Simulation helpers
//=============================================================================

void tick() {
  // Handle DMA TLP requests (from FPGA to host memory)
  if (dut->tx_st_hvalid && dut->tx_st_sop) {
    uint32_t dw0 = dut->tx_st_hdr[3];
    uint8_t fmt = (dw0 >> 29) & 0x7;
    uint8_t type = (dw0 >> 24) & 0x1F;

    if (fmt == 0b001 && type == 0b00000) { // MRd64 (DMA read from host)
      uint8_t tag = (dut->tx_st_hdr[2] >> 8) & 0xFF;
      uint64_t addr =
          ((uint64_t)dut->tx_st_hdr[1] << 32) | (dut->tx_st_hdr[0] & ~3ULL);
      uint64_t data = host_mem.count(addr) ? host_mem[addr] : 0;
      // Queue completion
      pending_cpls.push_back({tag, true, data, false});
      if (verbose)
        printf("  [SIM] DMA MRd64: addr=0x%lx -> data=0x%lx\n", addr, data);
    } else if (fmt == 0b011 && type == 0b00000) { // MWr64 (DMA write to host)
      uint64_t addr =
          ((uint64_t)dut->tx_st_hdr[1] << 32) | (dut->tx_st_hdr[0] & ~3ULL);
      uint64_t data = ((uint64_t)dut->tx_st_data[1] << 32) | dut->tx_st_data[0];
      host_mem[addr] = data;
      if (verbose)
        printf("  [SIM] DMA MWr64: addr=0x%lx <- data=0x%lx\n", addr, data);
    } else if (fmt == 0b010 &&
               type == 0b01010) { // CplD (completion for our reads)
      uint8_t tag = (dut->tx_st_hdr[1] >> 8) & 0xFF;
      uint64_t data = ((uint64_t)dut->tx_st_data[1] << 32) | dut->tx_st_data[0];
      // Find and complete the pending request
      for (auto &cpl : pending_cpls) {
        if (cpl.valid && cpl.tag == tag && !cpl.done) {
          cpl.data = data;
          cpl.done = true;
          if (verbose)
            printf("  [SIM] CplD: tag=0x%02x data=0x%016lx\n", tag, data);
          break;
        }
      }
    }
  }

  // Send DMA completions to FPGA (for DMA reads from host)
  static std::vector<PendingCpl> dma_cpls;
  for (auto it = pending_cpls.begin(); it != pending_cpls.end();) {
    if (it->valid && !it->done && it->tag < 0x80) { // DMA completion (low tags)
      dma_cpls.push_back(*it);
      it->done = true;
    }
    ++it;
  }

  if (!dma_cpls.empty() && dut->rx_st_ready) {
    auto &cpl = dma_cpls[0];
    dut->rx_st_hdr[3] = (0b010 << 29) | (0b01010 << 24) | 2; // CplD, 2 DW
    dut->rx_st_hdr[2] = (0x0100 << 16) | 8; // Completer ID, byte count
    dut->rx_st_hdr[1] = (0x0100 << 16) | (cpl.tag << 8); // Requester ID, tag
    dut->rx_st_hdr[0] = 0;
    dut->rx_st_data[0] = cpl.data & 0xFFFFFFFF;
    dut->rx_st_data[1] = (cpl.data >> 32) & 0xFFFFFFFF;
    dut->rx_st_sop = 1;
    dut->rx_st_eop = 1;
    dut->rx_st_hvalid = 1;
    dut->rx_st_dvalid = 1;
    dma_cpls.erase(dma_cpls.begin());
  } else if (dut->rx_st_ready && !dut->rx_st_hvalid) {
    // Clear signals when idle
    dut->rx_st_sop = 0;
    dut->rx_st_eop = 0;
    dut->rx_st_hvalid = 0;
    dut->rx_st_dvalid = 0;
  }

  dut->clk = 0;
  dut->eval();
  dut->clk = 1;
  dut->eval();
  cycle++;
}

void reset() {
  dut->rst_n = 0;
  dut->rx_st_hvalid = 0;
  dut->rx_st_dvalid = 0;
  dut->rx_st_sop = 0;
  dut->rx_st_eop = 0;
  dut->rx_st_bar = 0;
  for (int i = 0; i < 4; i++)
    dut->rx_st_hdr[i] = 0;
  for (int i = 0; i < 8; i++)
    dut->rx_st_data[i] = 0;

  dut->tx_st_ready = 1;
  dut->tx_hcrdt_init = 0;
  dut->tx_hcrdt_update = 0;
  dut->tx_hcrdt_update_cnt = 0;
  dut->tx_dcrdt_init = 0;
  dut->tx_dcrdt_update = 0;
  dut->tx_dcrdt_update_cnt = 0;

  dut->link_up = 1;
  dut->ltssm_state = 0x11; // L0

  for (int i = 0; i < 10; i++)
    tick();
  dut->rst_n = 1;

  // Wait for credit init
  for (int i = 0; i < 50; i++)
    tick();

  // Provide TX credits
  dut->tx_hcrdt_update = 0x7;
  dut->tx_hcrdt_update_cnt = 63;
  tick();
  dut->tx_hcrdt_update = 0;
  dut->tx_dcrdt_update = 0x7;
  dut->tx_dcrdt_update_cnt = 4095;
  tick();
  dut->tx_dcrdt_update = 0;

  for (int i = 0; i < 10; i++)
    tick();

  pending_cpls.clear();
  host_mem.clear();
  next_tag = 0x80;

  if (verbose)
    printf("[SIM] Reset complete, cycle=%lu\n", cycle);
}

//=============================================================================
// TLP generation for BAR access
//=============================================================================

void send_mwr(uint32_t addr, uint64_t data) {
  while (!dut->rx_st_ready)
    tick();

  dut->rx_st_hdr[3] = (0b011 << 29) | (0b00000 << 24) | 2; // MWr32, 2 DW
  dut->rx_st_hdr[2] = (0x0100 << 16) | 0xFF;               // Requester ID, BE
  dut->rx_st_hdr[1] = 0;
  dut->rx_st_hdr[0] = addr & ~3;

  if (addr & 4) {
    dut->rx_st_data[0] = 0;
    dut->rx_st_data[1] = data & 0xFFFFFFFF;
  } else {
    dut->rx_st_data[0] = data & 0xFFFFFFFF;
    dut->rx_st_data[1] = (data >> 32) & 0xFFFFFFFF;
  }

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

  if (verbose)
    printf("[SIM] MWr: addr=0x%04x data=0x%016lx\n", addr, data);
}

bool send_mrd(uint32_t addr, uint8_t tag, uint64_t *result,
              int timeout = 1000) {
  while (!dut->rx_st_ready)
    tick();

  // Add to pending list
  pending_cpls.push_back({tag, true, 0, false});

  dut->rx_st_hdr[3] = (0b001 << 29) | (0b00000 << 24) | 2; // MRd64, 2 DW
  dut->rx_st_hdr[2] = (0x0100 << 16) | (tag << 8) | 0xFF;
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

  if (verbose)
    printf("[SIM] MRd: addr=0x%04x tag=0x%02x\n", addr, tag);

  // Wait for completion
  for (int i = 0; i < timeout; i++) {
    tick();
    for (auto &cpl : pending_cpls) {
      if (cpl.valid && cpl.tag == tag && cpl.done) {
        *result = cpl.data;
        cpl.valid = false; // Mark as consumed
        if (verbose)
          printf("[SIM] MRd complete: data=0x%016lx\n", *result);
        return true;
      }
    }
  }

  printf("[SIM] ERROR: MRd timeout for tag 0x%02x\n", tag);
  return false;
}

//=============================================================================
// Socket server
//=============================================================================

int server_fd = -1;
volatile bool running = true;

void signal_handler(int sig) {
  printf("\n[SIM] Caught signal %d, shutting down...\n", sig);
  running = false;
}

int handle_request(const SimRequest &req, SimResponse &resp) {
  resp.status = SIM_OK;
  resp.data = 0;

  switch (req.cmd) {
  case SIM_CMD_READ64: {
    uint8_t tag = next_tag++;
    if (next_tag < 0x80)
      next_tag = 0x80;

    uint64_t data;
    if (send_mrd(req.offset, tag, &data)) {
      resp.data = data;
    } else {
      resp.status = SIM_ERR_TIMEOUT;
    }
    break;
  }

  case SIM_CMD_WRITE64:
    send_mwr(req.offset, req.data);
    // Run a few cycles for write to complete
    for (int i = 0; i < 10; i++)
      tick();
    break;

  case SIM_CMD_READ32: {
    uint8_t tag = next_tag++;
    if (next_tag < 0x80)
      next_tag = 0x80;

    uint64_t data;
    if (send_mrd(req.offset & ~7, tag, &data)) {
      // Extract 32-bit portion based on offset
      if (req.offset & 4) {
        resp.data = (data >> 32) & 0xFFFFFFFF;
      } else {
        resp.data = data & 0xFFFFFFFF;
      }
    } else {
      resp.status = SIM_ERR_TIMEOUT;
    }
    break;
  }

  case SIM_CMD_WRITE32: {
    // Read-modify-write for 32-bit access
    // For simplicity, just write the full 64 bits (upper will be 0)
    uint32_t addr64 = req.offset & ~7;
    uint64_t data64;

    if (req.offset & 4) {
      data64 = (req.data & 0xFFFFFFFF) << 32;
    } else {
      data64 = req.data & 0xFFFFFFFF;
    }
    send_mwr(addr64, data64);
    for (int i = 0; i < 10; i++)
      tick();
    break;
  }

  case SIM_CMD_RESET:
    reset();
    break;

  case SIM_CMD_STATUS:
    resp.data = cycle; // Return current cycle count
    break;

  case SIM_CMD_EXIT:
    running = false;
    break;

  default:
    resp.status = SIM_ERR_BADCMD;
    break;
  }

  return 0;
}

int main(int argc, char **argv) {
  const char *socket_path = SIM_SOCKET_PATH;

  // Parse arguments
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-v") == 0) {
      verbose = true;
    } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
      socket_path = argv[++i];
    } else if (strcmp(argv[i], "-h") == 0) {
      printf("Usage: %s [-v] [-s socket_path]\n", argv[0]);
      printf("  -v: verbose mode\n");
      printf("  -s: socket path (default: %s)\n", SIM_SOCKET_PATH);
      return 0;
    }
  }

  // Initialize Verilator
  Verilated::commandArgs(argc, argv);
  dut = new Vtop;

  printf("[SIM] PCIe-AXI Bridge Co-Simulation Server\n");
  printf("[SIM] Socket: %s\n", socket_path);
  printf("[SIM] Verbose: %s\n", verbose ? "yes" : "no");

  // Setup signal handler
  signal(SIGINT, signal_handler);
  signal(SIGTERM, signal_handler);

  // Create socket
  server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (server_fd < 0) {
    perror("socket");
    return 1;
  }

  // Remove old socket file
  unlink(socket_path);

  // Bind
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);

  if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    perror("bind");
    close(server_fd);
    return 1;
  }

  // Listen
  if (listen(server_fd, 1) < 0) {
    perror("listen");
    close(server_fd);
    return 1;
  }

  // Reset simulation
  reset();

  printf("[SIM] Ready, waiting for connections...\n");

  while (running) {
    // Accept connection
    int client_fd = accept(server_fd, NULL, NULL);
    if (client_fd < 0) {
      if (running)
        perror("accept");
      continue;
    }

    printf("[SIM] Client connected\n");

    // Handle requests
    while (running) {
      SimRequest req;
      ssize_t n = read(client_fd, &req, sizeof(req));
      if (n <= 0) {
        if (n < 0)
          perror("read");
        break; // Client disconnected
      }
      if (n != sizeof(req)) {
        printf("[SIM] WARNING: Partial read (%zd bytes)\n", n);
        continue;
      }

      SimResponse resp;
      handle_request(req, resp);

      n = write(client_fd, &resp, sizeof(resp));
      if (n != sizeof(resp)) {
        if (n < 0)
          perror("write");
        break;
      }
    }

    printf("[SIM] Client disconnected\n");
    close(client_fd);
  }

  // Cleanup
  close(server_fd);
  unlink(socket_path);
  delete dut;

  printf("[SIM] Shutdown complete, ran %lu cycles\n", cycle);
  return 0;
}
