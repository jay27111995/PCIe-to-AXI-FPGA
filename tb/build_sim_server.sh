#!/bin/bash
set -e

echo "Building sim_server (co-simulation server)..."

# Verilate the design
verilator --cc --exe -Wall -Wno-fatal --top-module top \
    -I../rtl \
    ../rtl/rtile_pkg.sv \
    ../rtl/rtile_crdt.sv \
    ../rtl/axi_ram.sv \
    ../rtl/dma_engine.sv \
    ../rtl/pcie_axi_bridge.sv \
    ../rtl/pcie_sniffer.sv \
    ../rtl/axi_sniffer.sv \
    ../rtl/top.sv \
    sim_server.cpp \
    -CFLAGS "-I../../host/lib"

# Build
make -C obj_dir -f Vtop.mk

# Copy executable
cp obj_dir/Vtop sim_server

echo ""
echo "Build complete: sim_server"
echo ""
echo "Usage:"
echo "  ./sim_server [-v] [-s socket_path]"
echo ""
echo "Then in another terminal:"
echo "  cd ../host && ./dump_debug sim test"
