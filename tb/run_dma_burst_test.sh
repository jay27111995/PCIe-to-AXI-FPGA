#!/bin/bash
# Test DMA engine with burst support
set -e
cd "$(dirname "$0")"

echo "=== Testing DMA Burst Engine ==="
echo ""

rm -rf obj_dir_dma_burst

verilator --cc --exe --build \
    -Wno-fatal -Wno-UNUSEDSIGNAL -Wno-UNUSEDPARAM -Wno-WIDTHEXPAND -Wno-CASEINCOMPLETE -Wno-WIDTHTRUNC \
    --top-module tb_dma_burst_top \
    -I../rtl \
    ../rtl/rtile_pkg.sv \
    ../rtl/axi_ram_burst.sv \
    ../rtl/dma_engine_burst.sv \
    tb_dma_burst_top.sv \
    tb_dma_burst.cpp \
    -CFLAGS "-std=c++17" \
    --Mdir obj_dir_dma_burst \
    -o tb_dma_burst

./obj_dir_dma_burst/tb_dma_burst
