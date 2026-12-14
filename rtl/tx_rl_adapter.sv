//-----------------------------------------------------------------------------
// tx_rl_adapter.sv - TX readyLatency adapter for the R-Tile
//
// The R-Tile TX Avalon-ST sink has readyLatency = 3 (from the generated IP
// .sopcinfo): a beat may only be presented in cycle n+3 if tx_st_ready was
// high in cycle n. The core uses a plain valid/ready handshake (it holds valid
// until it sees ready), which would present illegal beats whenever the R-Tile
// deasserts ready.
//
//   core (valid/ready, RL 0) ─► [DEPTH-entry FIFO] ─► R-Tile (RL = 3)
//
// Core side : push when core_valid && core_ready. core_ready = FIFO not full.
// R-Tile side: present the FIFO head in cycle k only if ready(k-RL) was high.
// Single-cycle TLPs only (sop & eop in the same beat), as produced by the core.
//-----------------------------------------------------------------------------
module tx_rl_adapter #(
    parameter int RL    = 3,
    parameter int DEPTH = 4
) (
    input logic clk,
    input logic rst_n,

    // From core
    input  logic         core_hvalid,
    input  logic         core_dvalid,
    input  logic         core_sop,
    input  logic         core_eop,
    input  logic [127:0] core_hdr,
    input  logic [255:0] core_data,
    output logic         core_ready,

    // To R-Tile segment 0
    input  logic         tx_ready,   // tx_st_ready from R-Tile
    output logic         tx_hvalid,
    output logic         tx_dvalid,
    output logic         tx_sop,
    output logic         tx_eop,
    output logic [127:0] tx_hdr,
    output logic [255:0] tx_data
);

  localparam int EW = 128 + 256 + 1;  // hdr, data, dvalid (sop/eop implied)
  localparam int AW = $clog2(DEPTH);

  initial begin
    if (RL < 2) $error("tx_rl_adapter: RL must be >= 2");
  end

  logic [EW-1:0] mem[DEPTH];
  logic [AW-1:0] wptr, rptr;
  logic [AW:0] count;

  // ready history: rdy_d[i] = tx_ready (i+1) cycles before the current cycle
  logic [RL-2:0] rdy_d;

  wire push = core_hvalid && core_ready;
  // At this edge we decide what is presented in the next cycle k = c+1,
  // where c is the current cycle. Legal only if ready was high in cycle
  // k-RL = c+1-RL, which is rdy_d[RL-2].
  wire send = (count != '0) && rdy_d[RL-2];

  assign core_ready = (count != (AW + 1)'(DEPTH));

  always_ff @(posedge clk) begin
    if (push) mem[wptr] <= {core_dvalid, core_data, core_hdr};
  end

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      wptr <= '0;
      rptr <= '0;
      count <= '0;
      rdy_d <= '0;
      tx_hvalid <= 1'b0;
      tx_dvalid <= 1'b0;
      tx_sop <= 1'b0;
      tx_eop <= 1'b0;
    end else begin
      rdy_d <= (RL - 1)'({rdy_d, tx_ready});  // shift in, drop oldest
      if (push) wptr <= wptr + 1'b1;
      if (send) rptr <= rptr + 1'b1;
      count <= count + (AW + 1)'(push) - (AW + 1)'(send);

      tx_hvalid <= send;
      tx_sop <= send;
      tx_eop <= send;
      tx_dvalid <= send && mem[rptr][EW-1];
    end
  end

  always_ff @(posedge clk) begin
    if (send) begin
      tx_hdr  <= mem[rptr][127:0];
      tx_data <= mem[rptr][383:128];
    end
  end

endmodule
