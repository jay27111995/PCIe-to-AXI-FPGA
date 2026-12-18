//-----------------------------------------------------------------------------
// dma_engine_burst.sv - DMA controller with burst support
//
// Supports configurable burst lengths for higher throughput.
// Default burst: 8 beats = 64 bytes (1 cache line)
//
// Register Map (AXI slave):
//   0x00: ctrl       - [0]=start, [1]=dir (0=H2C, 1=C2H), [2]=irq_en,
//                      [3]=wb_en (completion write-back)
//   0x08: status     - [0]=busy, [1]=done, [2]=error
//   0x10: host_addr  - 64-bit host memory address
//   0x18: local_addr - 32-bit local RAM address
//   0x20: length     - bytes to transfer
//   0x28: burst_len  - burst length in beats (1-16, default 8)
//   0x30: wb_addr    - 64-bit host address of the completion record
//   0x38: wb_seq     - completed transfers (read-only, wraps)
//
// Completion: when a transfer's data is done and wb_en is set, an 8-byte
// record {seq[31:0], 30'b0, dir, 1'b1} (seq = wb_seq after this transfer)
// is written to wb_addr through the host write port, i.e. behind the C2H
// data MWrs (posted ordering). status.done and the MSI-X request (irq_en)
// follow the record. busy stays set until the record is handed to the
// bridge. With wb_en clear, done/irq timing is as before.
//-----------------------------------------------------------------------------
module dma_engine
  import rtile_pkg::*;
#(
    parameter int DEFAULT_BURST_LEN = 8  // 8 beats = 64 bytes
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
    output logic irq_req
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

  // Engine status
  logic h2c_busy, h2c_done;
  logic c2h_busy, c2h_done;
  wire eng_done = h2c_done | c2h_done;  // data moved (1-cycle pulse)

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
    status_reg = {30'b0, done_latch, busy};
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
                                            (s_axi_wdata[7:0] > 16) ? 8'd16 : s_axi_wdata[7:0];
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
            wb_wdata   <= {wb_seq + 32'd1, 30'b0, dir, 1'b1};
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
      .start(start && !dir && !busy),
      .host_addr,
      .local_addr,
      .length(length_reg),
      .burst_len(burst_len_reg),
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
      .start(start && dir && !busy),
      .host_addr,
      .local_addr,
      .length(length_reg),
      .burst_len(burst_len_reg),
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
// H2C Burst Engine: Host → FPGA
// Reads burst from host, writes burst to local RAM
//=============================================================================
module dma_h2c (
    input logic clk,
    input logic rst_n,

    input  logic        start,
    input  logic [63:0] host_addr,
    input  logic [31:0] local_addr,
    input  logic [31:0] length,
    input  logic [ 7:0] burst_len,   // Beats per burst (1-16)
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

  // Data buffer for burst (max 16 beats)
  logic [63:0] data_buf[16];
  logic [3:0] buf_wr_ptr, buf_rd_ptr;
  logic [4:0] beats_buffered;

  typedef enum logic [3:0] {
    IDLE,
    CALC_BURST,  // Calculate burst size for this iteration
    RD_ADDR,     // Issue read address to host
    RD_DATA,     // Receive read data burst
    WR_ADDR,     // Issue write address to local
    WR_DATA,     // Send write data burst
    WR_RESP,     // Wait for write response
    NEXT_BURST,  // Prepare for next burst
    DONE_STATE
  } state_e;

  state_e state;
  logic [63:0] cur_host;
  logic [31:0] cur_local;
  logic [31:0] bytes_left;
  logic [7:0] cur_burst_len;  // Actual burst length for current iteration
  logic [7:0] beats_to_read;
  logic [7:0] beats_to_write;

  // Beats of the current burst not yet buffered
  wire [7:0] rd_beats_remaining = cur_burst_len - {3'b0, beats_buffered};

  assign busy = (state != IDLE) && (state != DONE_STATE);
  assign done = (state == DONE_STATE);

  // Fixed AXI parameters
  assign m_host_arsize = 3'b011;  // 8 bytes per beat
  assign m_host_arburst = 2'b01;  // INCR
  assign m_local_awsize = 3'b011;
  assign m_local_awburst = 2'b01;
  assign m_local_wstrb = 8'hFF;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      state <= IDLE;
      cur_host <= 0;
      cur_local <= 0;
      bytes_left <= 0;
      cur_burst_len <= 0;
      beats_to_read <= 0;
      beats_to_write <= 0;
      buf_wr_ptr <= 0;
      buf_rd_ptr <= 0;
      beats_buffered <= 0;
      m_host_araddr <= 0;
      m_host_arlen <= 0;
      m_host_arvalid <= 0;
      m_host_rready <= 0;
      m_local_awaddr <= 0;
      m_local_awlen <= 0;
      m_local_awvalid <= 0;
      m_local_wdata <= 0;
      m_local_wlast <= 0;
      m_local_wvalid <= 0;
      m_local_bready <= 0;
    end else begin
      case (state)
        IDLE: begin
          if (start && length > 0) begin
            cur_host <= host_addr;
            cur_local <= local_addr;
            bytes_left <= length;
            state <= CALC_BURST;
          end
        end

        CALC_BURST: begin
          // Calculate burst length: min(burst_len, bytes_left/8)
          // bytes_left is in bytes, each beat is 8 bytes
          if (((bytes_left + 7) >> 3) >= burst_len) begin
            cur_burst_len <= burst_len;
          end else begin
            cur_burst_len <= 8'((bytes_left + 7) >> 3);
          end

          buf_wr_ptr <= 0;
          buf_rd_ptr <= 0;
          beats_buffered <= 0;
          state <= RD_ADDR;
        end

        RD_ADDR: begin
          m_host_araddr  <= cur_host;
          // Split into host reads of at most 4 beats (32 bytes = one CplD).
          // Request only the beats still missing from this burst.
          m_host_arlen   <= (rd_beats_remaining > 4) ? 8'd3 : 8'(rd_beats_remaining - 1);
          m_host_arvalid <= 1;
          beats_to_read  <= (rd_beats_remaining > 4) ? 8'd4 : 8'(rd_beats_remaining);

          if (m_host_arvalid && m_host_arready) begin
            m_host_arvalid <= 0;
            m_host_rready <= 1;
            state <= RD_DATA;
          end
        end

        RD_DATA: begin
          if (m_host_rvalid && m_host_rready) begin
            // Store data in buffer
            data_buf[buf_wr_ptr] <= m_host_rdata;
            buf_wr_ptr <= buf_wr_ptr + 1;
            beats_buffered <= beats_buffered + 1;
            beats_to_read <= beats_to_read - 1;

            // Each beat advances the host address by 8 bytes, so cur_host
            // always points at the next unread host byte (also across
            // sub-reads and bursts; WR_RESP must not advance it again).
            cur_host <= cur_host + 64'd8;

            // Check for last beat (rlast) or beat count
            if (m_host_rlast || beats_to_read == 1) begin
              m_host_rready <= 0;
              // Check if we have all beats for this burst
              if (beats_buffered + 1 >= cur_burst_len) begin
                state <= WR_ADDR;
              end else begin
                // Need more data from host, issue another read
                state <= RD_ADDR;
              end
            end
          end
        end

        WR_ADDR: begin
          m_local_awaddr <= cur_local;
          m_local_awlen <= cur_burst_len - 1;
          m_local_awvalid <= 1;
          beats_to_write <= cur_burst_len;
          buf_rd_ptr <= 0;

          if (m_local_awvalid && m_local_awready) begin
            m_local_awvalid <= 0;
            // Start sending data
            m_local_wdata <= data_buf[0];
            m_local_wvalid <= 1;
            m_local_wlast <= (cur_burst_len == 1);
            buf_rd_ptr <= 1;
            state <= WR_DATA;
          end
        end

        WR_DATA: begin
          if (m_local_wvalid && m_local_wready) begin
            beats_to_write <= beats_to_write - 1;

            if (m_local_wlast) begin
              m_local_wvalid <= 0;
              m_local_wlast <= 0;
              m_local_bready <= 1;
              state <= WR_RESP;
            end else begin
              m_local_wdata <= data_buf[buf_rd_ptr];
              buf_rd_ptr <= buf_rd_ptr + 1;
              m_local_wlast <= (beats_to_write == 2);
            end
          end
        end

        WR_RESP: begin
          if (m_local_bvalid && m_local_bready) begin
            m_local_bready <= 0;

            // cur_host was already advanced per beat in RD_DATA
            cur_local <= cur_local + ({24'b0, cur_burst_len} << 3);

            if (bytes_left <= ({24'b0, cur_burst_len} << 3)) state <= DONE_STATE;
            else begin
              bytes_left <= bytes_left - ({24'b0, cur_burst_len} << 3);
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
// C2H Burst Engine: FPGA → Host
// Reads burst from local RAM, writes burst to host
//=============================================================================
module dma_c2h (
    input logic clk,
    input logic rst_n,

    input  logic        start,
    input  logic [63:0] host_addr,
    input  logic [31:0] local_addr,
    input  logic [31:0] length,
    input  logic [ 7:0] burst_len,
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

  // Data buffer for burst (max 16 beats)
  logic [63:0] data_buf[16];
  logic [3:0] buf_wr_ptr, buf_rd_ptr;
  // Beats held in data_buf. 5 bits: a 16-beat burst fills the buffer and
  // the 4-bit pointers wrap to equal values, so wr_ptr - rd_ptr can't be used.
  logic [4:0] buf_count;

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
  logic [63:0] cur_host;
  logic [31:0] cur_local;
  logic [31:0] bytes_left;
  logic [7:0] cur_burst_len;
  logic [7:0] beats_to_read;
  logic [7:0] beats_to_write;

  assign busy = (state != IDLE) && (state != DONE_STATE);
  assign done = (state == DONE_STATE);

  assign m_local_arsize = 3'b011;
  assign m_local_arburst = 2'b01;
  assign m_host_awsize = 3'b011;
  assign m_host_awburst = 2'b01;
  assign m_host_wstrb = 8'hFF;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      state <= IDLE;
      cur_host <= 0;
      cur_local <= 0;
      bytes_left <= 0;
      cur_burst_len <= 0;
      beats_to_read <= 0;
      beats_to_write <= 0;
      buf_wr_ptr <= 0;
      buf_rd_ptr <= 0;
      buf_count <= 0;
      m_local_araddr <= 0;
      m_local_arlen <= 0;
      m_local_arvalid <= 0;
      m_local_rready <= 0;
      m_host_awaddr <= 0;
      m_host_awlen <= 0;
      m_host_awvalid <= 0;
      m_host_wdata <= 0;
      m_host_wlast <= 0;
      m_host_wvalid <= 0;
      m_host_bready <= 0;
    end else begin
      case (state)
        IDLE: begin
          if (start && length > 0) begin
            cur_host <= host_addr;
            cur_local <= local_addr;
            bytes_left <= length;
            state <= CALC_BURST;
          end
        end

        CALC_BURST: begin
          if (((bytes_left + 7) >> 3) >= burst_len) cur_burst_len <= burst_len;
          else cur_burst_len <= 8'((bytes_left + 7) >> 3);

          buf_wr_ptr <= 0;
          buf_rd_ptr <= 0;
          buf_count <= 0;
          state <= RD_ADDR;
        end

        RD_ADDR: begin
          m_local_araddr  <= cur_local;
          m_local_arlen   <= cur_burst_len - 1;
          m_local_arvalid <= 1;
          beats_to_read   <= cur_burst_len;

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
            buf_count <= buf_count + 1;
            beats_to_read <= beats_to_read - 1;

            if (m_local_rlast || beats_to_read == 1) begin
              m_local_rready <= 0;
              state <= WR_ADDR;
            end
          end
        end

        WR_ADDR: begin
          // Bridge supports burst up to 4 beats (32 bytes per TLP)
          // Calculate how many beats to write in this burst
          m_host_awaddr <= cur_host;
          // Limit to 4 beats or remaining beats, whichever is smaller
          if (buf_count >= 4) begin
            m_host_awlen   <= 8'd3;  // 4 beats
            beats_to_write <= 8'd4;
          end else begin
            m_host_awlen   <= 8'(buf_count - 1);
            beats_to_write <= 8'(buf_count);
          end
          m_host_awvalid <= 1;
          state <= WR_DATA_BURST;
        end

        WR_DATA_BURST: begin
          // Wait for AW to be accepted, then send W beats
          if (m_host_awvalid && m_host_awready) begin
            m_host_awvalid <= 0;
          end

          // Send W beat when AW accepted or already accepted
          if (!m_host_awvalid || (m_host_awvalid && m_host_awready)) begin
            if (!m_host_wvalid) begin
              m_host_wdata  <= data_buf[buf_rd_ptr];
              m_host_wvalid <= 1;
              m_host_wlast  <= (beats_to_write == 1);
            end
          end

          // W beat accepted
          if (m_host_wvalid && m_host_wready) begin
            buf_rd_ptr <= buf_rd_ptr + 1;
            buf_count <= buf_count - 1;
            beats_to_write <= beats_to_write - 1;

            if (m_host_wlast) begin
              m_host_wvalid <= 0;
              m_host_wlast <= 0;
              m_host_bready <= 1;
              state <= WR_RESP;
            end else begin
              // Send next beat
              m_host_wdata <= data_buf[buf_rd_ptr+1];
              m_host_wlast <= (beats_to_write == 2);
            end
          end
        end

        WR_RESP: begin
          if (m_host_bvalid && m_host_bready) begin
            m_host_bready <= 0;
            // Update host address by bytes written (beats * 8)
            cur_host <= cur_host + ({24'b0, 8'(m_host_awlen + 1)} << 3);

            // Check if more beats in buffer to write
            if (buf_count != 0) begin
              // More data in buffer, issue another write burst
              state <= WR_ADDR;
            end else begin
              // Buffer empty, update counters and check if done
              // bytes_transferred = cur_burst_len * 8
              cur_local <= cur_local + ({24'b0, cur_burst_len} << 3);

              if (bytes_left <= ({24'b0, cur_burst_len} << 3)) state <= DONE_STATE;
              else begin
                bytes_left <= bytes_left - ({24'b0, cur_burst_len} << 3);
                state <= CALC_BURST;
              end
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
