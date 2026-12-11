# Host Tools

## Overview

All tools support both hardware and simulation modes:
- **Hardware mode**: `sudo ./tool <pcie_device>` (e.g., `0000:b1:00.0`)
- **Simulation mode**: `./tool sim` (connects to sim_server on localhost:5555)

## Directory Structure

```
host/
├── build.sh          # Build script
├── lib/              # Shared library code
│   ├── pcie-util.cpp # VFIO/simulation BAR access
│   ├── pcie-util.h   # BAR interface classes
│   └── sim_protocol.h# Simulation protocol definitions
└── tools/            # Tool source files
    ├── dump_debug.cpp# Debug and trace tool
    ├── bw_test.cpp   # Bandwidth measurement
    ├── dma_test.cpp  # DMA validation
    ├── main.cpp      # Basic test (test_bridge)
    └── sniff_debug.cpp# Legacy sniffer debug
```

## Building

```bash
cd host
./build.sh
```

Produces: `test_bridge`, `dump_debug`, `bw_test`, `dma_test`

---

## dump_debug - Debug and Trace Tool

The primary debugging tool with sniffer control and latency measurement.

### Commands

| Command   | Description                                    |
|-----------|------------------------------------------------|
| `status`  | Show status of all 3 sniffers (default)        |
| `start`   | Start all sniffers                             |
| `stop`    | Stop all sniffers                              |
| `clear`   | Clear all sniffers and reset timestamp         |
| `pcie N`  | Dump N PCIe trace entries                      |
| `axi N`   | Dump N AXI slave trace entries                 |
| `dma N`   | Dump N AXI master (DMA) trace entries          |
| `trace N` | Merged trace from all sniffers, sorted by time |
| `last`    | Show last RX/TX TLP headers                    |
| `test`    | Self-test with trace capture                   |
| `test_rw` | Trace a BAR write + read cycle                 |
| `latency` | Measure read/write latencies                   |

### Examples

```bash
# Self-test (validates RAM, sniffer, capture)
sudo ./dump_debug 0000:b1:00.0 test

# Measure latencies
sudo ./dump_debug 0000:b1:00.0 latency

# Trace a read/write cycle
sudo ./dump_debug 0000:b1:00.0 test_rw

# Show merged trace (all 3 sniffers)
sudo ./dump_debug 0000:b1:00.0 trace 20

# Simulation mode
./dump_debug sim test
```

### Trace Output Format

**PCIe Trace:**
```
  #  | Dir | Time (ns) |  Delta | Type | Len | Details
-----+-----+-----------+--------+------+-----+----------------------------------
   0 | RX  |      1328 |     +0 | MRd  |   2 | addr=0x39ffff801000 tag=0x00
   1 | TX  |      1338 |    +10 | CplD |   2 | tag=0x00 bc=8 la=0x00
     |     |           |        |      |     | data: 00000000cafebabe
```

**AXI Trace:**
```
  #  | Ch  | Phase | Time (ns) |  Delta |   Address  | Data               | Resp
-----+-----+-------+-----------+--------+------------+--------------------+------
   0 | AR/R |  AR  |      1330 |     +0 | 0xff801000 | 0x0000000000000000 | -
   1 | AR/R | Rdat |      1334 |     +4 | 0x00000000 | 0x00000000cafebabe | OKAY
```

### Latency Command Output

```
=== Latency Measurement ===

1. BAR Read Latency (Host -> FPGA -> Host):
   Samples: 10ns 10ns 10ns 10ns 10ns 10ns 10ns 10ns 10ns 10ns
   Min: 10ns, Max: 10ns, Avg: 10ns

2. BAR Write Latency (MWr -> AXI completion):
   Samples: 4ns 4ns 4ns 4ns 4ns 4ns 4ns 4ns 4ns 4ns
   Min: 4ns, Max: 4ns, Avg: 4ns

3. AXI Read Latency (AR -> R data):
   Samples: 4ns 4ns 4ns 4ns 4ns 4ns 4ns 4ns 4ns 4ns
   Min: 4ns, Max: 4ns, Avg: 4ns

=== Summary ===
  BAR Read (MRd->CplD):  10 ns avg (5 cycles)
  BAR Write (MWr->B):    4 ns avg (2 cycles)
  AXI Read (AR->R):      4 ns avg (2 cycles)
```

---

## bw_test - Bandwidth Measurement

Measures sustained bandwidth for sequential and random access patterns.

### Usage

```bash
sudo ./bw_test <device> <test>
```

### Tests

| Test     | Description                        |
|----------|------------------------------------|
| `seq`    | Sequential read/write bandwidth    |
| `random` | Random access bandwidth            |
| `all`    | Run all bandwidth tests            |

### Example

```bash
sudo ./bw_test 0000:b1:00.0 all
```

---

## dma_test - DMA Validation

Tests DMA transfers between host memory and FPGA local RAM.

### Usage

```bash
sudo ./dma_test <device> <direction> <size>
```

### Parameters

| Parameter   | Values           | Description                    |
|-------------|------------------|--------------------------------|
| `direction` | `h2c`, `c2h`     | Host-to-card or card-to-host   |
| `size`      | bytes            | Transfer size                  |

### Examples

```bash
# Host to card, 64 bytes
sudo ./dma_test 0000:b1:00.0 h2c 64

# Card to host, 256 bytes
sudo ./dma_test 0000:b1:00.0 c2h 256

# Simulation mode
./dma_test sim h2c 64
```

---

## test_bridge - Basic Validation

Simple test that validates basic functionality.

### Tests Performed

1. RAM write/read
2. Multi-address RAM access
3. DMA C2H (card-to-host)
4. DMA H2C (host-to-card)
5. Multi-DW BAR read
6. Multi-CplD read (large transfers)

### Usage

```bash
sudo ./test_bridge 0000:b1:00.0
```

---

## Library: pcie-util

### Classes

**PCIe::BAR** - Abstract BAR interface
```cpp
class BAR {
  virtual void write64(uint32_t offset, uint64_t value) = 0;
  virtual uint64_t read64(uint32_t offset) = 0;
};
```

**PCIe::HwBAR** - Hardware BAR via VFIO
- Uses VFIO to map BAR0 into userspace
- Requires root or VFIO group membership

**PCIe::SimBAR** - Simulation BAR via socket
- Connects to sim_server on localhost:5555
- Translates read/write to socket protocol
- Supports DMA mapping/unmapping

### VFIO Setup

Before running hardware tests:

```bash
# Unbind from kernel driver
echo 0000:b1:00.0 | sudo tee /sys/bus/pci/devices/0000:b1:00.0/driver/unbind

# Bind to VFIO
sudo modprobe vfio-pci
echo vfio-pci | sudo tee /sys/bus/pci/devices/0000:b1:00.0/driver_override
echo 0000:b1:00.0 | sudo tee /sys/bus/pci/drivers/vfio-pci/bind
```
