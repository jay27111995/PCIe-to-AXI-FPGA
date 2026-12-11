#!/bin/bash
#=============================================================================
# check.sh - Code quality checks for PCIe-AXI Bridge
#
# Usage:
#   ./check.sh           # Run all checks
#   ./check.sh format    # Check formatting only
#   ./check.sh lint      # Check warnings only
#   ./check.sh fix       # Auto-fix formatting
#=============================================================================

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

ERRORS=0

#=============================================================================
# Format check (C++ files)
#=============================================================================
check_format_cpp() {
    echo -e "${YELLOW}Checking C++ formatting...${NC}"
    
    local files=$(find host tb -name "*.cpp" -o -name "*.h" 2>/dev/null | grep -v obj_dir)
    local bad_files=""
    
    for f in $files; do
        if ! clang-format --dry-run --Werror "$f" 2>/dev/null; then
            bad_files="$bad_files $f"
        fi
    done
    
    if [ -n "$bad_files" ]; then
        echo -e "${RED}Format issues in:${NC}$bad_files"
        echo "  Run './check.sh fix' to auto-format"
        ERRORS=$((ERRORS + 1))
    else
        echo -e "${GREEN}  C++ formatting OK${NC}"
    fi
}

#=============================================================================
# Format check (SystemVerilog files)
#=============================================================================
check_format_sv() {
    echo -e "${YELLOW}Checking SystemVerilog files...${NC}"
    
    # Basic checks: trailing whitespace, tabs
    local files=$(find rtl -name "*.sv" 2>/dev/null)
    local issues=0
    
    for f in $files; do
        # Check for trailing whitespace
        if grep -q '[[:space:]]$' "$f"; then
            echo -e "${RED}  Trailing whitespace: $f${NC}"
            issues=$((issues + 1))
        fi
    done
    
    if [ $issues -eq 0 ]; then
        echo -e "${GREEN}  SystemVerilog files OK${NC}"
    else
        ERRORS=$((ERRORS + issues))
    fi
}

#=============================================================================
# Compile warnings check
#=============================================================================
check_warnings() {
    echo -e "${YELLOW}Checking for compile warnings...${NC}"
    
    cd host
    
    # Compile with warnings as errors
    local warnings=""
    for src in main.cpp dump_debug.cpp bw_test.cpp dma_test.cpp; do
        if [ -f "$src" ]; then
            if ! g++ -std=c++17 -Wall -Wextra -Werror -fsyntax-only "$src" 2>/dev/null; then
                warnings="$warnings $src"
            fi
        fi
    done
    
    cd ..
    
    if [ -n "$warnings" ]; then
        echo -e "${RED}Warnings in:${NC}$warnings"
        echo "  Compile with: g++ -Wall -Wextra <file> to see details"
        ERRORS=$((ERRORS + 1))
    else
        echo -e "${GREEN}  No compile warnings${NC}"
    fi
}

#=============================================================================
# Build test
#=============================================================================
check_build() {
    echo -e "${YELLOW}Testing build...${NC}"
    
    cd host
    if ./build.sh > /tmp/build.log 2>&1; then
        echo -e "${GREEN}  Build OK${NC}"
    else
        echo -e "${RED}  Build FAILED${NC}"
        cat /tmp/build.log
        ERRORS=$((ERRORS + 1))
    fi
    cd ..
}

#=============================================================================
# Auto-fix formatting
#=============================================================================
fix_format() {
    echo -e "${YELLOW}Auto-formatting C++ files...${NC}"
    
    local files=$(find host tb -name "*.cpp" -o -name "*.h" 2>/dev/null | grep -v obj_dir)
    
    for f in $files; do
        clang-format -i "$f"
        echo "  Formatted: $f"
    done
    
    echo -e "${GREEN}Done${NC}"
}

#=============================================================================
# Fix trailing whitespace in SV files
#=============================================================================
fix_sv() {
    echo -e "${YELLOW}Fixing SystemVerilog files...${NC}"
    
    local files=$(find rtl -name "*.sv" 2>/dev/null)
    
    for f in $files; do
        # Remove trailing whitespace
        sed -i 's/[[:space:]]*$//' "$f"
        echo "  Fixed: $f"
    done
    
    echo -e "${GREEN}Done${NC}"
}

#=============================================================================
# Main
#=============================================================================
case "${1:-all}" in
    all)
        echo "=========================================="
        echo "Running all code checks..."
        echo "=========================================="
        check_format_cpp
        check_format_sv
        check_warnings
        check_build
        echo ""
        if [ $ERRORS -eq 0 ]; then
            echo -e "${GREEN}All checks passed!${NC}"
            exit 0
        else
            echo -e "${RED}$ERRORS check(s) failed${NC}"
            exit 1
        fi
        ;;
    format)
        check_format_cpp
        check_format_sv
        ;;
    lint|warnings)
        check_warnings
        ;;
    build)
        check_build
        ;;
    fix)
        fix_format
        fix_sv
        ;;
    *)
        echo "Usage: $0 [all|format|lint|build|fix]"
        exit 1
        ;;
esac
