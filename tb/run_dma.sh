#!/bin/bash
set -e

echo "Building dma_engine testbench..."
verilator --cc --exe -Wall -Wno-fatal --top-module dma_engine \
    -I../rtl ../rtl/rtile_pkg.sv ../rtl/dma_engine.sv tb_dma.cpp

make -C obj_dir -f Vdma_engine.mk

echo "Running testbench..."
./obj_dir/Vdma_engine
