// sim_protocol.h - Shared protocol definitions for co-simulation
// Used by both host tools (sim_device.cpp) and Verilator testbench
// (sim_server.cpp)

#ifndef SIM_PROTOCOL_H
#define SIM_PROTOCOL_H

#include <cstdint>

// Default socket path
#define SIM_SOCKET_PATH "/tmp/pcie_sim.sock"

// Command types
enum SimCmd : uint32_t {
  SIM_CMD_READ64 = 1,    // Read 64 bits from BAR offset
  SIM_CMD_WRITE64 = 2,   // Write 64 bits to BAR offset
  SIM_CMD_READ32 = 3,    // Read 32 bits from BAR offset
  SIM_CMD_WRITE32 = 4,   // Write 32 bits to BAR offset
  SIM_CMD_RESET = 5,     // Reset the simulation
  SIM_CMD_STATUS = 6,    // Get simulation status
  SIM_CMD_EXIT = 7,      // Shutdown simulation server
  SIM_CMD_DMA_MAP = 8,   // Map DMA memory region (iova, size, returns shmem id)
  SIM_CMD_DMA_UNMAP = 9, // Unmap DMA memory region
  SIM_CMD_DMA_READ = 10, // Read from simulated host memory (for verification)
  SIM_CMD_DMA_WRITE = 11, // Write to simulated host memory (for setup)
  SIM_CMD_IRQ_WAIT = 12,  // Wait for an MSI/MSI-X message (MWr to 0xFEExxxxx)
                          //   req.offset = timeout in cycles (0 = 1 ms)
                          //   resp.data = cycle the message reached the host
                          //   resp.reserved = message data
  SIM_CMD_MEM_WAIT = 13,  // Wait until host memory QW at iova != req.data
                          //   (e.g. a DMA completion record)
                          //   req.reserved[1] = timeout in cycles (0 = 1 ms)
                          //   resp.data = cycle the new value landed
};

// Status codes
enum SimStatus : uint32_t {
  SIM_OK = 0,           // Success
  SIM_ERR_TIMEOUT = 1,  // TLP completion timeout
  SIM_ERR_BADCMD = 2,   // Unknown command
  SIM_ERR_NOLINK = 3,   // Link not up
  SIM_ERR_INTERNAL = 4, // Internal error
};

// Request packet (host -> sim)
struct SimRequest {
  uint32_t cmd;         // SimCmd
  uint32_t offset;      // BAR offset
  uint64_t data;        // Write data (for write commands)
  uint32_t reserved[2]; // Padding to 24 bytes
};

// Response packet (sim -> host)
struct SimResponse {
  uint32_t status;   // SimStatus
  uint32_t reserved; // Padding
  uint64_t data;     // Read data (for read commands)
};

// Compile-time size checks
static_assert(sizeof(SimRequest) == 24, "SimRequest size mismatch");
static_assert(sizeof(SimResponse) == 16, "SimResponse size mismatch");

#endif // SIM_PROTOCOL_H
