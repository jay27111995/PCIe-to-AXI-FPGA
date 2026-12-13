# FPGA Build

## Prerequisites

- Intel Quartus Prime Pro 23.4+ (Agilex 7 support)
- JTAG programmer connected to FPGA board

## Building

```bash
cd fpga
./build_quartus.sh
```

Output: `build/output_files/pcie_bridge.sof`

The build script:
1. Runs Quartus synthesis and fitting
2. Generates timing report
3. Creates versioned SOF file with git commit hash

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
quartus_pgm -c 1 -m JTAG -o "p;build/output_files/pcie_bridge.sof"
```

### 3. Re-enable PCIe

```bash
# Enable link
sudo setpci -s ${PCIE_RP} CAP_EXP+0x10.B=0x40
sleep 2

# Rescan
echo 1 | sudo tee /sys/bus/pci/rescan
```

### 4. Verify

```bash
lspci -s ${PCIE_EP}
lspci -vvs ${PCIE_EP} | grep LnkSta
```

## Timing Analysis

After build, check timing:

```bash
cat build/output_files/pcie_bridge.sta.summary
```

Key clocks:
- `dut_pld_clkout`: 500 MHz main clock (must meet timing)
- `dut_pld_clkout_slow`: Slow clock (should pass easily)

## Troubleshooting

### Device Not Enumerated

1. Check JTAG programming succeeded
2. Verify link enabled: `sudo setpci -s ${PCIE_RP} CAP_EXP+0x10.B` = 0x40
3. Check dmesg: `dmesg | tail -20`
4. Try power cycle

### Timing Failure

If setup slack is negative:
1. Check which paths fail in `.sta.rpt`
2. Common fixes: pipeline registers, reduce combinational depth
3. Consider reducing sniffer depths if sniffers cause timing issues

## Project Structure

```
fpga/
├── pcie_bridge.qpf     # Quartus project
├── pcie_bridge.qsf     # Settings and pin assignments
├── pcie_bridge.sdc     # Timing constraints
└── build/              # Build output directory
    └── output_files/
        ├── pcie_bridge.sof
        └── pcie_bridge.sta.summary
```
