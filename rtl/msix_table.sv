//-----------------------------------------------------------------------------
// msix_table.sv - MSI-X Table + Pending Bit Array (PCIe Base Spec 6.8.2)
//
// BAR-mapped region (offsets relative to the region base, BAR0 0x8000):
//   0x000 + 16*n : Table entry n
//                    DW0 Message Address [31:0] (bits [1:0] read 0)
//                    DW1 Message Upper Address [63:32]
//                    DW2 Message Data
//                    DW3 Vector Control ([0] = Mask, resets to 1)
//   0x800        : PBA, QW0 bit n = pending bit of vector n (read-only)
//   other        : read 0, writes ignored
//
// Interrupt flow: a pulse on irq[n] sets pending[n]. While pending[n] is set
// and vector n is unmasked and has a non-zero address, one MSI-X message
// (posted MWr of Message Data to Message Address) is handed to the bridge;
// pending[n] clears when the bridge accepts it. A masked vector keeps its
// pending bit and fires once it is unmasked, as required by the spec.
//
// Not observed (the R-Tile configuration output interface is not enabled):
// MSI-X Enable and Function Mask from the capability's Message Control.
// The non-zero address check and the per-vector mask (reset = masked, set by
// Linux before MSI-X is disabled) keep stray messages from being sent.
//
// AXI-Lite slave, 64-bit, one outstanding read and write (same handshake as
// the other BAR slaves). 32-bit accesses use wstrb lanes: the bridge places a
// DW at offset +4 in wdata[63:32] with wstrb[7:4].
//-----------------------------------------------------------------------------
module msix_table
  import rtile_pkg::*;
#(
    parameter int NUM_VEC = 4
) (
    input logic clk,
    input logic rst_n,

    // AXI-Lite slave (BAR access)
    input  logic [11:0] s_axi_awaddr,
    input  logic        s_axi_awvalid,
    output logic        s_axi_awready,
    input  logic [63:0] s_axi_wdata,
    input  logic [ 7:0] s_axi_wstrb,
    input  logic        s_axi_wvalid,
    output logic        s_axi_wready,
    output logic [ 1:0] s_axi_bresp,
    output logic        s_axi_bvalid,
    input  logic        s_axi_bready,
    input  logic [11:0] s_axi_araddr,
    input  logic        s_axi_arvalid,
    output logic        s_axi_arready,
    output logic [63:0] s_axi_rdata,
    output logic [ 1:0] s_axi_rresp,
    output logic        s_axi_rvalid,
    input  logic        s_axi_rready,

    // Interrupt requests (one-cycle pulses)
    input logic [NUM_VEC-1:0] irq,

    // MSI-X message to the bridge (held until msix_ready)
    output logic        msix_valid,
    input  logic        msix_ready,
    output logic [63:0] msix_addr,
    output logic [31:0] msix_data,

    // Status (for debug/visibility)
    output logic [NUM_VEC-1:0] pending
);

  localparam int VW = (NUM_VEC > 1) ? $clog2(NUM_VEC) : 1;
  localparam logic [11:0] PbaOffset = 12'h800;

  //=========================================================================
  // Table storage
  //=========================================================================
  logic [31:0] addr_lo[NUM_VEC];
  logic [31:0] addr_hi[NUM_VEC];
  logic [31:0] data   [NUM_VEC];
  // Unmasked vectors (Vector Control Mask = !unmasked). Kept as a packed
  // "enable" vector so the send condition needs no negation: Verilator
  // turns !bit[v] of a 1-bit array into a shifted ~int (undefined behaviour
  // in C++, miscompiled by GCC 8 at -O2).
  logic [NUM_VEC-1:0] unmasked;

  // Byte-lane merge of one DW
  function automatic logic [31:0] merge_dw(logic [31:0] old, logic [31:0] wd, logic [3:0] be);
    logic [31:0] r;
    for (int b = 0; b < 4; b++) r[b*8+:8] = be[b] ? wd[b*8+:8] : old[b*8+:8];
    return r;
  endfunction

  wire          wr_in_table = s_axi_awaddr < 12'(NUM_VEC * 16);
  wire [VW-1:0] wr_vec = s_axi_awaddr[4+:VW];
  wire          wr_qw = s_axi_awaddr[3];
  wire          wr_fire = s_axi_awvalid && s_axi_wvalid && s_axi_awready;

  //=========================================================================
  // Write channel
  //=========================================================================
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      for (int v = 0; v < NUM_VEC; v++) begin
        addr_lo[v] <= '0;
        addr_hi[v] <= '0;
        data[v]    <= '0;
        unmasked[v] <= 1'b0;  // Vector Control Mask resets to 1
      end
      s_axi_awready <= 1'b1;
      s_axi_wready  <= 1'b1;
      s_axi_bvalid  <= 1'b0;
      s_axi_bresp   <= AXI_OKAY;
    end else begin
      if (wr_fire) begin
        if (wr_in_table) begin
          if (!wr_qw) begin
            // QW0: DW0 Message Address (DW aligned), DW1 Upper Address
            addr_lo[wr_vec] <= merge_dw(
                addr_lo[wr_vec], s_axi_wdata[31:0], s_axi_wstrb[3:0]
            ) & 32'hFFFF_FFFC;
            addr_hi[wr_vec] <= merge_dw(addr_hi[wr_vec], s_axi_wdata[63:32], s_axi_wstrb[7:4]);
          end else begin
            // QW1: DW2 Message Data, DW3 Vector Control (only Mask is RW)
            data[wr_vec] <= merge_dw(data[wr_vec], s_axi_wdata[31:0], s_axi_wstrb[3:0]);
            if (s_axi_wstrb[4]) unmasked[wr_vec] <= s_axi_wdata[32] ? 1'b0 : 1'b1;
          end
        end
        s_axi_awready <= 1'b0;
        s_axi_wready  <= 1'b0;
        s_axi_bvalid  <= 1'b1;
      end

      if (s_axi_bvalid && s_axi_bready) begin
        s_axi_bvalid  <= 1'b0;
        s_axi_awready <= 1'b1;
        s_axi_wready  <= 1'b1;
      end
    end
  end

  //=========================================================================
  // Read channel
  //=========================================================================
  wire          rd_in_table = s_axi_araddr < 12'(NUM_VEC * 16);
  wire [VW-1:0] rd_vec = s_axi_araddr[4+:VW];

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      s_axi_arready <= 1'b1;
      s_axi_rvalid  <= 1'b0;
      s_axi_rresp   <= AXI_OKAY;
      s_axi_rdata   <= '0;
    end else begin
      if (s_axi_arvalid && s_axi_arready) begin
        if (rd_in_table) begin
          // QW0 = {Upper Address, Address}, QW1 = {Vector Control, Data}
          s_axi_rdata <= s_axi_araddr[3] ? {31'b0, (unmasked[rd_vec] ? 1'b0 : 1'b1), data[rd_vec]}
                                         : {addr_hi[rd_vec], addr_lo[rd_vec]};
        end else if (s_axi_araddr[11:3] == PbaOffset[11:3]) begin
          s_axi_rdata <= 64'(pending);
        end else begin
          s_axi_rdata <= '0;
        end
        s_axi_arready <= 1'b0;
        s_axi_rvalid  <= 1'b1;
      end

      if (s_axi_rvalid && s_axi_rready) begin
        s_axi_rvalid  <= 1'b0;
        s_axi_arready <= 1'b1;
      end
    end
  end

  //=========================================================================
  // Pending bits and message generation
  //=========================================================================
  logic [NUM_VEC-1:0] can_send;
  logic [NUM_VEC-1:0] addr_set;
  logic [     VW-1:0] sel_vec;
  logic               sel_any;
  logic [     VW-1:0] cur_vec;

  always_comb begin
    for (int v = 0; v < NUM_VEC; v++) addr_set[v] = |{addr_hi[v], addr_lo[v]};
    can_send = pending & unmasked & addr_set;
    // Lowest-numbered sendable vector first
    sel_any  = 1'b0;
    sel_vec  = '0;
    for (int v = NUM_VEC - 1; v >= 0; v--) begin
      if (can_send[v]) begin
        sel_any = 1'b1;
        sel_vec = VW'(v);
      end
    end
  end

  wire msg_accepted = msix_valid && msix_ready;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      pending    <= '0;
      msix_valid <= 1'b0;
      msix_addr  <= '0;
      msix_data  <= '0;
      cur_vec    <= '0;
    end else begin
      // Clear the bit of the message just accepted, then add new requests
      pending <= (pending & ~(msg_accepted ? (NUM_VEC'(1) << cur_vec) : '0)) | irq;

      if (msg_accepted) begin
        msix_valid <= 1'b0;
      end else if (!msix_valid && sel_any) begin
        msix_valid <= 1'b1;
        msix_addr  <= {addr_hi[sel_vec], addr_lo[sel_vec]};
        msix_data  <= data[sel_vec];
        cur_vec    <= sel_vec;
      end
    end
  end

endmodule
