//-----------------------------------------------------------------------------
// tx_rl_adapter.sv - TX readyLatency adapter and segment mapper for the R-Tile
//
// The R-Tile TX Avalon-ST sink has readyLatency = 3 (from the generated IP
// .sopcinfo): a beat may only be presented in cycle n+3 if tx_st_ready was
// high in cycle n. The core uses a plain valid/ready handshake (it holds valid
// until it sees ready), which would present illegal beats whenever the R-Tile
// deasserts ready.
//
//   core (valid/ready, RL 0) ─► [DEPTH-entry FIFO] ─► R-Tile (RL = 3)
//
// Core side : one whole TLP per handshake: header + up to 1024 bits (32 DW,
//             128 B) of payload. core_ready = FIFO not full.
// R-Tile side: the TLP is presented in one cycle on segments st0..st3
//             (UG-20316 4.3.1.4.1): header, SOP and hvalid on st0, data on
//             st0..stN with dvalid, EOP on the segment that holds the last
//             DW (N = ceil(len/8) - 1; st0 for TLPs without data). A TLP of
//             at most 128 B always fits one cycle starting on st0, so valid
//             can never drop between SOP and EOP. Presented in cycle k only
//             if ready(k-RL) was high.
//-----------------------------------------------------------------------------
module tx_rl_adapter #(
    parameter int RL    = 3,
    parameter int DEPTH = 4
) (
    input logic clk,
    input logic rst_n,

    // From core (one TLP per handshake)
    input  logic          core_hvalid,
    input  logic          core_dvalid,
    input  logic          core_sop,
    input  logic          core_eop,
    input  logic [ 127:0] core_hdr,
    input  logic [1023:0] core_data,
    output logic          core_ready,

    // To R-Tile segments 0..3
    input  logic                tx_ready,   // tx_st_ready from R-Tile
    output logic                tx_hvalid,  // st0 only
    output logic                tx_sop,     // st0 only
    output logic [127:0]        tx_hdr,     // st0 only
    output logic [  3:0]        tx_dvalid,  // per segment
    output logic [  3:0]        tx_eop,     // per segment
    output logic [  3:0][255:0] tx_data     // per segment
);

  // Entry: {nseg_data[2:0], data, hdr}; nseg_data = data segments (0..4)
  localparam int EW = 128 + 1024 + 3;
  localparam int AW = $clog2(DEPTH);

  initial begin
    if (RL < 2) $error("tx_rl_adapter: RL must be >= 2");
  end

  // Data segments of a TLP, from its header: ceil(Length / 8 DW), 0 without
  // data. Length is at most 32 DW here (core contract).
  function automatic logic [2:0] data_segs(input logic [127:0] h, input logic dv);
    logic [9:0] len;
    len = h[105:96];
    if (!dv || !h[126]) return 3'd0;  // no payload (Fmt[1] = 0)
    return 3'((len + 10'd7) >> 3);
  endfunction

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
    if (push) mem[wptr] <= {data_segs(core_hdr, core_dvalid), core_data, core_hdr};
  end

  wire [2:0] head_nseg = mem[rptr][EW-1-:3];

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      wptr <= '0;
      rptr <= '0;
      count <= '0;
      rdy_d <= '0;
      tx_hvalid <= 1'b0;
      tx_sop <= 1'b0;
      tx_dvalid <= '0;
      tx_eop <= '0;
    end else begin
      rdy_d <= (RL - 1)'({rdy_d, tx_ready});  // shift in, drop oldest
      if (push) wptr <= wptr + 1'b1;
      if (send) rptr <= rptr + 1'b1;
      count <= count + (AW + 1)'(push) - (AW + 1)'(send);

      tx_hvalid <= send;
      tx_sop <= send;
      for (int s = 0; s < 4; s++) begin
        tx_dvalid[s] <= send && (3'(s) < head_nseg);
        // EOP on the last data segment; st0 for a TLP without data
        tx_eop[s] <= send && ((head_nseg == 3'd0) ? (s == 0) : (3'(s) == head_nseg - 3'd1));
      end
    end
  end

  always_ff @(posedge clk) begin
    if (send) begin
      tx_hdr <= mem[rptr][127:0];
      for (int s = 0; s < 4; s++) tx_data[s] <= mem[rptr][128+s*256+:256];
    end
  end

endmodule
