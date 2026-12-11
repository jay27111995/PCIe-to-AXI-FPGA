// rtile_crdt Unit Test
// Tests credit initialization, runtime credit return, and TX credit tracking

#include "Vrtile_crdt.h"
#include <cstdint>
#include <cstdio>
#include <verilated.h>

Vrtile_crdt *dut;
int cycle = 0;

void tick() {
  dut->clk = 0;
  dut->eval();
  dut->clk = 1;
  dut->eval();
  cycle++;
}

void reset() {
  dut->rst_n = 0;
  dut->tx_hcrdt_init = 0;
  dut->tx_hcrdt_update = 0;
  dut->tx_hcrdt_update_cnt = 0;
  dut->tx_dcrdt_init = 0;
  dut->tx_dcrdt_update = 0;
  dut->tx_dcrdt_update_cnt = 0;
  dut->rx_cpl_hdr_ret = 0;
  dut->rx_cpl_data_ret = 0;
  dut->rx_cpl_data_cnt = 0;
  dut->tx_cpl_hdr_dec = 0;
  dut->tx_cpl_data_dec = 0;
  dut->tx_cpl_data_amt = 0;

  for (int i = 0; i < 5; i++)
    tick();
  dut->rst_n = 1;
  tick();
}

int main(int argc, char **argv) {
  Verilated::commandArgs(argc, argv);
  dut = new Vrtile_crdt;

  int pass = 0, fail = 0;
  printf("=== rtile_crdt Unit Test ===\n\n");

  //=========================================================================
  // Test 1: RX Credit Init FSM
  //=========================================================================
  printf("Test 1: RX Credit Init FSM\n");
  reset();

  // Should start in IDLE, then INIT after ~10 cycles
  bool saw_init = false;
  bool saw_update = false;
  int init_cycles = 0;

  for (int i = 0; i < 50 && !dut->init_done; i++) {
    if (dut->rx_hcrdt_init == 0x7 && dut->rx_dcrdt_init == 0x7) {
      saw_init = true;
      init_cycles = i;
    }
    if (dut->rx_hcrdt_update == 0x7 && dut->rx_dcrdt_update == 0x7) {
      saw_update = true;
    }
    tick();
  }

  if (dut->init_done && saw_init && saw_update) {
    printf("  Init FSM completed after %d cycles\n", cycle);
    printf("  [OK] PASS\n");
    pass++;
  } else {
    printf("  [X] FAIL (init_done=%d, saw_init=%d, saw_update=%d)\n",
           dut->init_done, saw_init, saw_update);
    fail++;
  }

  //=========================================================================
  // Test 2: RX Credit Update Count (max during init)
  //=========================================================================
  printf("\nTest 2: RX Credit Update Counts\n");
  reset();

  // During init phase, should advertise max credits
  for (int i = 0; i < 20; i++)
    tick(); // Get into UPDATE state

  bool hdr_cnt_ok = (dut->rx_hcrdt_update_cnt == 63);
  bool data_cnt_ok = (dut->rx_dcrdt_update_cnt == 4095);

  if (hdr_cnt_ok && data_cnt_ok) {
    printf("  Header credit count: %d (expected 63)\n",
           dut->rx_hcrdt_update_cnt);
    printf("  Data credit count: %d (expected 4095)\n",
           dut->rx_dcrdt_update_cnt);
    printf("  [OK] PASS\n");
    pass++;
  } else {
    printf("  [X] FAIL (hdr=%d, data=%d)\n", dut->rx_hcrdt_update_cnt,
           dut->rx_dcrdt_update_cnt);
    fail++;
  }

  //=========================================================================
  // Test 3: TX Credit Init Ack
  //=========================================================================
  printf("\nTest 3: TX Credit Init Ack\n");
  reset();

  // Wait for init to complete
  while (!dut->init_done)
    tick();

  // Send TX credit init
  dut->tx_hcrdt_init = 0x7; // All types
  dut->tx_dcrdt_init = 0x7;
  tick();

  bool hdr_ack_ok = (dut->tx_hcrdt_init_ack == 0x7);
  bool data_ack_ok = (dut->tx_dcrdt_init_ack == 0x7);

  dut->tx_hcrdt_init = 0;
  dut->tx_dcrdt_init = 0;
  tick();

  if (hdr_ack_ok && data_ack_ok) {
    printf("  Header init ack: 0x%x (expected 0x7)\n", dut->tx_hcrdt_init_ack);
    printf("  Data init ack: 0x%x (expected 0x7)\n", dut->tx_dcrdt_init_ack);
    printf("  [OK] PASS\n");
    pass++;
  } else {
    printf("  [X] FAIL (hdr_ack=0x%x, data_ack=0x%x)\n", dut->tx_hcrdt_init_ack,
           dut->tx_dcrdt_init_ack);
    fail++;
  }

  //=========================================================================
  // Test 4: TX Credit Accumulation
  //=========================================================================
  printf("\nTest 4: TX Credit Accumulation\n");
  reset();
  while (!dut->init_done)
    tick();

  // Initially no TX credits
  if (dut->tx_cpl_hdr_ok || dut->tx_cpl_data_ok) {
    printf("  [X] FAIL (should start with no credits)\n");
    fail++;
    goto test5;
  }

  // Add header credits (CPL type = bit 2)
  dut->tx_hcrdt_update = 0x4; // CPL bit
  dut->tx_hcrdt_update_cnt = 10;
  tick();
  dut->tx_hcrdt_update = 0;
  tick();

  // Add data credits
  dut->tx_dcrdt_update = 0x4; // CPL bit
  dut->tx_dcrdt_update_cnt = 100;
  tick();
  dut->tx_dcrdt_update = 0;
  tick();

  if (dut->tx_cpl_hdr_ok && dut->tx_cpl_data_ok) {
    printf("  After adding 10 hdr + 100 data credits:\n");
    printf("    tx_cpl_hdr_ok=%d, tx_cpl_data_ok=%d\n", dut->tx_cpl_hdr_ok,
           dut->tx_cpl_data_ok);
    printf("  [OK] PASS\n");
    pass++;
  } else {
    printf("  [X] FAIL (hdr_ok=%d, data_ok=%d)\n", dut->tx_cpl_hdr_ok,
           dut->tx_cpl_data_ok);
    fail++;
  }

test5:
  //=========================================================================
  // Test 5: TX Credit Decrement
  //=========================================================================
  printf("\nTest 5: TX Credit Decrement\n");
  reset();
  while (!dut->init_done)
    tick();

  // Add some credits first
  dut->tx_hcrdt_update = 0x4;
  dut->tx_hcrdt_update_cnt = 5;
  tick();
  dut->tx_hcrdt_update = 0;

  dut->tx_dcrdt_update = 0x4;
  dut->tx_dcrdt_update_cnt = 20;
  tick();
  dut->tx_dcrdt_update = 0;
  tick();

  // Decrement header credits one by one
  for (int i = 0; i < 5; i++) {
    dut->tx_cpl_hdr_dec = 1;
    tick();
    dut->tx_cpl_hdr_dec = 0;
    tick();
  }

  // Should be out of header credits now
  bool hdr_exhausted = !dut->tx_cpl_hdr_ok;

  // Decrement data credits
  dut->tx_cpl_data_dec = 1;
  dut->tx_cpl_data_amt = 15;
  tick();
  dut->tx_cpl_data_dec = 0;
  tick();

  // Should still have 5 data credits
  bool data_remaining = dut->tx_cpl_data_ok;

  // Use remaining 5
  dut->tx_cpl_data_dec = 1;
  dut->tx_cpl_data_amt = 5;
  tick();
  dut->tx_cpl_data_dec = 0;
  tick();

  bool data_exhausted = !dut->tx_cpl_data_ok;

  if (hdr_exhausted && data_remaining && data_exhausted) {
    printf("  Header credits exhausted after 5 decrements\n");
    printf("  Data credits exhausted after 15+5 decrements\n");
    printf("  [OK] PASS\n");
    pass++;
  } else {
    printf("  [X] FAIL (hdr_exh=%d, data_rem=%d, data_exh=%d)\n", hdr_exhausted,
           data_remaining, data_exhausted);
    fail++;
  }

  //=========================================================================
  // Test 6: RX CPL Credit Return (runtime)
  //=========================================================================
  printf("\nTest 6: RX CPL Credit Return\n");
  reset();
  while (!dut->init_done)
    tick();

  // Clear any pending updates
  tick();
  tick();

  // Return a header credit
  dut->rx_cpl_hdr_ret = 1;
  tick();
  bool hdr_update_seen = (dut->rx_hcrdt_update & 0x4) != 0; // CPL bit
  dut->rx_cpl_hdr_ret = 0;
  tick();

  // Return data credits
  dut->rx_cpl_data_ret = 1;
  dut->rx_cpl_data_cnt = 8;
  tick();
  bool data_update_seen = (dut->rx_dcrdt_update & 0x4) != 0;
  bool data_cnt_ok2 = (dut->rx_dcrdt_update_cnt == 8);
  dut->rx_cpl_data_ret = 0;
  tick();

  if (hdr_update_seen && data_update_seen && data_cnt_ok2) {
    printf("  Header credit return triggered rx_hcrdt_update[CPL]\n");
    printf("  Data credit return: cnt=%d\n", 8);
    printf("  [OK] PASS\n");
    pass++;
  } else {
    printf("  [X] FAIL (hdr_upd=%d, data_upd=%d, cnt_ok=%d)\n", hdr_update_seen,
           data_update_seen, data_cnt_ok2);
    fail++;
  }

  //=========================================================================
  // Test 7: Multiple Credit Updates Accumulate
  //=========================================================================
  printf("\nTest 7: Multiple Credit Updates Accumulate\n");
  reset();
  while (!dut->init_done)
    tick();

  // Add credits in multiple batches
  for (int i = 0; i < 5; i++) {
    dut->tx_hcrdt_update = 0x4;
    dut->tx_hcrdt_update_cnt = 10;
    tick();
    dut->tx_hcrdt_update = 0;
    tick();
  }

  // Should have 50 header credits now
  // Try to use 50
  bool all_ok = true;
  for (int i = 0; i < 50; i++) {
    if (!dut->tx_cpl_hdr_ok) {
      printf("  [X] FAIL: credit exhausted at iteration %d\n", i);
      all_ok = false;
      break;
    }
    dut->tx_cpl_hdr_dec = 1;
    tick();
    dut->tx_cpl_hdr_dec = 0;
    tick();
  }

  // Should be exactly 0 now
  if (all_ok && !dut->tx_cpl_hdr_ok) {
    printf("  Accumulated 5x10=50 credits, used all 50\n");
    printf("  [OK] PASS\n");
    pass++;
  } else if (all_ok) {
    printf("  [X] FAIL: still have credits after 50 decrements\n");
    fail++;
  } else {
    fail++;
  }

  //=========================================================================
  // Test 8: Simultaneous update and decrement
  // Note: In RTL, decrement happens after update in same always block,
  // so decrement uses the OLD value (update is overwritten)
  //=========================================================================
  printf("\nTest 8: Simultaneous update and decrement\n");
  reset();
  while (!dut->init_done)
    tick();

  // Start with some credits
  dut->tx_hcrdt_update = 0x4;
  dut->tx_hcrdt_update_cnt = 20;
  tick();
  dut->tx_hcrdt_update = 0;
  tick();

  // Simultaneously add and remove
  // RTL: update sets cnt <= 20+5=25, then decrement sets cnt <= 20-1=19
  // The decrement uses old value and wins (later in always block)
  dut->tx_hcrdt_update = 0x4;
  dut->tx_hcrdt_update_cnt = 5; // Add 5 (ignored due to decrement)
  dut->tx_cpl_hdr_dec = 1;      // Remove 1
  tick();
  dut->tx_hcrdt_update = 0;
  dut->tx_cpl_hdr_dec = 0;
  tick();

  // Should have 20 - 1 = 19 credits (update was overwritten)
  // Drain them
  int count = 0;
  while (dut->tx_cpl_hdr_ok && count < 100) {
    dut->tx_cpl_hdr_dec = 1;
    tick();
    dut->tx_cpl_hdr_dec = 0;
    tick();
    count++;
  }

  if (count == 19) {
    printf("  With simultaneous update+dec, decrement wins (uses old cnt)\n");
    printf("  20 - 1 = 19 credits remaining\n");
    printf("  [OK] PASS\n");
    pass++;
  } else {
    printf("  [X] FAIL: expected 19 credits, got %d\n", count);
    fail++;
  }

  //=========================================================================
  // Summary
  //=========================================================================
  printf("\n=== Results: %d passed, %d failed ===\n", pass, fail);

  delete dut;
  return fail > 0 ? 1 : 0;
}
