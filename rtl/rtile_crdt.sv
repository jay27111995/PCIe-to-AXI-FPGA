//-----------------------------------------------------------------------------
// rtile_crdt.sv - Credit manager for R-Tile
//
// RX (we -> HIP): follows Intel's R-Tile example application (altpcied_hwtcl):
//   per credit type (P, NP, CPL):
//     1. assert *_init[i] and hold it until the HIP returns *_init_ack[i]
//     2. advertise the initial credits with *_update[i]; counts are PACKED per
//        type: hcrdt_update_cnt[i*2 +: 2], dcrdt_update_cnt[i*4 +: 4]
//     3. deassert *_init[i]
//   We advertise 0 initial credits = INFINITE, exactly like Intel's example
//   (total_rx_*crdt = 0). RX flow control is then done with rx_st_ready
//   (readyLatency 27), which rx_seg_fifo handles losslessly.
//
//   History: the previous version asserted init without waiting for the ack,
//   sent 16 updates of 63 / 4095 (treating the counts as one number) and never
//   returned credits. The HIP saw a FINITE grant (~96 per type on hardware), so
//   the 97th host read after any reset was never delivered (completion
//   timeout, see hardware test of build 0x18).
//
// TX (HIP -> us): ack init, track CPL credits (packed counts). Informational.
//-----------------------------------------------------------------------------
module rtile_crdt
  import rtile_pkg::*;
(
    input logic clk,
    input logic rst_n,

    // RX credits (we -> HIP)
    output logic [ 2:0] rx_hcrdt_init,
    input  logic [ 2:0] rx_hcrdt_init_ack,
    output logic [ 2:0] rx_hcrdt_update,
    output logic [ 5:0] rx_hcrdt_update_cnt,
    output logic [ 2:0] rx_dcrdt_init,
    input  logic [ 2:0] rx_dcrdt_init_ack,
    output logic [ 2:0] rx_dcrdt_update,
    output logic [11:0] rx_dcrdt_update_cnt,

    // TX credits (HIP -> us)
    input  logic [ 2:0] tx_hcrdt_init,
    output logic [ 2:0] tx_hcrdt_init_ack,
    input  logic [ 2:0] tx_hcrdt_update,
    input  logic [ 5:0] tx_hcrdt_update_cnt,
    input  logic [ 2:0] tx_dcrdt_init,
    output logic [ 2:0] tx_dcrdt_init_ack,
    input  logic [ 2:0] tx_dcrdt_update,
    input  logic [11:0] tx_dcrdt_update_cnt,

    // TX credit check (to TX arbiter)
    output logic        tx_cpl_hdr_ok,    // Have CPL header credit
    output logic        tx_cpl_data_ok,   // Have CPL data credits
    input  logic        tx_cpl_hdr_dec,   // Decrement header
    input  logic        tx_cpl_data_dec,  // Decrement data
    input  logic [11:0] tx_cpl_data_amt,  // Data credits to decrement

    output logic init_done  // RX credit init finished for all types
);

  //-------------------------------------------------------------------------
  // RX credit init, independently per type for header and data credits
  //-------------------------------------------------------------------------
  logic [2:0] h_acked, d_acked;  // init acknowledged by HIP
  logic [2:0] h_done, d_done;  // initial (infinite) credits advertised

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      rx_hcrdt_init <= '0;
      rx_dcrdt_init <= '0;
      rx_hcrdt_update <= '0;
      rx_dcrdt_update <= '0;
      h_acked <= '0;
      d_acked <= '0;
      h_done <= '0;
      d_done <= '0;
    end else begin
      for (int i = 0; i < 3; i++) begin
        // Header credits
        rx_hcrdt_update[i] <= 1'b0;
        if (!h_acked[i]) begin
          rx_hcrdt_init[i] <= 1'b1;
          if (rx_hcrdt_init[i] && rx_hcrdt_init_ack[i]) h_acked[i] <= 1'b1;
        end else if (!h_done[i]) begin
          rx_hcrdt_update[i] <= 1'b1;  // advertise 0 = infinite
          h_done[i] <= 1'b1;
        end else begin
          rx_hcrdt_init[i] <= 1'b0;
        end

        // Data credits
        rx_dcrdt_update[i] <= 1'b0;
        if (!d_acked[i]) begin
          rx_dcrdt_init[i] <= 1'b1;
          if (rx_dcrdt_init[i] && rx_dcrdt_init_ack[i]) d_acked[i] <= 1'b1;
        end else if (!d_done[i]) begin
          rx_dcrdt_update[i] <= 1'b1;  // advertise 0 = infinite
          d_done[i] <= 1'b1;
        end else begin
          rx_dcrdt_init[i] <= 1'b0;
        end
      end
    end
  end

  // Packed per-type counts; all zero = infinite credits
  assign rx_hcrdt_update_cnt = '0;
  assign rx_dcrdt_update_cnt = '0;
  assign init_done = (&h_done) && (&d_done) && (rx_hcrdt_init == '0) && (rx_dcrdt_init == '0);

  //-------------------------------------------------------------------------
  // TX Credit Tracking
  //-------------------------------------------------------------------------
  logic [15:0] tx_cpl_hdr_cnt;
  logic [19:0] tx_cpl_data_cnt;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      tx_hcrdt_init_ack <= 0;
      tx_dcrdt_init_ack <= 0;
      tx_cpl_hdr_cnt <= 0;
      tx_cpl_data_cnt <= 0;
    end else begin
      tx_hcrdt_init_ack <= tx_hcrdt_init;
      tx_dcrdt_init_ack <= tx_dcrdt_init;

      // Accumulate from updates
      // Counts are packed per type: hdr [i*2 +: 2], data [i*4 +: 4]
      if (tx_hcrdt_update[CRDT_CPL])
        tx_cpl_hdr_cnt <= tx_cpl_hdr_cnt + 16'(tx_hcrdt_update_cnt[CRDT_CPL*2+:2]);
      if (tx_dcrdt_update[CRDT_CPL])
        tx_cpl_data_cnt <= tx_cpl_data_cnt + 20'(tx_dcrdt_update_cnt[CRDT_CPL*4+:4]);

      // Decrement when TX uses credits
      if (tx_cpl_hdr_dec && tx_cpl_hdr_cnt > 0) tx_cpl_hdr_cnt <= tx_cpl_hdr_cnt - 1;
      if (tx_cpl_data_dec && tx_cpl_data_cnt >= {8'b0, tx_cpl_data_amt})
        tx_cpl_data_cnt <= tx_cpl_data_cnt - {8'b0, tx_cpl_data_amt};
    end
  end

  assign tx_cpl_hdr_ok  = (tx_cpl_hdr_cnt > 0);
  assign tx_cpl_data_ok = (tx_cpl_data_cnt > 0);

endmodule
