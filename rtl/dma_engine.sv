//-----------------------------------------------------------------------------
// dma_engine_burst.sv - DMA controller with burst support
//
// Moves `length` bytes (1 .. 4096, byte-exact) between host memory and the
// local RAM in chunks of up to burst_len beats (8 B each, default 64 =
// 512 B). Each chunk is one host request (one MRd / MWr TLP of up to 512 B)
// and one local AXI burst. A chunk never crosses a 4 KB host address
// boundary (PCIe 6.0 2.2.7); with ctrl.align64 a chunk that starts inside a
// 64 B block ends on the block boundary, so later chunks cover whole lines.
// Partial first/last beats use AXI write strobes (bytes outside the range
// are not written). host_addr and local_addr must have the same byte offset
// within 8 bytes (addr[2:0]); otherwise the transfer is refused with
// status.error (and completes as an error, see below).
//
// Register Map (AXI slave):
//   0x00: ctrl       - [0]=start, [1]=dir (0=H2C, 1=C2H), [2]=irq_en,
//                      [3]=wb_en (completion write-back), [4]=align64
//   0x08: status     - [0]=busy, [1]=done, [2]=error (last start refused:
//                      host_addr[2:0] != local_addr[2:0])
//   0x10: host_addr  - 64-bit host memory address
//   0x18: local_addr - 32-bit local RAM address
//   0x20: length     - bytes to transfer
//   0x28: burst_len  - chunk size in beats (1-64, default 64 = 512 B)
//   0x30: wb_addr    - 64-bit host address of the completion record
//   0x38: wb_seq     - completed transfers (read-only, wraps)
//
// Completion: when a transfer's data is done and wb_en is set, an 8-byte
// record {seq[31:0], 29'b0, error, dir, 1'b1} (seq = wb_seq after this
// transfer)
// is written to wb_addr through the host write port, i.e. behind the C2H
// data MWrs (posted ordering). status.done and the MSI-X request (irq_en)
// follow the record. busy stays set until the record is handed to the
// bridge. With wb_en clear, done/irq timing is as before.
//-----------------------------------------------------------------------------
module dma_engine
  import rtile_pkg::*;
#(
    parameter int DEFAULT_BURST_LEN = 64  // 64 beats = 512 bytes = one TLP
) (
    input logic clk,
    input logic rst_n,

    // AXI Slave - config registers (unchanged interface)
    input  logic [31:0] s_axi_awaddr,
    input  logic        s_axi_awvalid,
    output logic        s_axi_awready,
    input  logic [63:0] s_axi_wdata,
    input  logic [ 7:0] s_axi_wstrb,
    input  logic        s_axi_wvalid,
    output logic        s_axi_wready,
    output logic [ 1:0] s_axi_bresp,
    output logic        s_axi_bvalid,
    input  logic        s_axi_bready,
    input  logic [31:0] s_axi_araddr,
    input  logic        s_axi_arvalid,
    output logic        s_axi_arready,
    output logic [63:0] s_axi_rdata,
    output logic [ 1:0] s_axi_rresp,
    output logic        s_axi_rvalid,
    input  logic        s_axi_rready,

    // AXI4 Master - local RAM (with burst support)
    output logic [31:0] m_local_awaddr,
    output logic [ 7:0] m_local_awlen,
    output logic [ 2:0] m_local_awsize,
    output logic [ 1:0] m_local_awburst,
    output logic        m_local_awvalid,
    input  logic        m_local_awready,
    output logic [63:0] m_local_wdata,
    output logic [ 7:0] m_local_wstrb,
    output logic        m_local_wlast,
    output logic        m_local_wvalid,
    input  logic        m_local_wready,
    input  logic [ 1:0] m_local_bresp,
    input  logic        m_local_bvalid,
    output logic        m_local_bready,
    output logic [31:0] m_local_araddr,
    output logic [ 7:0] m_local_arlen,
    output logic [ 2:0] m_local_arsize,
    output logic [ 1:0] m_local_arburst,
    output logic        m_local_arvalid,
    input  logic        m_local_arready,
    input  logic [63:0] m_local_rdata,
    input  logic [ 1:0] m_local_rresp,
    input  logic        m_local_rlast,
    input  logic        m_local_rvalid,
    output logic        m_local_rready,

    // AXI4 Master - host memory (with burst support)
    output logic [63:0] m_host_awaddr,
    output logic [ 7:0] m_host_awlen,
    output logic [ 2:0] m_host_awsize,
    output logic [ 1:0] m_host_awburst,
    output logic        m_host_awvalid,
    input  logic        m_host_awready,
    output logic [63:0] m_host_wdata,
    output logic [ 7:0] m_host_wstrb,
    output logic        m_host_wlast,
    output logic        m_host_wvalid,
    input  logic        m_host_wready,
    input  logic [ 1:0] m_host_bresp,
    input  logic        m_host_bvalid,
    output logic        m_host_bready,
    output logic [63:0] m_host_araddr,
    output logic [ 7:0] m_host_arlen,
    output logic [ 2:0] m_host_arsize,
    output logic [ 1:0] m_host_arburst,
    output logic        m_host_arvalid,
    input  logic        m_host_arready,
    input  logic [63:0] m_host_rdata,
    input  logic [ 1:0] m_host_rresp,
    input  logic        m_host_rlast,
    input  logic        m_host_rvalid,
    output logic        m_host_rready,

    // Interrupt request
    output logic irq_req,

    // TX credit status from the bridge (read-only registers 0x40 / 0x48)
    input logic [127:0] tx_crdt_status
);

  //=========================================================================
  // Config Registers
  //=========================================================================
  logic [31:0] ctrl_reg, status_reg;
  logic [63:0] host_addr;
  logic [31:0] local_addr, length_reg;
  logic [7:0]  burst_len_reg;  // Configurable burst length
  logic [63:0] wb_addr;  // Completion record address
  logic [31:0] wb_seq;  // Completed transfers

  wire start = ctrl_reg[0];
  wire dir = ctrl_reg[1];     // 0=H2C, 1=C2H
  wire irq_en = ctrl_reg[2];
  wire wb_en = ctrl_reg[3];
  wire align64 = ctrl_reg[4];

  // Refused start: host and local byte offsets differ (no byte shifter)
  wire misaligned = host_addr[2:0] != local_addr[2:0];
  wire go = start && (length_reg != 0) && !busy;
  logic err_done;  // refused start: completes as an error (pulse)
  logic err_latch;  // status.error

  // Engine status
  logic h2c_busy, h2c_done;
  logic c2h_busy, c2h_done;
  wire eng_done = h2c_done | c2h_done | err_done;  // data moved / refused (pulse)

  // Completion write-back state (see header)
  typedef enum logic [1:0] {
    CPL_IDLE,
    CPL_AW,
    CPL_W,
    CPL_B
  } cpl_state_e;
  cpl_state_e cpl_state;
  logic       cpl_wb_done;  // record handed to the bridge (pulse)

  wire        busy = h2c_busy | c2h_busy | (cpl_state != CPL_IDLE);
  // Transfer complete: data, plus the record when wb_en is set
  wire        done = (eng_done && !wb_en) || cpl_wb_done;

  // Latch done status
  logic       done_latch;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      done_latch <= 0;
    end else begin
      if (done && !done_latch) done_latch <= 1;
      else if (s_axi_arvalid && s_axi_arready && s_axi_araddr[7:0] == 8'h08) done_latch <= 0;
    end
  end

  always_comb begin
    status_reg = {29'b0, err_latch, done_latch, busy};
  end

  // Register write
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      ctrl_reg <= 0;
      host_addr <= 0;
      local_addr <= 0;
      length_reg <= 0;
      burst_len_reg <= 8'(DEFAULT_BURST_LEN);
      wb_addr <= 0;
      s_axi_awready <= 1;
      s_axi_wready <= 1;
      s_axi_bvalid <= 0;
      s_axi_bresp <= AXI_OKAY;
    end else begin
      if (start && !busy) ctrl_reg[0] <= 0;

      if (s_axi_awvalid && s_axi_wvalid && s_axi_awready) begin
        case (s_axi_awaddr[7:0])
          8'h00: ctrl_reg <= s_axi_wdata[31:0];
          8'h10: host_addr <= s_axi_wdata;
          8'h18: local_addr <= s_axi_wdata[31:0];
          8'h20: length_reg <= s_axi_wdata[31:0];
          8'h28:
          burst_len_reg <= (s_axi_wdata[7:0] == 0) ? 8'd1 :
                                            (s_axi_wdata[7:0] > 64) ? 8'd64 : s_axi_wdata[7:0];
          8'h30: wb_addr <= s_axi_wdata;
          default: ;
        endcase
        s_axi_awready <= 0;
        s_axi_wready  <= 0;
        s_axi_bvalid  <= 1;
      end

      if (s_axi_bvalid && s_axi_bready) begin
        s_axi_bvalid  <= 0;
        s_axi_awready <= 1;
        s_axi_wready  <= 1;
      end
    end
  end

  // Register read
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      s_axi_arready <= 1;
      s_axi_rvalid  <= 0;
      s_axi_rresp   <= AXI_OKAY;
      s_axi_rdata   <= 0;
    end else begin
      if (s_axi_arvalid && s_axi_arready) begin
        case (s_axi_araddr[7:0])
          8'h00:   s_axi_rdata <= {32'b0, ctrl_reg};
          8'h08:   s_axi_rdata <= {32'b0, status_reg};
          8'h10:   s_axi_rdata <= host_addr;
          8'h18:   s_axi_rdata <= {32'b0, local_addr};
          8'h20:   s_axi_rdata <= {32'b0, length_reg};
          8'h28:   s_axi_rdata <= {56'b0, burst_len_reg};
          8'h30:   s_axi_rdata <= wb_addr;
          8'h38:   s_axi_rdata <= {32'b0, wb_seq};
          8'h40:   s_axi_rdata <= tx_crdt_status[63:0];  // TX credits per type
          8'h48:   s_axi_rdata <= tx_crdt_status[127:64];  // TLPs before credit init
          default: s_axi_rdata <= 64'hDEAD_DEAD;
        endcase
        s_axi_arready <= 0;
        s_axi_rvalid  <= 1;
      end

      if (s_axi_rvalid && s_axi_rready) begin
        s_axi_rvalid  <= 0;
        s_axi_arready <= 1;
      end
    end
  end

  // Refused start (see header): one-cycle completion with error set
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      err_done  <= 1'b0;
      err_latch <= 1'b0;
    end else begin
      err_done <= go && misaligned;
      if (go) err_latch <= misaligned;
    end
  end

  //=========================================================================
  // Completion write-back: one 8-byte AXI write on the host port after the
  // data. Same AW-then-W sequence as dma_c2h (the bridge registers AW first).
  //=========================================================================
  logic [63:0] wb_awaddr, wb_wdata;
  logic wb_awvalid, wb_wvalid, wb_bready;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      cpl_state   <= CPL_IDLE;
      cpl_wb_done <= 1'b0;
      wb_awaddr   <= 0;
      wb_wdata    <= 0;
      wb_awvalid  <= 1'b0;
      wb_wvalid   <= 1'b0;
      wb_bready   <= 1'b0;
      wb_seq      <= 0;
    end else begin
      cpl_wb_done <= 1'b0;
      // Count at data completion, when the record value is fixed, so wb_seq
      // is never behind a record the host can already see
      if (eng_done) wb_seq <= wb_seq + 1;

      case (cpl_state)
        CPL_IDLE: begin
          if (eng_done && wb_en) begin
            wb_awaddr  <= wb_addr;
            wb_wdata   <= {wb_seq + 32'd1, 29'b0, err_latch, dir, 1'b1};
            wb_awvalid <= 1'b1;
            cpl_state  <= CPL_AW;
          end
        end
        CPL_AW: begin
          if (m_host_awready) begin
            wb_awvalid <= 1'b0;
            wb_wvalid  <= 1'b1;
            cpl_state  <= CPL_W;
          end
        end
        CPL_W: begin
          if (m_host_wready) begin
            wb_wvalid <= 1'b0;
            wb_bready <= 1'b1;
            cpl_state <= CPL_B;
          end
        end
        CPL_B: begin
          if (m_host_bvalid) begin
            wb_bready   <= 1'b0;
            cpl_wb_done <= 1'b1;
            cpl_state   <= CPL_IDLE;
          end
        end
        default: cpl_state <= CPL_IDLE;
      endcase
    end
  end

  // Host write port: C2H engine, or the record write while it is in flight
  // (the engines are idle then: busy blocks a new start)
  logic [63:0] c2h_awaddr, c2h_wdata;
  logic [7:0] c2h_awlen, c2h_wstrb;
  logic [2:0] c2h_awsize;
  logic [1:0] c2h_awburst;
  logic c2h_awvalid, c2h_wlast, c2h_wvalid, c2h_bready;
  wire wb_sel = (cpl_state != CPL_IDLE);

  assign m_host_awaddr  = wb_sel ? wb_awaddr : c2h_awaddr;
  assign m_host_awlen   = wb_sel ? 8'd0 : c2h_awlen;
  assign m_host_awsize  = wb_sel ? 3'd3 : c2h_awsize;
  assign m_host_awburst = wb_sel ? 2'b01 : c2h_awburst;
  assign m_host_awvalid = wb_sel ? wb_awvalid : c2h_awvalid;
  assign m_host_wdata   = wb_sel ? wb_wdata : c2h_wdata;
  assign m_host_wstrb   = wb_sel ? 8'hFF : c2h_wstrb;
  assign m_host_wlast   = wb_sel ? 1'b1 : c2h_wlast;
  assign m_host_wvalid  = wb_sel ? wb_wvalid : c2h_wvalid;
  assign m_host_bready  = wb_sel ? wb_bready : c2h_bready;

  //=========================================================================
  // Interrupt Request
  //=========================================================================
  logic done_r;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      irq_req <= 0;
      done_r  <= 0;
    end else begin
      done_r  <= done;
      irq_req <= done && !done_r && irq_en;
    end
  end

  //=========================================================================
  // H2C Engine with Burst Support
  //=========================================================================
  dma_h2c u_h2c (
      .clk,
      .rst_n,
      .start(go && !dir && !misaligned),
      .host_addr,
      .local_addr,
      .length(length_reg),
      .burst_len(burst_len_reg),
      .align64,
      .busy(h2c_busy),
      .done(h2c_done),
      // Host read (AXI4)
      .m_host_araddr,
      .m_host_arlen,
      .m_host_arsize,
      .m_host_arburst,
      .m_host_arvalid,
      .m_host_arready,
      .m_host_rdata,
      .m_host_rresp,
      .m_host_rlast,
      .m_host_rvalid,
      .m_host_rready,
      // Local write (AXI4)
      .m_local_awaddr,
      .m_local_awlen,
      .m_local_awsize,
      .m_local_awburst,
      .m_local_awvalid,
      .m_local_awready,
      .m_local_wdata,
      .m_local_wstrb,
      .m_local_wlast,
      .m_local_wvalid,
      .m_local_wready,
      .m_local_bresp,
      .m_local_bvalid,
      .m_local_bready
  );

  //=========================================================================
  // C2H Engine with Burst Support
  //=========================================================================
  dma_c2h u_c2h (
      .clk,
      .rst_n,
      .start(go && dir && !misaligned),
      .host_addr,
      .local_addr,
      .length(length_reg),
      .burst_len(burst_len_reg),
      .align64,
      .busy(c2h_busy),
      .done(c2h_done),
      // Local read (AXI4)
      .m_local_araddr,
      .m_local_arlen,
      .m_local_arsize,
      .m_local_arburst,
      .m_local_arvalid,
      .m_local_arready,
      .m_local_rdata,
      .m_local_rresp,
      .m_local_rlast,
      .m_local_rvalid,
      .m_local_rready,
      // Host write (AXI4), muxed with the completion write-back
      .m_host_awaddr(c2h_awaddr),
      .m_host_awlen(c2h_awlen),
      .m_host_awsize(c2h_awsize),
      .m_host_awburst(c2h_awburst),
      .m_host_awvalid(c2h_awvalid),
      .m_host_awready(m_host_awready && !wb_sel),
      .m_host_wdata(c2h_wdata),
      .m_host_wstrb(c2h_wstrb),
      .m_host_wlast(c2h_wlast),
      .m_host_wvalid(c2h_wvalid),
      .m_host_wready(m_host_wready && !wb_sel),
      .m_host_bresp,
      .m_host_bvalid(m_host_bvalid && !wb_sel),
      .m_host_bready(c2h_bready)
  );

endmodule

//=============================================================================
// Chunk planning shared by both engines
//
// beats_total = (addr[2:0] + length + 7) / 8 (8-byte beats from the 8-byte
// aligned start); first beat strobe 0xFF << addr[2:0]; last beat strobe
// covers bytes up to (addr[2:0] + length - 1) mod 8.
// chunk = min(burst_len, beats left, beats to the next 4 KB host boundary,
//             align64 && not 64 B aligned ? beats to the next 64 B boundary)
//=============================================================================
module dma_chunk (
    input  logic [63:0] cur_host,    // 8-byte aligned
    input  logic [29:0] beats_left,
    input  logic [ 7:0] burst_len,   // 1..64
    input  logic        align64,
    output logic [ 6:0] chunk        // 1..64
);
  logic [9:0] to4k;  // beats to the next 4 KB boundary (1..512)
  logic [3:0] to64;  // beats to the next 64 B boundary (1..8)
  logic [6:0] lim;
  always_comb begin
    to4k = 10'd512 - {1'b0, cur_host[11:3]};
    to64 = 4'd8 - {1'b0, cur_host[5:3]};
    lim  = (burst_len > 8'd64) ? 7'd64 : (burst_len == 8'd0) ? 7'd1 : burst_len[6:0];
    if (beats_left < 30'(lim)) lim = beats_left[6:0];
    if (to4k < 10'(lim)) lim = to4k[6:0];
    if (align64 && cur_host[5:3] != 3'd0 && 7'(to64) < lim) lim = 7'(to64);
    chunk = lim;
  end
endmodule


//=============================================================================
// H2C Engine: Host → FPGA
// Per chunk: one host read burst (one MRd), then one local write burst with
// strobes on the transfer's first and last beat.
//=============================================================================
module dma_h2c
  import rtile_pkg::*;
(
    input logic clk,
    input logic rst_n,

    input  logic        start,
    input  logic [63:0] host_addr,
    input  logic [31:0] local_addr,
    input  logic [31:0] length,      // bytes
    input  logic [ 7:0] burst_len,   // beats per chunk (1-64)
    input  logic        align64,
    output logic        busy,
    output logic        done,

    // AXI4 Master - read from host
    output logic [63:0] m_host_araddr,
    output logic [ 7:0] m_host_arlen,
    output logic [ 2:0] m_host_arsize,
    output logic [ 1:0] m_host_arburst,
    output logic        m_host_arvalid,
    input  logic        m_host_arready,
    input  logic [63:0] m_host_rdata,
    input  logic [ 1:0] m_host_rresp,
    input  logic        m_host_rlast,
    input  logic        m_host_rvalid,
    output logic        m_host_rready,

    // AXI4 Master - write to local
    output logic [31:0] m_local_awaddr,
    output logic [ 7:0] m_local_awlen,
    output logic [ 2:0] m_local_awsize,
    output logic [ 1:0] m_local_awburst,
    output logic        m_local_awvalid,
    input  logic        m_local_awready,
    output logic [63:0] m_local_wdata,
    output logic [ 7:0] m_local_wstrb,
    output logic        m_local_wlast,
    output logic        m_local_wvalid,
    input  logic        m_local_wready,
    input  logic [ 1:0] m_local_bresp,
    input  logic        m_local_bvalid,
    output logic        m_local_bready
);

  logic [63:0] data_buf[64];
  logic [5:0] buf_wr_ptr;
  logic [6:0] buf_rd_ptr;

  typedef enum logic [3:0] {
    IDLE,
    CALC_BURST,
    RD_ADDR,
    RD_DATA,
    WR_ADDR,
    WR_DATA,
    WR_RESP,
    DONE_STATE
  } state_e;

  state_e state;
  logic [63:0] cur_host;  // 8-byte aligned
  logic [31:0] cur_local;  // 8-byte aligned
  logic [29:0] beats_left;
  logic [6:0] chunk, chunk_next;
  logic [6:0] beats_to_read;
  logic [7:0] first_strb, last_strb;
  logic first_pending;

  wire  last_chunk = (beats_left == 30'(chunk));

  dma_chunk u_chunk (
      .cur_host,
      .beats_left,
      .burst_len,
      .align64,
      .chunk(chunk_next)
  );

  assign busy = (state != IDLE) && (state != DONE_STATE);
  assign done = (state == DONE_STATE);

  assign m_host_arsize = 3'b011;  // 8 bytes per beat
  assign m_host_arburst = 2'b01;  // INCR
  assign m_local_awsize = 3'b011;
  assign m_local_awburst = 2'b01;

  // Transfer geometry from the start registers
  wire [32:0] span = {30'b0, host_addr[2:0]} + {1'b0, length} + 33'd7;
  wire [ 2:0] end_off = 3'(host_addr[2:0] + length[2:0]);  // (off + len) mod 8

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      state <= IDLE;
      cur_host <= 0;
      cur_local <= 0;
      beats_left <= 0;
      chunk <= 0;
      beats_to_read <= 0;
      first_strb <= 0;
      last_strb <= 0;
      first_pending <= 0;
      buf_wr_ptr <= 0;
      buf_rd_ptr <= 0;
      m_host_araddr <= 0;
      m_host_arlen <= 0;
      m_host_arvalid <= 0;
      m_host_rready <= 0;
      m_local_awaddr <= 0;
      m_local_awlen <= 0;
      m_local_awvalid <= 0;
      m_local_wdata <= 0;
      m_local_wstrb <= 0;
      m_local_wlast <= 0;
      m_local_wvalid <= 0;
      m_local_bready <= 0;
    end else begin
      case (state)
        IDLE: begin
          if (start && length > 0) begin
            cur_host <= {host_addr[63:3], 3'b0};
            cur_local <= {local_addr[31:3], 3'b0};
            beats_left <= span[32:3];
            first_strb <= 8'hFF << host_addr[2:0];
            last_strb <= (end_off == 3'd0) ? 8'hFF : (8'hFF >> (4'd8 - {1'b0, end_off}));
            first_pending <= 1;
            state <= CALC_BURST;
          end
        end

        CALC_BURST: begin
          chunk <= chunk_next;
          beats_to_read <= chunk_next;
          buf_wr_ptr <= 0;
          state <= RD_ADDR;
        end

        RD_ADDR: begin
          // One host read per chunk (one MRd of up to 512 B)
          m_host_araddr  <= cur_host;
          m_host_arlen   <= 8'(chunk) - 8'd1;
          m_host_arvalid <= 1;
          if (m_host_arvalid && m_host_arready) begin
            m_host_arvalid <= 0;
            m_host_rready <= 1;
            state <= RD_DATA;
          end
        end

        RD_DATA: begin
          if (m_host_rvalid && m_host_rready) begin
            data_buf[buf_wr_ptr] <= m_host_rdata;
            buf_wr_ptr <= buf_wr_ptr + 1;
            beats_to_read <= beats_to_read - 1;
            cur_host <= cur_host + 64'd8;
            if (m_host_rlast || beats_to_read == 7'd1) begin
              m_host_rready <= 0;
              state <= WR_ADDR;
            end
          end
        end

        WR_ADDR: begin
          m_local_awaddr  <= cur_local;
          m_local_awlen   <= 8'(chunk) - 8'd1;
          m_local_awvalid <= 1;
          if (m_local_awvalid && m_local_awready) begin
            m_local_awvalid <= 0;
            m_local_wdata <= data_buf[0];
            m_local_wstrb <= dma_beat_strb(
                first_pending, last_chunk, 7'd0, chunk, first_strb, last_strb
            );
            m_local_wvalid <= 1;
            m_local_wlast <= (chunk == 7'd1);
            buf_rd_ptr <= 7'd1;
            state <= WR_DATA;
          end
        end

        WR_DATA: begin
          if (m_local_wvalid && m_local_wready) begin
            first_pending <= 0;
            if (m_local_wlast) begin
              m_local_wvalid <= 0;
              m_local_wlast <= 0;
              m_local_bready <= 1;
              state <= WR_RESP;
            end else begin
              m_local_wdata <= data_buf[buf_rd_ptr[5:0]];
              m_local_wstrb <= dma_beat_strb(
                  1'b0, last_chunk, buf_rd_ptr, chunk, first_strb, last_strb
              );
              m_local_wlast <= (buf_rd_ptr == chunk - 7'd1);
              buf_rd_ptr <= buf_rd_ptr + 7'd1;
            end
          end
        end

        WR_RESP: begin
          if (m_local_bvalid && m_local_bready) begin
            m_local_bready <= 0;
            // cur_host was advanced per beat in RD_DATA
            cur_local <= cur_local + {22'b0, chunk, 3'b000};
            if (last_chunk) state <= DONE_STATE;
            else begin
              beats_left <= beats_left - 30'(chunk);
              state <= CALC_BURST;
            end
          end
        end

        DONE_STATE: begin
          state <= IDLE;
        end

        default: state <= IDLE;
      endcase
    end
  end
endmodule

//=============================================================================
// C2H Engine: FPGA → Host
// Per chunk: one local read burst, then one host write burst (one MWr TLP of
// up to 512 B) with strobes on the transfer's first and last beat.
//=============================================================================
module dma_c2h
  import rtile_pkg::*;
(
    input logic clk,
    input logic rst_n,

    input  logic        start,
    input  logic [63:0] host_addr,
    input  logic [31:0] local_addr,
    input  logic [31:0] length,
    input  logic [ 7:0] burst_len,
    input  logic        align64,
    output logic        busy,
    output logic        done,

    // AXI4 Master - read from local
    output logic [31:0] m_local_araddr,
    output logic [ 7:0] m_local_arlen,
    output logic [ 2:0] m_local_arsize,
    output logic [ 1:0] m_local_arburst,
    output logic        m_local_arvalid,
    input  logic        m_local_arready,
    input  logic [63:0] m_local_rdata,
    input  logic [ 1:0] m_local_rresp,
    input  logic        m_local_rlast,
    input  logic        m_local_rvalid,
    output logic        m_local_rready,

    // AXI4 Master - write to host
    output logic [63:0] m_host_awaddr,
    output logic [ 7:0] m_host_awlen,
    output logic [ 2:0] m_host_awsize,
    output logic [ 1:0] m_host_awburst,
    output logic        m_host_awvalid,
    input  logic        m_host_awready,
    output logic [63:0] m_host_wdata,
    output logic [ 7:0] m_host_wstrb,
    output logic        m_host_wlast,
    output logic        m_host_wvalid,
    input  logic        m_host_wready,
    input  logic [ 1:0] m_host_bresp,
    input  logic        m_host_bvalid,
    output logic        m_host_bready
);

  logic [63:0] data_buf[64];
  logic [5:0] buf_wr_ptr;
  logic [6:0] buf_rd_ptr;

  typedef enum logic [3:0] {
    IDLE,
    CALC_BURST,
    RD_ADDR,
    RD_DATA,
    WR_ADDR,
    WR_DATA_BURST,
    WR_RESP,
    DONE_STATE
  } state_e;

  state_e state;
  logic [63:0] cur_host;  // 8-byte aligned
  logic [31:0] cur_local;  // 8-byte aligned
  logic [29:0] beats_left;
  logic [6:0] chunk, chunk_next;
  logic [6:0] beats_to_read;
  logic [7:0] first_strb, last_strb;
  logic first_pending;

  wire  last_chunk = (beats_left == 30'(chunk));

  dma_chunk u_chunk (
      .cur_host,
      .beats_left,
      .burst_len,
      .align64,
      .chunk(chunk_next)
  );

  assign busy = (state != IDLE) && (state != DONE_STATE);
  assign done = (state == DONE_STATE);

  assign m_local_arsize = 3'b011;
  assign m_local_arburst = 2'b01;
  assign m_host_awsize = 3'b011;
  assign m_host_awburst = 2'b01;

  wire [32:0] span = {30'b0, host_addr[2:0]} + {1'b0, length} + 33'd7;
  wire [ 2:0] end_off = 3'(host_addr[2:0] + length[2:0]);

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      state <= IDLE;
      cur_host <= 0;
      cur_local <= 0;
      beats_left <= 0;
      chunk <= 0;
      beats_to_read <= 0;
      first_strb <= 0;
      last_strb <= 0;
      first_pending <= 0;
      buf_wr_ptr <= 0;
      buf_rd_ptr <= 0;
      m_local_araddr <= 0;
      m_local_arlen <= 0;
      m_local_arvalid <= 0;
      m_local_rready <= 0;
      m_host_awaddr <= 0;
      m_host_awlen <= 0;
      m_host_awvalid <= 0;
      m_host_wdata <= 0;
      m_host_wstrb <= 0;
      m_host_wlast <= 0;
      m_host_wvalid <= 0;
      m_host_bready <= 0;
    end else begin
      case (state)
        IDLE: begin
          if (start && length > 0) begin
            cur_host <= {host_addr[63:3], 3'b0};
            cur_local <= {local_addr[31:3], 3'b0};
            beats_left <= span[32:3];
            first_strb <= 8'hFF << host_addr[2:0];
            last_strb <= (end_off == 3'd0) ? 8'hFF : (8'hFF >> (4'd8 - {1'b0, end_off}));
            first_pending <= 1;
            state <= CALC_BURST;
          end
        end

        CALC_BURST: begin
          chunk <= chunk_next;
          beats_to_read <= chunk_next;
          buf_wr_ptr <= 0;
          state <= RD_ADDR;
        end

        RD_ADDR: begin
          m_local_araddr  <= cur_local;
          m_local_arlen   <= 8'(chunk) - 8'd1;
          m_local_arvalid <= 1;
          if (m_local_arvalid && m_local_arready) begin
            m_local_arvalid <= 0;
            m_local_rready <= 1;
            state <= RD_DATA;
          end
        end

        RD_DATA: begin
          if (m_local_rvalid && m_local_rready) begin
            data_buf[buf_wr_ptr] <= m_local_rdata;
            buf_wr_ptr <= buf_wr_ptr + 1;
            beats_to_read <= beats_to_read - 1;
            if (m_local_rlast || beats_to_read == 7'd1) begin
              m_local_rready <= 0;
              state <= WR_ADDR;
            end
          end
        end

        WR_ADDR: begin
          // One host write burst per chunk = one MWr TLP
          m_host_awaddr  <= cur_host;
          m_host_awlen   <= 8'(chunk) - 8'd1;
          m_host_awvalid <= 1;
          buf_rd_ptr     <= 7'd0;
          state          <= WR_DATA_BURST;
        end

        WR_DATA_BURST: begin
          // AW first, then the W beats (the bridge registers AW before W)
          if (m_host_awvalid && m_host_awready) m_host_awvalid <= 0;

          if (!m_host_awvalid || m_host_awready) begin
            if (!m_host_wvalid) begin
              m_host_wdata <= data_buf[buf_rd_ptr[5:0]];
              m_host_wstrb <= dma_beat_strb(
                  first_pending, last_chunk, buf_rd_ptr, chunk, first_strb, last_strb
              );
              m_host_wvalid <= 1;
              m_host_wlast <= (buf_rd_ptr == chunk - 7'd1);
            end
          end

          if (m_host_wvalid && m_host_wready) begin
            first_pending <= 0;
            if (m_host_wlast) begin
              m_host_wvalid <= 0;
              m_host_wlast <= 0;
              m_host_bready <= 1;
              state <= WR_RESP;
            end else begin
              m_host_wdata <= data_buf[buf_rd_ptr[5:0]+6'd1];
              m_host_wstrb <= dma_beat_strb(
                  1'b0, last_chunk, buf_rd_ptr + 7'd1, chunk, first_strb, last_strb
              );
              m_host_wlast <= (buf_rd_ptr + 7'd1 == chunk - 7'd1);
            end
            buf_rd_ptr <= buf_rd_ptr + 7'd1;
          end
        end

        WR_RESP: begin
          if (m_host_bvalid && m_host_bready) begin
            m_host_bready <= 0;
            cur_host <= cur_host + {54'b0, chunk, 3'b000};
            cur_local <= cur_local + {22'b0, chunk, 3'b000};
            if (last_chunk) state <= DONE_STATE;
            else begin
              beats_left <= beats_left - 30'(chunk);
              state <= CALC_BURST;
            end
          end
        end

        DONE_STATE: begin
          state <= IDLE;
        end

        default: state <= IDLE;
      endcase
    end
  end
endmodule
