//-----------------------------------------------------------------------------
// pcie_sniffer.sv - Simple RAM-based PCIe TLP Trace
//
// Direct 64-bit AXI interface - host reads RAM directly, no register decode.
//
// Memory Map (0x000-0xFFF within sniffer region):
//   0x000: control/status  - write [0]=start, [1]=stop, [2]=clear
//                          - read  [0]=running, [1]=full
//   0x008: write_ptr       - [7:0] current entry (0-31)
//   0x010: entry_count     - [8:0] entries captured
//   0x018: rx_count        - total RX TLPs seen
//   0x020: tx_count        - total TX TLPs seen
//   0x028: timestamp       - current global timestamp
//   0x030: reserved
//   0x038: reserved
//   0x040-0x07F: last RX (hdr[128] + data[256] = 6 QWs)
//   0x080-0x0BF: last TX (hdr[128] + data[256] = 6 QWs)
//   0x100-0x8FF: trace entries (32 entries x 64 bytes each)
//
// Trace entry format (512 bits = 8 QWs = 64 bytes):
//   QW0 [63:0]:    hdr[63:0]
//   QW1 [127:64]:  hdr[127:64]
//   QW2 [191:128]: data[63:0]
//   QW3 [255:192]: data[127:64]
//   QW4 [319:256]: data[191:128]
//   QW5 [383:320]: data[255:192]
//   QW6 [447:384]: {31'b0, timestamp[31:0], dir}
//   QW7 [511:448]: {ctrl signals, reserved}
//-----------------------------------------------------------------------------
module pcie_sniffer #(
    parameter DEPTH = 32
) (
    input logic clk,
    input logic rst_n,

    // Global timestamp
    input logic [31:0] global_timestamp,

    // RX path
    input logic [127:0] rx_st_hdr,
    input logic [255:0] rx_st_data,
    input logic         rx_st_sop,
    input logic         rx_st_eop,
    input logic         rx_st_hvalid,
    input logic         rx_st_dvalid,
    input logic [  2:0] rx_st_bar,
    input logic         rx_st_ready,

    // TX path
    input logic [127:0] tx_st_hdr,
    input logic [255:0] tx_st_data,
    input logic         tx_st_sop,
    input logic         tx_st_eop,
    input logic         tx_st_hvalid,
    input logic         tx_st_dvalid,
    input logic         tx_st_ready,

    // AXI-lite style interface (directly from bridge)
    input  logic [12:0] axi_araddr,
    input  logic        axi_arvalid,
    output logic        axi_arready,
    output logic [63:0] axi_rdata,
    output logic        axi_rvalid,
    input  logic        axi_rready,

    input  logic [12:0] axi_awaddr,
    input  logic [63:0] axi_wdata,
    input  logic        axi_awvalid,
    input  logic        axi_wvalid,
    output logic        axi_awready,
    output logic        axi_wready,
    output logic        axi_bvalid,
    input  logic        axi_bready
);

  //=========================================================================
  // State registers
  //=========================================================================
  localparam PTR_W = $clog2(DEPTH);  // Pointer width based on depth

  logic running;
  logic full;
  logic [PTR_W-1:0] write_ptr;
  logic [PTR_W:0] entry_count;
  logic [31:0] rx_count;
  logic [31:0] tx_count;

  // Last captured TLPs (always captured regardless of running)
  logic [127:0] last_rx_hdr;
  logic [255:0] last_rx_data;
  logic [127:0] last_tx_hdr;
  logic [255:0] last_tx_data;

  //=========================================================================
  // Trace RAM: DEPTH entries x 512 bits, one wide write per cycle so it
  // infers M20K block RAM (the old 64-bit multi-write form became ~64K FFs)
  //=========================================================================
  (* ramstyle = "M20K" *)
  logic [511:0] trace_ram[0:DEPTH-1];

  logic ram_wr_en;
  logic [PTR_W-1:0] ram_wr_addr;
  logic [511:0] ram_wr_data;

  always_ff @(posedge clk) begin
    if (ram_wr_en) trace_ram[ram_wr_addr] <= ram_wr_data;
  end

  // Synchronous read port
  logic [PTR_W-1:0] ram_rd_addr;
  logic [    511:0] ram_rd_data;

  always_ff @(posedge clk) begin
    ram_rd_data <= trace_ram[ram_rd_addr];
  end

  //=========================================================================
  // Input stage: register the R-Tile signals unconditionally (no enable) so
  // the high-fanout capture decode starts from local flops.
  //=========================================================================
  logic [127:0] rx_hdr_q, tx_hdr_q;
  logic [255:0] rx_data_q, tx_data_q;
  logic [31:0] ts_q;
  logic rx_hvalid_q, tx_hvalid_q;
  logic [10:0] flags_q;  // {tx_ready,tx_dvalid,tx_hvalid,tx_eop,tx_sop,rx_ready,bar[2:0],rx_dvalid,rx_hvalid,rx_eop,rx_sop}

  always_ff @(posedge clk) begin
    rx_hdr_q <= rx_st_hdr;
    rx_data_q <= rx_st_data;
    tx_hdr_q <= tx_st_hdr;
    tx_data_q <= tx_st_data;
    ts_q <= global_timestamp;
    rx_hvalid_q <= rx_st_hvalid;
    tx_hvalid_q <= tx_st_hvalid;
    flags_q <= {
      tx_st_ready,
      tx_st_dvalid,
      tx_st_hvalid,
      tx_st_eop,
      tx_st_sop,
      rx_st_ready,
      rx_st_bar,
      rx_st_dvalid,
      rx_st_hvalid,
      rx_st_eop,
      rx_st_sop
    };
  end

  //=========================================================================
  // Capture logic (operates on the registered inputs)
  //=========================================================================
  wire capture_rx = running && !full && rx_hvalid_q;  // Capture any hvalid, not just sop
  wire capture_tx = running && !full && tx_hvalid_q && !rx_hvalid_q;

  // Trace entry: {QW7..QW0}, dir=0 for RX, dir=1 for TX
  wire [511:0] rx_entry = {{51'b0, flags_q}, {31'b0, ts_q, 1'b0}, rx_data_q, rx_hdr_q};
  wire [511:0] tx_entry = {{51'b0, flags_q}, {31'b0, ts_q, 1'b1}, tx_data_q, tx_hdr_q};

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      running <= 0;
      full <= 0;
      write_ptr <= 0;
      entry_count <= 0;
      rx_count <= 0;
      tx_count <= 0;
      last_rx_hdr <= 0;
      last_rx_data <= 0;
      last_tx_hdr <= 0;
      last_tx_data <= 0;
      ram_wr_en <= 0;
      ram_wr_addr <= 0;
      ram_wr_data <= 0;
    end else begin
      ram_wr_en <= 0;  // Default: no write

      // Always capture last TLPs (on any hvalid)
      if (rx_hvalid_q) begin
        last_rx_hdr <= rx_hdr_q;
        last_rx_data <= rx_data_q;
        rx_count <= rx_count + 1;
      end
      if (tx_hvalid_q) begin
        last_tx_hdr <= tx_hdr_q;
        last_tx_data <= tx_data_q;
        tx_count <= tx_count + 1;
      end

      // Trace capture: one registered 512-bit RAM write
      if (capture_rx || capture_tx) begin
        ram_wr_en   <= 1;
        ram_wr_addr <= write_ptr;
        ram_wr_data <= capture_rx ? rx_entry : tx_entry;
        write_ptr   <= write_ptr + 1;
        if (entry_count < DEPTH) entry_count <= entry_count + 1;
        if (write_ptr == PTR_W'(DEPTH - 1)) full <= 1;
      end

      // Control writes
      if (axi_awvalid && axi_wvalid && axi_awaddr[12:3] == 0) begin
        if (axi_wdata[0]) running <= 1;  // start
        if (axi_wdata[1]) running <= 0;  // stop
        if (axi_wdata[2]) begin  // clear
          write_ptr <= 0;
          entry_count <= 0;
          full <= 0;
          rx_count <= 0;
          tx_count <= 0;
        end
      end
    end
  end

  //=========================================================================
  // Write response (immediate)
  //=========================================================================
  logic wr_pending;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      wr_pending <= 0;
    end else begin
      if (axi_awvalid && axi_wvalid && !wr_pending) wr_pending <= 1;
      else if (wr_pending && axi_bready) wr_pending <= 0;
    end
  end
  assign axi_awready = !wr_pending;
  assign axi_wready  = !wr_pending;
  assign axi_bvalid  = wr_pending;

  //=========================================================================
  // Read logic - pipelined so no stage has more than a couple of LUT levels
  //
  //   RD_IDLE : accept AR, latch address
  //   RD_ADDR : mux status/last-TLP registers; start trace RAM read
  //   RD_RAM  : RAM data valid next cycle
  //   RD_QW   : select QW of the 512-bit trace word
  //   RD_OUT  : drive axi_rdata/axi_rvalid
  //=========================================================================
  typedef enum logic [2:0] {
    RD_IDLE,
    RD_ADDR,
    RD_RAM,
    RD_QW,
    RD_OUT
  } rd_state_e;

  rd_state_e rd_state;
  logic [12:0] rd_addr;
  logic rd_is_trace;
  logic [63:0] reg_data_r;  // status / last RX / last TX read data
  logic [63:0] qw_data_r;  // selected QW of trace entry

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      rd_state <= RD_IDLE;
      rd_addr <= 0;
      rd_is_trace <= 0;
      reg_data_r <= 0;
      qw_data_r <= 0;
      ram_rd_addr <= 0;
      axi_rdata <= 0;
      axi_rvalid <= 0;
    end else begin
      case (rd_state)
        RD_IDLE: begin
          if (axi_arvalid && axi_arready) begin
            rd_addr  <= axi_araddr;
            rd_state <= RD_ADDR;
          end
        end

        RD_ADDR: begin
          rd_is_trace <= (rd_addr >= 13'h100);
          // Trace entry N at 0x100 + N*0x40, QW M at offset M*8
          ram_rd_addr <= PTR_W'((rd_addr - 13'h100) >> 6);

          reg_data_r  <= 64'hDEAD_0001;  // Default for debug (0x0C0-0x0FF)
          if (rd_addr < 13'h040) begin
            case (rd_addr[5:3])
              3'd0:    reg_data_r <= {62'b0, full, running};  // 0x000
              3'd1:    reg_data_r <= {{(56 - PTR_W) {1'b0}}, write_ptr};  // 0x008
              3'd2:    reg_data_r <= {{(55 - PTR_W) {1'b0}}, entry_count};  // 0x010
              3'd3:    reg_data_r <= {32'b0, rx_count};  // 0x018
              3'd4:    reg_data_r <= {32'b0, tx_count};  // 0x020
              3'd5:    reg_data_r <= {32'b0, global_timestamp};  // 0x028
              default: reg_data_r <= 64'b0;
            endcase
          end else if (rd_addr < 13'h080) begin
            case (rd_addr[5:3])
              3'd0:    reg_data_r <= last_rx_hdr[63:0];  // 0x040
              3'd1:    reg_data_r <= last_rx_hdr[127:64];  // 0x048
              3'd2:    reg_data_r <= last_rx_data[63:0];  // 0x050
              3'd3:    reg_data_r <= last_rx_data[127:64];  // 0x058
              3'd4:    reg_data_r <= last_rx_data[191:128];  // 0x060
              3'd5:    reg_data_r <= last_rx_data[255:192];  // 0x068
              default: reg_data_r <= 64'b0;
            endcase
          end else if (rd_addr < 13'h0C0) begin
            case (rd_addr[5:3])
              3'd0:    reg_data_r <= last_tx_hdr[63:0];  // 0x080
              3'd1:    reg_data_r <= last_tx_hdr[127:64];  // 0x088
              3'd2:    reg_data_r <= last_tx_data[63:0];  // 0x090
              3'd3:    reg_data_r <= last_tx_data[127:64];  // 0x098
              3'd4:    reg_data_r <= last_tx_data[191:128];  // 0x0A0
              3'd5:    reg_data_r <= last_tx_data[255:192];  // 0x0A8
              default: reg_data_r <= 64'b0;
            endcase
          end
          rd_state <= RD_RAM;
        end

        RD_RAM: begin
          // ram_rd_data is loaded at the end of this cycle
          rd_state <= RD_QW;
        end

        RD_QW: begin
          qw_data_r <= ram_rd_data[rd_addr[5:3]*64+:64];
          rd_state  <= RD_OUT;
        end

        RD_OUT: begin
          if (!axi_rvalid) begin
            axi_rdata  <= rd_is_trace ? qw_data_r : reg_data_r;
            axi_rvalid <= 1;
          end else if (axi_rready) begin
            axi_rvalid <= 0;
            rd_state   <= RD_IDLE;
          end
        end

        default: rd_state <= RD_IDLE;
      endcase
    end
  end
  assign axi_arready = (rd_state == RD_IDLE) && !axi_rvalid;

endmodule
