#!/bin/bash
# Unit test for the R-Tile segment model and TLP checker (no RTL, no Verilator)
set -e
cd "$(dirname "$0")"
g++ -O2 -Wall -Wextra -std=c++17 test_rtile_model.cpp -o obj_rtile_model_test
./obj_rtile_model_test
