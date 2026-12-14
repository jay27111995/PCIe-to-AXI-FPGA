//-----------------------------------------------------------------------------
// tb_dma_burst.cpp - Testbench for DMA engine with burst support
//
// Tests H2C and C2H transfers with various burst lengths
//-----------------------------------------------------------------------------
#include "Vtb_dma_top.h"
#include "verilated.h"
#include <cstdio>
#include <cstdint>
#include <cstring>

Vtb_dma_top *dut;
uint64_t sim_time = 0;

// Simulated host memory (4KB)
uint64_t host_mem[512];

void tick() {
    dut->clk = 0;
    dut->eval();
    sim_time++;
    dut->clk = 1;
    dut->eval();
    sim_time++;
}

void reset() {
    dut->rst_n = 0;
    for (int i = 0; i < 10; i++) tick();
    dut->rst_n = 1;
    tick();
}

// Write to DMA config register
void dma_write_reg(uint32_t addr, uint64_t data) {
    dut->s_axi_awaddr = addr;
    dut->s_axi_awvalid = 1;
    dut->s_axi_wdata = data;
    dut->s_axi_wstrb = 0xFF;
    dut->s_axi_wvalid = 1;
    
    while (!(dut->s_axi_awready && dut->s_axi_wready)) tick();
    tick();
    dut->s_axi_awvalid = 0;
    dut->s_axi_wvalid = 0;
    
    dut->s_axi_bready = 1;
    while (!dut->s_axi_bvalid) tick();
    tick();
    dut->s_axi_bready = 0;
}

// Read from DMA config register
uint64_t dma_read_reg(uint32_t addr) {
    dut->s_axi_araddr = addr;
    dut->s_axi_arvalid = 1;
    
    while (!dut->s_axi_arready) tick();
    tick();
    dut->s_axi_arvalid = 0;
    
    dut->s_axi_rready = 1;
    while (!dut->s_axi_rvalid) tick();
    uint64_t data = dut->s_axi_rdata;
    tick();
    dut->s_axi_rready = 0;
    
    return data;
}

// Wait for DMA completion
bool wait_dma_done(int timeout = 10000) {
    for (int i = 0; i < timeout; i++) {
        tick();
        uint64_t status = dma_read_reg(0x08);
        if (status & 2) return true;  // done bit
    }
    return false;
}

// H2C test: Host memory → Local RAM
bool test_h2c(uint32_t host_addr, uint32_t local_addr, uint32_t length, uint8_t burst_len) {
    printf("  H2C: host=0x%04x → local=0x%04x, len=%u, burst=%u... ", 
           host_addr, local_addr, length, burst_len);
    
    // Setup host memory with test pattern
    for (uint32_t i = 0; i < length/8; i++) {
        host_mem[host_addr/8 + i] = 0xABCD000000000000ULL | (host_addr + i*8);
    }
    
    // Configure DMA
    dma_write_reg(0x10, host_addr);        // host_addr
    dma_write_reg(0x18, local_addr);       // local_addr  
    dma_write_reg(0x20, length);           // length
    dma_write_reg(0x28, burst_len);        // burst_len
    dma_write_reg(0x00, 0x01);             // start, dir=0 (H2C)
    
    if (!wait_dma_done()) {
        printf("\033[31mFAIL (timeout)\033[0m\n");
        return false;
    }

    // Verify: copy local RAM back to a scratch host area with C2H, then
    // compare against the host source pattern (host_mem[i] = ABCD..|(i*8)).
    const uint32_t scratch = 0x0E00;
    dma_write_reg(0x10, scratch);
    dma_write_reg(0x18, local_addr);
    dma_write_reg(0x20, length);
    dma_write_reg(0x28, burst_len);
    dma_write_reg(0x00, 0x03); // start, dir=1 (C2H)
    if (!wait_dma_done()) {
      printf("\033[31mFAIL (verify C2H timeout)\033[0m\n");
      return false;
    }
    for (uint32_t i = 0; i < length / 8; i++) {
      dut->dbg_host_qw = (scratch / 8 + i) & 0x1FF;
      dut->eval();
      uint64_t exp =
          0xABCD000000000000ULL | (uint64_t)((host_addr + i * 8) & 0xFFF);
      if (dut->dbg_host_data != exp) {
        printf("\033[31mFAIL (data QW %u: got 0x%016lx exp 0x%016lx)\033[0m\n",
               i, (unsigned long)dut->dbg_host_data, (unsigned long)exp);
        return false;
      }
    }
    printf("\033[32mPASS\033[0m (data verified)\n");
    return true;
}

// C2H test: Local RAM → Host memory  
bool test_c2h(uint32_t host_addr, uint32_t local_addr, uint32_t length, uint8_t burst_len) {
    printf("  C2H: local=0x%04x → host=0x%04x, len=%u, burst=%u... ",
           local_addr, host_addr, length, burst_len);
    
    // Clear host memory
    for (uint32_t i = 0; i < length/8; i++) {
        host_mem[host_addr/8 + i] = 0;
    }
    
    // Configure DMA
    dma_write_reg(0x10, host_addr);
    dma_write_reg(0x18, local_addr);
    dma_write_reg(0x20, length);
    dma_write_reg(0x28, burst_len);
    dma_write_reg(0x00, 0x03);             // start, dir=1 (C2H)
    
    if (!wait_dma_done()) {
        printf("\033[31mFAIL (timeout)\033[0m\n");
        return false;
    }
    
    printf("\033[32mPASS\033[0m\n");
    return true;
}

int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);
    dut = new Vtb_dma_top;
    
    printf("=== DMA Burst Engine Testbench ===\n\n");
    
    reset();
    
    int pass = 0, fail = 0;
    
    //-------------------------------------------------------------------------
    // Test 1: H2C with burst=1 (baseline, like old DMA)
    //-------------------------------------------------------------------------
    printf("Test 1: H2C burst=1 (64 bytes)\n");
    if (test_h2c(0x0000, 0x1000, 64, 1)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 2: H2C with burst=4
    //-------------------------------------------------------------------------
    printf("Test 2: H2C burst=4 (64 bytes)\n");
    if (test_h2c(0x0100, 0x1100, 64, 4)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 3: H2C with burst=8 (default, 1 cache line per burst)
    //-------------------------------------------------------------------------
    printf("Test 3: H2C burst=8 (128 bytes)\n");
    if (test_h2c(0x0200, 0x1200, 128, 8)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 4: C2H with burst=1
    //-------------------------------------------------------------------------
    printf("Test 4: C2H burst=1 (64 bytes)\n");
    if (test_c2h(0x0400, 0x1000, 64, 1)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 5: C2H with burst=8
    //-------------------------------------------------------------------------
    printf("Test 5: C2H burst=8 (128 bytes)\n");
    if (test_c2h(0x0500, 0x1100, 128, 8)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 6: Large transfer with burst=16
    //-------------------------------------------------------------------------
    printf("Test 6: H2C burst=16 (256 bytes)\n");
    if (test_h2c(0x0600, 0x1300, 256, 16)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 7: Small transfer - 8 bytes (1 beat)
    //-------------------------------------------------------------------------
    printf("Test 7: H2C 8 bytes, burst=1\n");
    if (test_h2c(0x0700, 0x1400, 8, 1)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 8: 16 bytes with burst=2
    //-------------------------------------------------------------------------
    printf("Test 8: H2C 16 bytes, burst=2\n");
    if (test_h2c(0x0710, 0x1410, 16, 2)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 9: 32 bytes with burst=4
    //-------------------------------------------------------------------------
    printf("Test 9: H2C 32 bytes, burst=4\n");
    if (test_h2c(0x0720, 0x1420, 32, 4)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 10: C2H 32 bytes with burst=4
    //-------------------------------------------------------------------------
    printf("Test 10: C2H 32 bytes, burst=4\n");
    if (test_c2h(0x0800, 0x1000, 32, 4)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 11: C2H 256 bytes with burst=16
    //-------------------------------------------------------------------------
    printf("Test 11: C2H 256 bytes, burst=16\n");
    if (test_c2h(0x0900, 0x1200, 256, 16)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 12: Unaligned length (72 bytes = 9 beats, with burst=8)
    // Should do 1 burst of 8 + 1 beat
    //-------------------------------------------------------------------------
    printf("Test 12: H2C 72 bytes (9 beats), burst=8\n");
    if (test_h2c(0x0A00, 0x1500, 72, 8)) pass++; else fail++;
    
    //-------------------------------------------------------------------------
    // Test 13: Large transfer 512 bytes with burst=8
    //-------------------------------------------------------------------------
    printf("Test 13: H2C 512 bytes, burst=8\n");
    if (test_h2c(0x0B00, 0x1600, 512, 8)) pass++; else fail++;

    //-------------------------------------------------------------------------
    printf("\n=== Results: %d passed, %d failed ===\n", pass, fail);
    
    delete dut;
    return fail > 0 ? 1 : 0;
}
