#!/bin/bash
set -e

# Directories
LIB_DIR="lib"
TOOLS_DIR="tools"

# Compiler flags
CXX="g++"
CXXFLAGS="-O2 -Wall -std=c++17 -I${LIB_DIR}"

# Build all tools
$CXX $CXXFLAGS ${TOOLS_DIR}/main.cpp ${LIB_DIR}/pcie-util.cpp -o test_bridge
$CXX $CXXFLAGS ${TOOLS_DIR}/dump_debug.cpp ${LIB_DIR}/pcie-util.cpp -o dump_debug
$CXX $CXXFLAGS ${TOOLS_DIR}/bw_test.cpp ${LIB_DIR}/pcie-util.cpp -o bw_test
$CXX $CXXFLAGS ${TOOLS_DIR}/dma_test.cpp ${LIB_DIR}/pcie-util.cpp -o dma_test

echo "Built: test_bridge, dump_debug, bw_test, dma_test"
echo ""
echo "Usage:"
echo "  sudo ./test_bridge <pcie_device>      # Basic RAM/DMA validation"
echo "  sudo ./dump_debug <pcie_device> test  # Self-test with trace capture"
echo "  sudo ./dump_debug <pcie_device> latency  # Latency measurement"
echo "  sudo ./bw_test <pcie_device> all      # Bandwidth measurement"
echo "  sudo ./dma_test <pcie_device> h2c 64  # DMA test"
echo ""
echo "Simulation mode (connect to sim_server):"
echo "  ./dump_debug sim test"
echo "  ./dma_test sim h2c 64"
