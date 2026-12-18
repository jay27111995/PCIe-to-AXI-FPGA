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
// TX (HIP -> us): the HIP grants the link partner's credits (UG-20316
//   4.3.1.2, 4.3.1.2.5): per type it asserts *_init, we ack, it sends
//   *_update with packed counts during init (one update with count 0 =
//   infinite) and drops *_init; later updates return credits. A TLP may only
//   be started with one header credit and ceil(len/16 B) data credits of its
//   type (P: MWr, MSI-X; NP: MRd; CPL: CplD). tx_*_ok / tx_d_avail tell the TX
//   arbiter, tx_use consumes. Until init has finished for a type its TLPs are
//   allowed (and counted in tx_early): blocking them would also block BAR
//   read completions if the HIP never ran TX credit init.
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

    // TX credit check (to the TX arbiter), per type [CRDT_P, CRDT_NP, CRDT_CPL]
    output logic [2:0]       tx_h_ok,      // a header credit (or infinite / no init yet)
    output logic [2:0]       tx_d_inf,     // data credits infinite (or no init yet)
    output logic [2:0][15:0] tx_d_avail,   // data credits held (finite)
    input  logic             tx_use,       // a TLP is started (pulse)
    input  logic [1:0]       tx_use_type,  // its type
    input  logic [5:0]       tx_use_d,     // its data credits (0..32)

    // Status (debug registers, see tx_status below)
    output logic [127:0] tx_status,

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
  // TX credit tracking, per type: header [t] and data [t]
  //-------------------------------------------------------------------------
  logic [2:0] h_seen, d_seen;  // init observed high
  logic [2:0] h_tdone, d_tdone;  // init finished (high -> low)
  logic [2:0] h_inf, d_inf;  // infinite (update with count 0 during init)
  logic [2:0][11:0] h_cnt;
  logic [2:0][15:0] d_cnt;
  logic [15:0] early;  // TLPs started before their type's init finished

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      tx_hcrdt_init_ack <= '0;
      tx_dcrdt_init_ack <= '0;
      h_seen <= '0;
      d_seen <= '0;
      h_tdone <= '0;
      d_tdone <= '0;
      h_inf <= '0;
      d_inf <= '0;
      h_cnt <= '0;
      d_cnt <= '0;
      early <= '0;
    end else begin
      tx_hcrdt_init_ack <= tx_hcrdt_init;
      tx_dcrdt_init_ack <= tx_dcrdt_init;
      for (int t = 0; t < 3; t++) begin
        logic [11:0] hn;
        logic [15:0] dn;
        // Header credits (init high again after it finished = re-init,
        // UG-20316 4.3.1.2.2: start over for this type)
        hn = h_cnt[t];
        if (tx_hcrdt_init[t]) h_seen[t] <= 1'b1;
        if (h_seen[t] && !tx_hcrdt_init[t]) h_tdone[t] <= 1'b1;
        if (tx_hcrdt_init[t] && h_tdone[t]) begin
          h_tdone[t] <= 1'b0;
          h_inf[t]   <= 1'b0;
          hn = '0;
        end
        if (tx_hcrdt_init[t] && tx_hcrdt_update[t] && tx_hcrdt_update_cnt[t*2+:2] == 2'd0)
          h_inf[t] <= 1'b1;
        if (tx_hcrdt_update[t]) hn = hn + 12'(tx_hcrdt_update_cnt[t*2+:2]);
        if (tx_use && tx_use_type == 2'(t) && hn != 0) hn = hn - 12'd1;
        h_cnt[t] <= hn;
        // Data credits
        dn = d_cnt[t];
        if (tx_dcrdt_init[t]) d_seen[t] <= 1'b1;
        if (d_seen[t] && !tx_dcrdt_init[t]) d_tdone[t] <= 1'b1;
        if (tx_dcrdt_init[t] && d_tdone[t]) begin
          d_tdone[t] <= 1'b0;
          d_inf[t]   <= 1'b0;
          dn = '0;
        end
        if (tx_dcrdt_init[t] && tx_dcrdt_update[t] && tx_dcrdt_update_cnt[t*4+:4] == 4'd0)
          d_inf[t] <= 1'b1;
        if (tx_dcrdt_update[t]) dn = dn + 16'(tx_dcrdt_update_cnt[t*4+:4]);
        if (tx_use && tx_use_type == 2'(t)) dn = (dn >= 16'(tx_use_d)) ? dn - 16'(tx_use_d) : 16'd0;
        d_cnt[t] <= dn;
      end
      if (tx_use && !(h_tdone[tx_use_type] && d_tdone[tx_use_type]) && early != 16'hFFFF)
        early <= early + 16'd1;
    end
  end

  for (genvar t = 0; t < 3; t++) begin : g_tx_ok
    // Before init has finished: allow (see header); then infinite or held
    assign tx_h_ok[t] = !h_tdone[t] || h_inf[t] || (h_cnt[t] != 12'd0);
    assign tx_d_inf[t] = !d_tdone[t] || d_inf[t];
    assign tx_d_avail[t] = d_cnt[t];
  end

  // Status word 0, per type t at bits [t*20 +: 20]:
  //   {done_h, done_d, inf_h, inf_d, h_cnt (6 bits, saturated),
  //    d_cnt (10 bits, saturated)}; word 1 [15:0] = tx_early
  for (genvar t = 0; t < 3; t++) begin : g_status
    assign tx_status[t*20+:20] = {
      h_tdone[t],
      d_tdone[t],
      h_inf[t],
      d_inf[t],
      (h_cnt[t][11:6] == 6'd0) ? h_cnt[t][5:0] : 6'h3F,
      (d_cnt[t][15:10] == 6'd0) ? d_cnt[t][9:0] : 10'h3FF
    };
  end
  assign tx_status[63:60]  = 4'h0;
  assign tx_status[79:64]  = early;
  assign tx_status[127:80] = '0;

endmodule
