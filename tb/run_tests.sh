#!/bin/bash
#=============================================================================
# run_tests.sh - Build and run RTL regression tests and benchmarks
#
# Usage:
#   ./run_tests.sh           # Run all tests
#   ./run_tests.sh regress   # Run only regression tests
#   ./run_tests.sh bench     # Run only benchmarks
#   ./run_tests.sh clean     # Clean build artifacts
#=============================================================================

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m' # No Color

#=============================================================================
# Build function
#=============================================================================
build_tests() {
    echo -e "${YELLOW}Building RTL with Verilator...${NC}"
    
    # Check for Verilator
    if ! command -v verilator &> /dev/null; then
        echo "Error: verilator not found. Please load Verilator module."
        echo "  module load verilator/5.024"
        exit 1
    fi
    
    # Build directory
    mkdir -p obj_dir
    
    # Compile RTL (if not already done)
    if [ ! -f obj_dir/Vtop__ALL.a ] || [ ../rtl/top.sv -nt obj_dir/Vtop__ALL.a ]; then
        echo "Compiling RTL..."
        verilator --cc --exe --build -j 0 \
            -Wno-fatal \
            --top-module top \
            -I../rtl \
            ../rtl/top.sv \
            ../rtl/pcie_axi_bridge.sv \
            ../rtl/dma_engine.sv \
            ../rtl/axi_ram.sv \
            ../rtl/pcie_sniffer.sv \
            ../rtl/axi_sniffer.sv \
            ../rtl/rtile_crdt.sv \
            ../rtl/rtile_pkg.sv \
            --Mdir obj_dir \
            -CFLAGS "-I.. -std=c++17" \
            dummy.cpp 2>/dev/null || true
    fi
    
    # Build regression test
    echo "Building test_regression..."
    VERILATOR_ROOT=$(verilator --getenv VERILATOR_ROOT)
    g++ -std=c++17 -O2 -I. -Iobj_dir \
        -I${VERILATOR_ROOT}/include \
        test_regression.cpp \
        obj_dir/Vtop__ALL.a \
        ${VERILATOR_ROOT}/include/verilated.cpp \
        ${VERILATOR_ROOT}/include/verilated_threads.cpp \
        -pthread \
        -o test_regression
    
    # Build benchmark
    echo "Building test_benchmark..."
    g++ -std=c++17 -O2 -I. -Iobj_dir \
        -I${VERILATOR_ROOT}/include \
        test_benchmark.cpp \
        obj_dir/Vtop__ALL.a \
        ${VERILATOR_ROOT}/include/verilated.cpp \
        ${VERILATOR_ROOT}/include/verilated_threads.cpp \
        -pthread \
        -o test_benchmark
    
    echo -e "${GREEN}Build complete${NC}"
}

#=============================================================================
# Run regression tests
#=============================================================================
run_regression() {
    echo ""
    echo -e "${YELLOW}Running Regression Tests...${NC}"
    echo ""
    
    if [ ! -f test_regression ]; then
        build_tests
    fi
    
    ./test_regression
    return $?
}

#=============================================================================
# Run benchmarks
#=============================================================================
run_benchmarks() {
    echo ""
    echo -e "${YELLOW}Running Benchmarks...${NC}"
    echo ""
    
    if [ ! -f test_benchmark ]; then
        build_tests
    fi
    
    ./test_benchmark
}

#=============================================================================
# Clean
#=============================================================================
clean() {
    echo "Cleaning..."
    rm -rf obj_dir
    rm -f test_regression test_benchmark
    echo "Clean complete"
}

#=============================================================================
# Main
#=============================================================================
case "${1:-all}" in
    all)
        build_tests
        run_regression
        REGRESS_RESULT=$?
        run_benchmarks
        exit $REGRESS_RESULT
        ;;
    regress|regression)
        build_tests
        run_regression
        ;;
    bench|benchmark)
        build_tests
        run_benchmarks
        ;;
    build)
        build_tests
        ;;
    clean)
        clean
        ;;
    *)
        echo "Usage: $0 [all|regress|bench|build|clean]"
        exit 1
        ;;
esac
