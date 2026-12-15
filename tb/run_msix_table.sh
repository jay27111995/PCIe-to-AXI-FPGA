#!/bin/bash
set -e
cd "$(dirname "$0")"

echo "Building msix_table testbench..."
rm -rf obj_dir_msix
verilator --cc --exe -Wall -Wno-fatal --top-module msix_table \
    --Mdir obj_dir_msix \
    -I../rtl ../rtl/rtile_pkg.sv ../rtl/msix_table.sv tb_msix_table.cpp

make -s -C obj_dir_msix -f Vmsix_table.mk

echo "Running testbench..."
./obj_dir_msix/Vmsix_table
