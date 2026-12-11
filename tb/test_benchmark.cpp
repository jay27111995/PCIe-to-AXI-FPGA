//=============================================================================
// test_benchmark.cpp - Performance Benchmarks
//
// Measures cycle-accurate latency and bandwidth.
// Use to track performance improvements when adding features.
//=============================================================================
#include "Vtop.h"
#include "test_framework.h"
#include <verilated.h>

//=============================================================================
// Benchmark: Single Read Latency
//=============================================================================
void bench_read_latency(TestFramework &tf) {
    BENCH_START("Single read latency");
    
    // Warm up
    tf.read64(0x1000);
    
    // Measure multiple reads and average
    uint64_t total_cycles = 0;
    const int iterations = 10;
    
    for (int i = 0; i < iterations; i++) {
        uint64_t cycles;
        tf.send_mrd(0x1000, 0x80 + i, cycles);
        total_cycles += cycles;
    }
    
    BENCH_RECORD_LAT("read_latency", total_cycles / iterations);
}

//=============================================================================
// Benchmark: Single Write Latency (time until B response in AXI)
// Note: PCIe MWr is posted, so we measure AXI completion
//=============================================================================
void bench_write_latency(TestFramework &tf) {
    BENCH_START("Write latency (AXI)");
    
    // For writes, we measure cycles from sending MWr to when we can
    // safely read back the data (write has completed)
    uint64_t start = tf.cycle;
    tf.write64(0x1000, 0x12345678);
    // Write is complete when we can read it back
    tf.read64(0x1000);
    uint64_t end = tf.cycle;
    
    // Subtract read latency (measured separately)
    // For now just report write+read combined
    BENCH_RECORD_LAT("write_roundtrip", end - start);
}

//=============================================================================
// Benchmark: Sequential Read Bandwidth
// Issue reads one at a time, measure total time
//=============================================================================
void bench_sequential_read_bw(TestFramework &tf) {
    BENCH_START("Sequential read bandwidth");
    
    const int count = 32;
    const int bytes_per_read = 8;
    
    uint64_t start = tf.cycle;
    
    for (int i = 0; i < count; i++) {
        tf.read64(0x1000 + (i % 64) * 8);  // Read from RAM region
    }
    
    uint64_t end = tf.cycle;
    uint64_t total_bytes = count * bytes_per_read;
    
    BENCH_RECORD("seq_read_bw", end - start, total_bytes);
}

//=============================================================================
// Benchmark: Sequential Write Bandwidth
//=============================================================================
void bench_sequential_write_bw(TestFramework &tf) {
    BENCH_START("Sequential write bandwidth");
    
    const int count = 32;
    const int bytes_per_write = 8;
    
    uint64_t start = tf.cycle;
    
    for (int i = 0; i < count; i++) {
        tf.send_mwr(0x1000 + (i % 64) * 8, 0xAA00 + i, 0);
    }
    tf.tick_n(20);  // Wait for completion
    
    uint64_t end = tf.cycle;
    uint64_t total_bytes = count * bytes_per_write;
    
    BENCH_RECORD("seq_write_bw", end - start, total_bytes);
}

//=============================================================================
// Benchmark: Outstanding Reads (future feature)
// When outstanding reads are supported, this will show improvement
//=============================================================================
void bench_outstanding_reads(TestFramework &tf, int outstanding) {
    char name[64];
    snprintf(name, sizeof(name), "Outstanding reads (n=%d)", outstanding);
    BENCH_START(name);
    
    const int total_reads = 32;
    const int bytes_per_read = 8;
    
    // Currently we can only do 1 outstanding read
    // When we add support for N outstanding, this benchmark will show speedup
    
    uint64_t start = tf.cycle;
    
    if (outstanding == 1) {
        // Current implementation: sequential reads
        for (int i = 0; i < total_reads; i++) {
            tf.read64(0x1000 + (i % 64) * 8);
        }
    } else {
        // Future: issue N reads, then collect N completions
        // For now, just do sequential
        for (int i = 0; i < total_reads; i++) {
            tf.read64(0x1000 + (i % 64) * 8);
        }
    }
    
    uint64_t end = tf.cycle;
    
    char result_name[64];
    snprintf(result_name, sizeof(result_name), "outstanding_%d_bw", outstanding);
    BENCH_RECORD(result_name, end - start, total_reads * bytes_per_read);
}

//=============================================================================
// Benchmark: Read-Modify-Write Pattern
//=============================================================================
void bench_read_modify_write(TestFramework &tf) {
    BENCH_START("Read-modify-write pattern");
    
    const int count = 16;
    
    uint64_t start = tf.cycle;
    
    for (int i = 0; i < count; i++) {
        uint64_t addr = 0x1000 + (i % 64) * 8;
        uint64_t data = tf.read64(addr);
        tf.write64(addr, data + 1);
    }
    
    uint64_t end = tf.cycle;
    
    BENCH_RECORD("rmw_pattern", end - start, count * 8 * 2);  // read + write
}

//=============================================================================
// Benchmark: Burst vs Single (when burst is supported)
//=============================================================================
void bench_burst_read(TestFramework &tf) {
    BENCH_START("Multi-DW read (future burst)");
    
    // Currently we only support 2 DW (8 byte) reads
    // This is a placeholder for when we add larger read support
    
    uint64_t cycles;
    tf.send_mrd(0x1000, 0x80, cycles);
    
    BENCH_RECORD_LAT("burst_read_8B", cycles);
}

//=============================================================================
// Main
//=============================================================================
int main(int argc, char **argv) {
    Verilated::commandArgs(argc, argv);
    
    Vtop *dut = new Vtop;
    TestFramework tf(dut);
    
    printf("========================================\n");
    printf("PCIe-AXI Bridge Performance Benchmarks\n");
    printf("Clock: 500 MHz (2 ns/cycle)\n");
    printf("========================================\n\n");
    
    // Initialize RAM with test data
    for (int i = 0; i < 64; i++) {
        tf.write64(0x1000 + i * 8, 0x1000 + i);
    }
    tf.tick_n(50);
    
    // Run benchmarks
    bench_read_latency(tf);
    bench_write_latency(tf);
    bench_sequential_read_bw(tf);
    bench_sequential_write_bw(tf);
    bench_outstanding_reads(tf, 1);
    bench_outstanding_reads(tf, 4);  // Will be same as n=1 until feature added
    bench_read_modify_write(tf);
    bench_burst_read(tf);
    
    tf.print_summary();
    
    delete dut;
    return 0;
}
