# Host Tools

## Overview

All tools support both hardware and simulation modes:
- **Hardware**: `sudo ./tool <pcie_device>` (e.g., `0000:b1:00.0`)
- **Simulation**: `./tool sim` (connects to sim_server)

## Building

```bash
cd host
./build.sh
```

Produces: `dump_debug`, `dma_test`, `bw_test`, `test_bridge`

## dump_debug - Debug and Trace Tool

The primary debugging tool with sniffer control and trace display.

### Commands

| Command   | Description                              |
|-----------|------------------------------------------|
| `status`  | Show status of all sniffers (default)    |
| `start`   | Start all sniffers                       |
| `stop`    | Stop all sniffers                        |
| `clear`   | Clear all sniffers                       |
| `pcie N`  | Dump N PCIe trace entries                |
| `axi N`   | Dump N AXI slave trace entries           |
| `dma N`   | Dump N AXI master (DMA) trace entries    |
| `last`    | Show last RX/TX TLP headers              |
| `test`    | Self-test with trace capture             |
| `latency` | Measure read/write latencies             |
| `msix`    | Show MSI-X table and PBA (read-only)     |

### Examples

```bash
# Self-test
sudo ./dump_debug 0000:b1:00.0 test

# Capture DMA trace
sudo ./dump_debug 0000:b1:00.0 start
sudo ./dma_test 0000:b1:00.0 c2h 64
sudo ./dump_debug 0000:b1:00.0 dma 10

# Simulation mode
./dump_debug sim test
```

### Trace Output

**PCIe Trace:**
```
  #  | Dir | Time (ns) |  Delta | Type | Len | Details
-----+-----+-----------+--------+------+-----+----------------------------------
   0 | RX  |      1328 |     +0 | MRd  |   2 | addr=0x00001000 tag=0x00
   1 | TX  |      1338 |    +10 | CplD |   2 | tag=0x00 bc=8
     |     |           |        |      |     | data: 00000000cafebabe
```

**AXI Master Trace (DMA):**
```
  #  | Ch  | Phase | Time (ns) |  Delta |   Address  | Len | Beat | Data               | Last
-----+-----+-------+-----------+--------+------------+-----+------+--------------------+------
   0 | AW/W |  AW  |       368 |     +0 | 0x00000000 |   4 |    0 | 0x0000000000000000 | -
   1 | AW/W |  W   |       370 |     +2 | 0x00000000 |   4 |    0 | 0xddccbbaa00000000 | -
   2 | AW/W |  W   |       372 |     +4 | 0x00000008 |   4 |    1 | 0xddccbbaa00000008 | -
   3 | AW/W |  W   |       374 |     +6 | 0x00000010 |   4 |    2 | 0xddccbbaa00000010 | -
   4 | AW/W |  W   |       376 |     +8 | 0x00000018 |   4 |    3 | 0xddccbbaa00000018 | Y
```

## dma_test - DMA Validation

Tests DMA transfers between host memory and FPGA.

### Usage

```bash
sudo ./dma_test <device> <command> [size] [iterations]
```

| Command               | Description                                       |
|-----------------------|---------------------------------------------------|
| `h2c`, `c2h`, `all`   | Polled transfer (done bit), data verified         |
| `h2c_irq`, `c2h_irq`  | Transfer completed by MSI-X vector 0, timed       |
| `irq`                 | Both directions with MSI-X                        |
| `irq_trace`           | One MSI-X transfer per direction: FPGA time (sniffer) vs. host wall clock (sizes up to 256 B fit the trace) |
| `latency`             | Host memory read latency from the PCIe sniffer    |
| `regs`                | DMA register access only                          |

The `*_irq` commands time from the start write to the MSI-X arriving at the
tool (busy-polled eventfd), report min/avg/max over the iterations, and check
that C2H data is already in host memory when the interrupt arrives, that the
done bit is set, and that no extra message is sent. On hardware vfio-pci
programs the MSI-X table; this needs a v3 bitstream (MSI-X capability).

### Examples

```bash
sudo ./dma_test 0000:b1:00.0 h2c 64    # Host to FPGA
sudo ./dma_test 0000:b1:00.0 c2h 256   # FPGA to host
sudo ./dma_test 0000:b1:00.0 irq 4096 100  # MSI-X completion, 100 runs
./dma_test sim h2c 64                   # Simulation
./dma_test sim irq 256 5                # Simulation, MSI-X
```

## bw_test - Bandwidth Measurement

Measures sustained read/write bandwidth.

```bash
sudo ./bw_test 0000:b1:00.0 all
```

**Note:** Currently has issues with rapid BAR accesses causing hangs (see dev-guide).

## VFIO Setup (Hardware)

Before running hardware tests:

```bash
# Unbind from kernel driver
echo 0000:b1:00.0 | sudo tee /sys/bus/pci/devices/0000:b1:00.0/driver/unbind

# Bind to VFIO
sudo modprobe vfio-pci
echo vfio-pci | sudo tee /sys/bus/pci/devices/0000:b1:00.0/driver_override
echo 0000:b1:00.0 | sudo tee /sys/bus/pci/drivers/vfio-pci/bind
```

## Directory Structure

```
host/
├── build.sh           # Build script
├── lib/
│   ├── pcie-util.cpp  # BAR access (VFIO + simulation)
│   └── sim_protocol.h # Co-sim protocol
└── tools/
    ├── dump_debug.cpp # Debug/trace tool
    ├── dma_test.cpp   # DMA test
    └── bw_test.cpp    # Bandwidth test
```
