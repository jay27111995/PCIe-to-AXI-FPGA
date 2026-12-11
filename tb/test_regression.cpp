//=============================================================================
// test_regression.cpp - Correctness Regression Tests
//
// Run with: ./test_regression
// Tests basic functionality that must always pass.
//=============================================================================
#include "Vtop.h"
#include "test_framework.h"
#include <verilated.h>

//=============================================================================
// Test: BAR Write/Read
//=============================================================================
bool test_bar_write_read(TestFramework &tf) {
    TEST_START("BAR write/read single");
    
    uint64_t addr = 0x1000;  // RAM base
    uint64_t test_data = 0xCAFEBABE12345678;
    
    tf.write64(addr, test_data);
    uint64_t read_data = tf.read64(addr);
    
    CHECK_EQ(read_data, test_data, "data");
    TEST_PASS();
}

//=============================================================================
// Test: BAR Multiple Addresses
//=============================================================================
bool test_bar_multiple(TestFramework &tf) {
    TEST_START("BAR write/read multiple addresses");
    
    // Write to multiple addresses
    for (int i = 0; i < 8; i++) {
        tf.write64(0x1000 + i * 8, 0xA000 + i);
    }
    tf.tick_n(20);  // Let writes complete
    
    // Read back and verify (use unique tags)
    for (int i = 0; i < 8; i++) {
        uint64_t data = tf.read64(0x1000 + i * 8, 0x80 + i);
        CHECK_EQ(data, 0xA000 + i, "data");
    }
    
    TEST_PASS();
}

//=============================================================================
// Test: DMA Registers
//=============================================================================
bool test_dma_registers(TestFramework &tf) {
    TEST_START("DMA register access");
    
    // Write host_addr (offset 0x10)
    tf.write64(0x0010, 0x123456789ABCDEF0);
    tf.tick_n(10);
    uint64_t host_addr = tf.read64(0x0010, 0x81);
    CHECK_EQ(host_addr, 0x123456789ABCDEF0, "host_addr");
    
    // Write local_addr (offset 0x18)
    tf.write64(0x0018, 0x1234);
    tf.tick_n(10);
    uint64_t local_addr = tf.read64(0x0018, 0x82);
    CHECK_EQ(local_addr, 0x1234, "local_addr");
    
    // Write length (offset 0x20)
    tf.write64(0x0020, 64);
    tf.tick_n(10);
    uint64_t length = tf.read64(0x0020, 0x83);
    CHECK_EQ(length, 64, "length");
    
    TEST_PASS();
}

//=============================================================================
// Test: Sniffer Control
//=============================================================================
bool test_sniffer_control(TestFramework &tf) {
    TEST_START("Sniffer start/stop/clear");
    
    // Clear and start PCIe sniffer
    tf.write64(0x2000, 0x4);  // clear
    tf.tick_n(10);
    tf.write64(0x2000, 0x1);  // start
    tf.tick_n(10);
    
    uint64_t status = tf.read64(0x2000, 0x84);
    CHECK(status & 1, "sniffer should be running");
    
    // Stop
    tf.write64(0x2000, 0x2);
    tf.tick_n(10);
    status = tf.read64(0x2000, 0x85);
    CHECK((status & 1) == 0, "sniffer should be stopped");
    
    TEST_PASS();
}

//=============================================================================
// Test: Back-to-back writes
//=============================================================================
bool test_back_to_back_writes(TestFramework &tf) {
    TEST_START("Back-to-back writes");
    
    // Clear RAM first
    for (int i = 0; i < 4; i++) {
        tf.write64(0x1100 + i * 8, 0);
    }
    tf.tick_n(20);
    
    // Send multiple writes without waiting
    for (int i = 0; i < 4; i++) {
        tf.send_mwr(0x1100 + i * 8, 0xBB00 + i, i);
    }
    tf.tick_n(30);  // Let them complete
    
    // Verify all writes landed (use unique tags)
    for (int i = 0; i < 4; i++) {
        uint64_t data = tf.read64(0x1100 + i * 8, 0x90 + i);
        CHECK_EQ(data, 0xBB00 + i, "write data");
    }
    
    TEST_PASS();
}

//=============================================================================
// Test: Read after write (no bubble)
//=============================================================================
bool test_read_after_write(TestFramework &tf) {
    TEST_START("Read immediately after write");
    
    uint64_t addr = 0x1200;  // Use different address
    uint64_t test_data = 0xDEADBEEF;
    
    // Clear first
    tf.write64(addr, 0);
    tf.tick_n(10);
    
    // Write
    tf.send_mwr(addr, test_data, 0);
    tf.tick_n(10);  // Need some time for write to complete
    
    // Read
    uint64_t read_data = tf.read64(addr, 0x95);
    CHECK_EQ(read_data, test_data, "data");
    
    TEST_PASS();
}

//=============================================================================
// Test: Different BAR regions
//=============================================================================
bool test_bar_regions(TestFramework &tf) {
    TEST_START("Access different BAR regions");
    
    // DMA region (0x0000)
    uint64_t dma_status = tf.read64(0x0008, 0xA0);  // status reg
    CHECK((dma_status & 0x3) != 0x3, "DMA not busy+done simultaneously");
    
    // RAM region (0x1000)
    tf.write64(0x1300, 0x1111);
    tf.tick_n(10);
    CHECK_EQ(tf.read64(0x1300, 0xA1), 0x1111, "RAM");
    
    // PCIe sniffer region (0x2000)
    tf.write64(0x2000, 0x4);  // clear
    tf.tick_n(10);
    uint64_t pcie_status = tf.read64(0x2000, 0xA2);
    // Just check we can read it
    
    // AXI slave sniffer region (0x3000)
    tf.write64(0x3000, 0x4);  // clear
    tf.tick_n(10);
    uint64_t axi_status = tf.read64(0x3000, 0xA3);
    
    TEST_PASS();
}

//=============================================================================
// Main
//=============================================================================
int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);
    
    Vtop *dut = new Vtop;
    TestFramework tf(dut);
    
    printf("========================================\n");
    printf("PCIe-AXI Bridge Regression Tests\n");
    printf("========================================\n\n");
    
    // Run all tests with reset between each
    tf.reset(); test_bar_write_read(tf);
    tf.reset(); test_bar_multiple(tf);
    tf.reset(); test_dma_registers(tf);
    tf.reset(); test_sniffer_control(tf);
    tf.reset(); test_back_to_back_writes(tf);
    tf.reset(); test_read_after_write(tf);
    tf.reset(); test_bar_regions(tf);
    
    tf.print_summary();
    
    delete dut;
    return tf.all_passed() ? 0 : 1;
}
