# FPGA Build and Test

## Prerequisites

- Intel Quartus Prime Pro 23.4+ (for Agilex 7 support)
- JTAG programmer connected to FPGA board
- PCIe slot connected (for hardware testing)

## Build

```bash
./build_fpga.sh <revision_id>
```

Example:
```bash
./build_fpga.sh 0x0D
```

This:
1. Sets the revision ID in RTL (visible in PCIe config space)
2. Runs Quartus synthesis and fitting
3. Generates SOF file: `pcie-bridge-revid-0x0D-<timestamp>.sof`

## Programming

### 1. Remove PCIe Endpoint

```bash
export PCIE_EP=0000:b1:00.0
export PCIE_RP=0000:b0:02.0

# Remove from Linux
echo 1 | sudo tee /sys/bus/pci/devices/${PCIE_EP}/remove 2>/dev/null || true

# Disable link
sudo setpci -s ${PCIE_RP} CAP_EXP+0x10.B=0x50
```

### 2. Program FPGA

```bash
quartus_pgm -c 1 -m JTAG -o "p;pcie-bridge-revid-0x0D-*.sof"
```

### 3. Re-enable PCIe Link

```bash
# Enable link
sudo setpci -s ${PCIE_RP} CAP_EXP+0x10.B=0x40

# Wait for link training
sleep 2

# Rescan bus
echo 1 | sudo tee /sys/bus/pci/rescan
```

### 4. Verify Enumeration

```bash
lspci -s ${PCIE_EP}
# Should show: b1:00.0 Memory controller: ...

lspci -vvs ${PCIE_EP} | grep -E "LnkSta:|Rev:"
# Check link speed and revision ID
```

### 5. Bind to VFIO

```bash
# Unbind from any existing driver
echo ${PCIE_EP} | sudo tee /sys/bus/pci/devices/${PCIE_EP}/driver/unbind 2>/dev/null || true

# Load VFIO
sudo modprobe vfio-pci

# Bind to VFIO
echo vfio-pci | sudo tee /sys/bus/pci/devices/${PCIE_EP}/driver_override
echo ${PCIE_EP} | sudo tee /sys/bus/pci/drivers/vfio-pci/bind
```

## Hardware Testing

### Quick Test

```bash
cd host && ./build.sh
sudo ./dump_debug $PCIE_EP test
```

### Full Test Suite

```bash
# Basic validation
sudo ./test_bridge $PCIE_EP

# Detailed debug with traces
sudo ./dump_debug $PCIE_EP test_rw

# Latency measurement
sudo ./dump_debug $PCIE_EP latency

# DMA tests
sudo ./dma_test $PCIE_EP h2c 64
sudo ./dma_test $PCIE_EP c2h 64

# Bandwidth tests
sudo ./bw_test $PCIE_EP all
```

## Troubleshooting

### Device Not Enumerated

1. Check JTAG programming succeeded
2. Verify PCIe link enabled: `sudo setpci -s ${PCIE_RP} CAP_EXP+0x10.B` should be 0x40
3. Check dmesg for errors: `dmesg | tail -20`
4. Try power cycle if link won't train

### BAR Read Returns 0xFFFFFFFF

1. Use 64-bit MMIO access (32-bit returns all-ones on this design)
2. Verify VFIO binding successful
3. Check BAR0 is mapped: `lspci -vvs $PCIE_EP | grep "Region 0"`

### DMA Fails

1. Verify IOMMU/VFIO setup: `dmesg | grep -i vfio`
2. Check DMA addresses are within mapped region
3. Use `dump_debug $PCIE_EP dma` to see AXI master trace

### Process Hangs

If a test tool hangs (stuck in kernel):
```bash
# Try VFIO unbind
echo $PCIE_EP | sudo tee /sys/bus/pci/drivers/vfio-pci/unbind

# Reset PCIe link
sudo setpci -s ${PCIE_RP} CAP_EXP+0x10.B=0x50
sleep 1
sudo setpci -s ${PCIE_RP} CAP_EXP+0x10.B=0x40

# If still stuck, reboot required
```

## FPGA Project Structure

```
fpga/
├── axi_bridge_hw.sv    # Qsys wrapper (R-Tile 4-seg to 1-seg)
├── bridge_hw.tcl       # Platform Designer component
├── pcie_bridge.tcl     # R-Tile IP configuration
├── pcie_bridge.qsf     # Quartus settings
└── pcie_bridge.qpf     # Quartus project
```

## R-Tile Configuration

Key R-Tile IP settings:
- **Link**: x16 Gen5
- **BAR0**: 64-bit, 64KB
- **MSI-X**: Enabled, 1 vector
- **Interface**: 4-segment Avalon-ST (256-bit data per segment)
