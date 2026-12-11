#!/bin/bash
set -e

echo "Building rtile_crdt testbench..."
verilator --cc --exe -Wall -Wno-fatal --top-module rtile_crdt \
    -I../rtl ../rtl/rtile_pkg.sv ../rtl/rtile_crdt.sv tb_rtile_crdt.cpp

make -C obj_dir -f Vrtile_crdt.mk

echo "Running testbench..."
./obj_dir/Vrtile_crdt
