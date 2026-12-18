//-----------------------------------------------------------------------------
// pcie_axi_bridge.sv - Bidirectional PCIe to AXI Bridge
//
// Handles both directions:
//   1. PCIe -> AXI Slave: Host BAR access to FPGA registers/memory
//   2. AXI Master -> PCIe: FPGA-initiated access to host memory
//
// Features:
//   - TX arbitration between BAR completions, host MRd, host MWr, MSI-X
//   - Credit management via rtile_crdt
//   - CplD routing back to AXI master initiator
//   - Variable-length TLPs up to 128 B (docs/variable-tlp.md):
//       RX: one 256-bit segment beat per cycle; a TLP longer than one
//           segment arrives as a header beat (hvalid, sop) followed by
//           data-only beats up to eop
//       TX: one TLP per handshake, up to 1024 bits (32 DW) of payload
//       host MWr: DW-exact length and First/Last DW BE from the AXI write
//           strobes; host MRd up to 16 beats; 3DW header below 4 GB
//       BAR read completions split at the 64 B Read Completion Boundary
//
// The AXI master port can be used by any module needing host memory access
// (DMA engines, scatter-gather controllers, etc.)
//-----------------------------------------------------------------------------
module pcie_axi_bridge
  import rtile_pkg::*;
#(
    parameter int AXI_ADDR_W = 32,
    parameter int AXI_DATA_W = 64
) (
    input logic clk,
    input logic rst_n,

    //=========================================================================
    // PCIe R-Tile Interface (directly connects to R-Tile IP)
    //=========================================================================
    input  logic [127:0] rx_st_hdr,
    input  logic [255:0] rx_st_data,
    input  logic         rx_st_sop,
    input  logic         rx_st_eop,
    input  logic         rx_st_hvalid,
    input  logic         rx_st_dvalid,
    input  logic [  2:0] rx_st_bar,
    output logic         rx_st_ready,

    output logic [ 127:0] tx_st_hdr,
    output logic [1023:0] tx_st_data,
    output logic          tx_st_sop,
    output logic          tx_st_eop,
    output logic          tx_st_hvalid,
    output logic          tx_st_dvalid,
    input  logic          tx_st_ready,

    // Credits (directly connects to R-Tile IP)
    output logic [ 2:0] rx_hcrdt_init,
    input  logic [ 2:0] rx_hcrdt_init_ack,
    output logic [ 2:0] rx_hcrdt_update,
    output logic [ 5:0] rx_hcrdt_update_cnt,
    output logic [ 2:0] rx_dcrdt_init,
    input  logic [ 2:0] rx_dcrdt_init_ack,
    output logic [ 2:0] rx_dcrdt_update,
    output logic [11:0] rx_dcrdt_update_cnt,
    input  logic [ 2:0] tx_hcrdt_init,
    output logic [ 2:0] tx_hcrdt_init_ack,
    input  logic [ 2:0] tx_hcrdt_update,
    input  logic [ 5:0] tx_hcrdt_update_cnt,
    input  logic [ 2:0] tx_dcrdt_init,
    output logic [ 2:0] tx_dcrdt_init_ack,
    input  logic [ 2:0] tx_dcrdt_update,
    input  logic [11:0] tx_dcrdt_update_cnt,

    input logic       link_up,
    input logic [5:0] ltssm_state,

    //=========================================================================
    // AXI Slave Interface - BAR access (host reads/writes FPGA)
    // Connect to: register files, SRAM, FIFOs, etc.
    //=========================================================================
    output logic [  AXI_ADDR_W-1:0] s_axi_awaddr,
    output logic                    s_axi_awvalid,
    input  logic                    s_axi_awready,
    output logic [  AXI_DATA_W-1:0] s_axi_wdata,
    output logic [AXI_DATA_W/8-1:0] s_axi_wstrb,
    output logic                    s_axi_wvalid,
    input  logic                    s_axi_wready,
    input  logic [             1:0] s_axi_bresp,
    input  logic                    s_axi_bvalid,
    output logic                    s_axi_bready,
    output logic [  AXI_ADDR_W-1:0] s_axi_araddr,
    output logic                    s_axi_arvalid,
    input  logic                    s_axi_arready,
    input  logic [  AXI_DATA_W-1:0] s_axi_rdata,
    input  logic [             1:0] s_axi_rresp,
    input  logic                    s_axi_rvalid,
    output logic                    s_axi_rready,

    //=========================================================================
    // AXI Master Interface - Host memory access (FPGA reads/writes host)
    // Connect to: DMA engines, scatter-gather controllers, etc.
    // Bursts of up to 16 beats (128 B, one TLP), 8-byte beats, INCR, aligned
    // to 8 bytes; write strobes select the bytes (contiguous per burst).
    //=========================================================================
    input  logic [            63:0] m_axi_awaddr,
    input  logic [             7:0] m_axi_awlen,    // Burst length - 1 (max 15)
    input  logic [             2:0] m_axi_awsize,   // Beat size (ignored, uses 8 bytes)
    input  logic [             1:0] m_axi_awburst,  // Burst type (ignored)
    input  logic                    m_axi_awvalid,
    output logic                    m_axi_awready,
    input  logic [  AXI_DATA_W-1:0] m_axi_wdata,
    input  logic [AXI_DATA_W/8-1:0] m_axi_wstrb,
    input  logic                    m_axi_wlast,    // Last write beat (ignored)
    input  logic                    m_axi_wvalid,
    output logic                    m_axi_wready,
    output logic [             1:0] m_axi_bresp,
    output logic                    m_axi_bvalid,
    input  logic                    m_axi_bready,
    input  logic [            63:0] m_axi_araddr,
    input  logic [             7:0] m_axi_arlen,    // Burst length - 1 (max 15)
    input  logic [             2:0] m_axi_arsize,   // Beat size (ignored, uses 8 bytes)
    input  logic [             1:0] m_axi_arburst,  // Burst type (ignored)
    input  logic                    m_axi_arvalid,
    output logic                    m_axi_arready,
    output logic [  AXI_DATA_W-1:0] m_axi_rdata,
    output logic                    m_axi_rlast,    // Last read beat
    output logic [             1:0] m_axi_rresp,
    output logic                    m_axi_rvalid,
    input  logic                    m_axi_rready,

    //=========================================================================
    // MSI-X Interface (directly connects to interrupt controller)
    //=========================================================================
    input  logic        msix_valid,
    output logic        msix_ready,
    input  logic [63:0] msix_addr,
    input  logic [31:0] msix_data
);

  //=========================================================================
  // Credit Manager
  //=========================================================================
  logic tx_cpl_hdr_ok, tx_cpl_data_ok;
  logic tx_cpl_hdr_dec, tx_cpl_data_dec;

  rtile_crdt u_crdt (
      .clk,
      .rst_n,
      .rx_hcrdt_init,
      .rx_hcrdt_init_ack,
      .rx_hcrdt_update,
      .rx_hcrdt_update_cnt,
      .rx_dcrdt_init,
      .rx_dcrdt_init_ack,
      .rx_dcrdt_update,
      .rx_dcrdt_update_cnt,
      .tx_hcrdt_init,
      .tx_hcrdt_init_ack,
      .tx_hcrdt_update,
      .tx_hcrdt_update_cnt,
      .tx_dcrdt_init,
      .tx_dcrdt_init_ack,
      .tx_dcrdt_update,
      .tx_dcrdt_update_cnt,
      .tx_cpl_hdr_ok,
      .tx_cpl_data_ok,
      .tx_cpl_hdr_dec,
      .tx_cpl_data_dec,
      .tx_cpl_data_amt(12'd1),
      .init_done()
  );

  //=========================================================================
  // RX: Decode incoming TLPs
  //=========================================================================
  wire  [ 2:0] rx_fmt = hdr_fmt(rx_st_hdr);
  wire  [ 4:0] rx_type = hdr_type(rx_st_hdr);
  wire  [ 9:0] rx_len = hdr_len(rx_st_hdr);
  wire  [15:0] rx_rid = hdr_rid(rx_st_hdr);
  wire  [ 7:0] rx_tag = hdr_tag(rx_st_hdr);
  wire  [ 3:0] rx_fbe = hdr_fbe(rx_st_hdr);
  wire  [ 3:0] rx_lbe = hdr_lbe(rx_st_hdr);
  wire  [63:0] rx_addr = is_4dw(rx_fmt) ? hdr_addr64(rx_st_hdr) : {32'b0, hdr_addr32(rx_st_hdr)};

  wire         rx_is_mrd = rx_st_hvalid && rx_st_sop && (rx_type == 5'b00000) && !has_data(rx_fmt);
  wire         rx_is_mwr = rx_st_hvalid && rx_st_sop && (rx_type == 5'b00000) && has_data(rx_fmt);
  wire         rx_is_cpld = rx_st_hvalid && rx_st_sop && (rx_type == 5'b01010) && has_data(rx_fmt);

  wire  [ 7:0] cpl_rx_tag = rx_st_hdr[47:40];
  wire  [ 7:0] wstrb_from_be = {rx_lbe, rx_fbe};
  // 1-DW request to the upper DW of a 64-bit word (offset +4)
  wire         rx_dw1_hi = (rx_len == 10'd1) && rx_addr[2];

  //=========================================================================
  // Completer ID Auto-Capture
  // Capture our BDF from the first incoming TLP after link_up.
  // Host's Requester ID tells us our bus number (we're bus = host_bus + 1).
  //=========================================================================
  logic [15:0] completer_id;
  logic        completer_id_valid;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      completer_id <= 16'h0000;
      completer_id_valid <= 0;
    end else if (!link_up) begin
      // Reset on link down so we re-capture after re-enumeration
      completer_id_valid <= 0;
    end else if (!completer_id_valid && rx_st_hvalid && rx_st_sop) begin
      // First TLP after link_up - capture our BDF
      // Host's bus is rx_rid[15:8], we're typically on the next bus
      // Device and function are 0 for single-function endpoint
      completer_id <= {rx_rid[15:8] + 8'd1, 8'h00};
      completer_id_valid <= 1;
    end
  end

  //=========================================================================
  // Host Memory Read (AXI Master AR -> PCIe MRd -> CplD(s) -> AXI Master R)
  // Supports burst: arlen beats requested, receive (arlen+1)*2 DW in CplDs
  // R-Tile can return up to 8 DW (32 bytes) per CplD = 4 AXI beats
  //=========================================================================
  logic [63:0] host_mrd_addr;
  logic [ 7:0] host_mrd_len;  // Burst length - 1 (from arlen)
  logic [ 7:0] host_mrd_tag;
  logic        host_mrd_pending;  // Request waiting to be sent
  logic        host_mrd_inflight;  // MRd TLP sent, waiting for CplD(s)
  logic [ 7:0] host_mrd_beats_left;  // R beats remaining to send
  logic [ 7:0] host_mrd_beats_rcvd;  // CplD beats received so far

  // Buffer for received CplD data (up to 16 beats = 128 bytes). 5-bit
  // pointers: a full 16-beat read must not wrap wr_ptr back to rd_ptr.
  logic [63:0] host_mrd_buf                                                                   [16];
  logic [ 4:0] host_mrd_buf_wr_ptr;
  logic [ 4:0] host_mrd_buf_rd_ptr;

  // Completion(s) for the outstanding read: the first beat carries the
  // header and up to 8 DW, data-only beats continue up to EOP. Completions
  // may be split at RCB boundaries (PCIe 6.0 2.3.1.1) and arrive in address
  // order; each beat carries up to 4 QWs.
  logic        cpl_active;  // a CplD for host_mrd_tag is in progress
  logic [ 5:0] cpl_qw_left;  // QWs of that CplD not yet received
  wire         rx_cpl_first = host_mrd_inflight && rx_is_cpld && (cpl_rx_tag == host_mrd_tag);
  wire         rx_cpl_cont = cpl_active && rx_st_dvalid && !rx_st_hvalid;
  // QWs a CplD still carries: Length/2 on the header beat (DMA reads are
  // QW-aligned, so completions are whole QWs; at most 32 DW here)
  wire  [ 5:0] cpl_qw_avail = rx_cpl_first ? rx_len[6:1] : cpl_qw_left;
  wire  [ 2:0] cpl_qw_beat = (cpl_qw_avail > 6'd4) ? 3'd4 : cpl_qw_avail[2:0];

  // Track rlast
  logic        host_mrd_rlast_r;
  assign m_axi_rlast = host_mrd_rlast_r;

  // Registered handshake signals to break timing paths
  // These add 1 cycle latency but help timing closure at 500 MHz
  logic        ar_handshake_r;
  logic [63:0] ar_addr_r;
  logic [ 7:0] ar_len_r;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      ar_handshake_r <= 0;
      ar_addr_r <= 0;
      ar_len_r <= 0;
    end else begin
      ar_handshake_r <= m_axi_arvalid && m_axi_arready;
      if (m_axi_arvalid && m_axi_arready) begin
        ar_addr_r <= m_axi_araddr;
        ar_len_r  <= m_axi_arlen;
      end
    end
  end

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      m_axi_arready <= 1;
      m_axi_rvalid <= 0;
      m_axi_rresp <= AXI_OKAY;
      m_axi_rdata <= 0;
      host_mrd_pending <= 0;
      host_mrd_inflight <= 0;
      host_mrd_tag <= 0;
      host_mrd_len <= 0;
      host_mrd_beats_left <= 0;
      host_mrd_beats_rcvd <= 0;
      host_mrd_buf_wr_ptr <= 0;
      host_mrd_buf_rd_ptr <= 0;
      host_mrd_rlast_r <= 0;
      cpl_active <= 0;
      cpl_qw_left <= 0;
    end else begin
      // Accept new read request from AXI master (using registered handshake)
      if (ar_handshake_r && !host_mrd_pending && !host_mrd_inflight) begin
        host_mrd_addr <= ar_addr_r;
        host_mrd_len <= ar_len_r;
        host_mrd_pending <= 1;
        host_mrd_tag <= host_mrd_tag + 1;
        host_mrd_beats_left <= ar_len_r + 1;
        host_mrd_beats_rcvd <= 0;
        host_mrd_buf_wr_ptr <= 0;
        host_mrd_buf_rd_ptr <= 0;
      end

      // Deassert arready on handshake (combinational path ok - just setting ready)
      if (m_axi_arvalid && m_axi_arready && !host_mrd_pending && !host_mrd_inflight) begin
        m_axi_arready <= 0;
      end

      // TX sent the MRd TLP
      if (host_mrd_pending && host_mrd_ready_pulse) begin
        host_mrd_pending  <= 0;
        host_mrd_inflight <= 1;
      end

      // Receive CplD beats from the host: up to 4 QWs per beat
      if (rx_cpl_first || rx_cpl_cont) begin
        for (int i = 0; i < 4; i++)
        if (3'(i) < cpl_qw_beat)
          host_mrd_buf[host_mrd_buf_wr_ptr[3:0]+4'(i)] <= rx_st_data[i*64+:64];
        host_mrd_buf_wr_ptr <= host_mrd_buf_wr_ptr + 5'(cpl_qw_beat);
        host_mrd_beats_rcvd <= host_mrd_beats_rcvd + 8'(cpl_qw_beat);
        cpl_qw_left <= cpl_qw_avail - 6'(cpl_qw_beat);
        cpl_active <= !rx_st_eop && (cpl_qw_avail > 6'(cpl_qw_beat));
      end

      // Output R beats from buffer when available
      if (host_mrd_inflight && !m_axi_rvalid && host_mrd_buf_rd_ptr < host_mrd_buf_wr_ptr) begin
        m_axi_rdata <= host_mrd_buf[host_mrd_buf_rd_ptr[3:0]];
        m_axi_rvalid <= 1;
        host_mrd_rlast_r <= (host_mrd_beats_left == 1);
      end

      // AXI R handshake complete
      if (m_axi_rvalid && m_axi_rready) begin
        m_axi_rvalid <= 0;
        host_mrd_buf_rd_ptr <= host_mrd_buf_rd_ptr + 1;
        host_mrd_beats_left <= host_mrd_beats_left - 1;
        host_mrd_rlast_r <= 0;

        // All beats sent - ready for next request
        if (host_mrd_beats_left == 1) begin
          host_mrd_inflight <= 0;
          m_axi_arready <= 1;
        end
      end
    end
  end

  //=========================================================================
  // Host Memory Write (AXI Master AW+W -> PCIe MWr -> AXI Master B)
  // Supports burst: up to 16 beats buffered, sent as one MWr TLP (128 B)
  // with DW-exact length and First/Last DW BE from the first/last strobes
  //=========================================================================
  logic [63:0] host_mwr_addr;
  logic [7:0] host_mwr_len;  // Burst length - 1 (from awlen, max 15)
  logic [63:0] host_mwr_buf[16];  // Buffer for up to 16 beats (1024 bits)
  logic [4:0] host_mwr_buf_cnt;  // Beats buffered so far
  logic [7:0] host_mwr_first_strb;  // strobe of the first beat
  logic [7:0] host_mwr_last_strb;  // strobe of the last beat
  logic host_mwr_aw_rcvd;  // AW received
  logic host_mwr_pending;  // All beats received, ready to send TLP

  // Registered handshake signals for AW+W (consistency with AR)
  logic aw_handshake_r;
  logic [63:0] aw_addr_r;
  logic [7:0] aw_len_r;
  logic w_handshake_r;
  logic [63:0] w_data_r;
  logic [7:0] w_strb_r;
  logic w_last_r;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      aw_handshake_r <= 0;
      aw_addr_r <= 0;
      aw_len_r <= 0;
      w_handshake_r <= 0;
      w_data_r <= 0;
      w_strb_r <= 0;
      w_last_r <= 0;
    end else begin
      aw_handshake_r <= m_axi_awvalid && m_axi_awready;
      if (m_axi_awvalid && m_axi_awready) begin
        aw_addr_r <= m_axi_awaddr;
        aw_len_r  <= m_axi_awlen;
      end
      w_handshake_r <= m_axi_wvalid && m_axi_wready;
      if (m_axi_wvalid && m_axi_wready) begin
        w_data_r <= m_axi_wdata;
        w_strb_r <= m_axi_wstrb;
        w_last_r <= m_axi_wlast;
      end
    end
  end

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      m_axi_awready <= 1;
      m_axi_wready <= 1;
      m_axi_bvalid <= 0;
      m_axi_bresp <= AXI_OKAY;
      host_mwr_pending <= 0;
      host_mwr_aw_rcvd <= 0;
      host_mwr_len <= 0;
      host_mwr_buf_cnt <= 0;
      host_mwr_first_strb <= 0;
      host_mwr_last_strb <= 0;
    end else begin
      // Accept AW (address phase) - using registered handshake
      if (aw_handshake_r && !host_mwr_aw_rcvd && !host_mwr_pending) begin
        host_mwr_addr <= aw_addr_r;
        // Limit burst to 16 beats (128 B, one TLP)
        host_mwr_len <= (aw_len_r > 8'd15) ? 8'd15 : aw_len_r;
        host_mwr_aw_rcvd <= 1;
        host_mwr_buf_cnt <= 0;
      end

      // Deassert awready on handshake
      if (m_axi_awvalid && m_axi_awready && !host_mwr_aw_rcvd && !host_mwr_pending) begin
        m_axi_awready <= 0;
      end

      // Accept W beats - using registered handshake
      if (w_handshake_r && host_mwr_aw_rcvd && !host_mwr_pending) begin
        host_mwr_buf[host_mwr_buf_cnt[3:0]] <= w_data_r;
        host_mwr_buf_cnt <= host_mwr_buf_cnt + 1;
        if (host_mwr_buf_cnt == 5'd0) host_mwr_first_strb <= w_strb_r;
        host_mwr_last_strb <= w_strb_r;

        // Check if all beats received
        if (w_last_r || host_mwr_buf_cnt == host_mwr_len[4:0]) begin
          host_mwr_pending <= 1;
          host_mwr_aw_rcvd <= 0;
        end
      end

      // Deassert wready when last beat captured
      if (m_axi_wvalid && m_axi_wready && host_mwr_aw_rcvd && !host_mwr_pending) begin
        if (m_axi_wlast || host_mwr_buf_cnt == host_mwr_len[4:0]) begin
          m_axi_wready <= 0;
        end
      end

      // TX sent the MWr TLP - return B response
      if (host_mwr_pending && host_mwr_ready_pulse) begin
        host_mwr_pending <= 0;
        m_axi_bvalid <= 1;
      end

      // AXI B handshake complete
      if (m_axi_bvalid && m_axi_bready) begin
        m_axi_bvalid  <= 0;
        m_axi_awready <= 1;
        m_axi_wready  <= 1;
      end
    end
  end

  //=========================================================================
  // TX State Machine - Arbitrates between different TX sources
  //=========================================================================
  typedef enum logic [3:0] {
    TX_IDLE,
    TX_BAR_WR_ADDR,
    TX_BAR_WR_RESP,
    TX_BAR_RD_ADDR,
    TX_BAR_RD_DATA,
    TX_BAR_CPL,
    TX_SEND_CPL,
    TX_HOST_MRD,
    TX_HOST_MWR,
    TX_MSIX,
    TX_SEND          // Wait for tx_st_ready handshake
  } tx_state_e;

  tx_state_e tx_state;

  // Pulses to signal host memory request consumed by TX
  logic host_mrd_ready_pulse;
  logic host_mwr_ready_pulse;

  // BAR completion info (saved from RX)
  logic [15:0] bar_req_rid;
  logic [7:0] bar_req_tag;
  logic [6:0] bar_req_lower_addr;  // Lower addr for current CplD
  logic [9:0] bar_req_len;  // Original requested length in DWs
  logic [31:0] bar_req_addr;  // Current AXI read address
  logic [12:0] bar_bytes_remaining;  // Bytes still to complete (max 4KB = 4096)
  logic [511:0] bar_cpl_buffer;  // Accumulate up to 16 DW (64 B, one RCB block) per CplD
  logic [4:0] bar_dw_count;  // DWs collected for current CplD (0-16)
  logic [3:0] bar_req_fbe;  // First byte enable (from MRd)
  logic [3:0] bar_req_lbe;  // Last byte enable (from MRd)
  logic bar_first_cpl;  // Is this the first CplD?
  logic bar_dw1_hi;  // 1-DW read of the upper DW of a QW
  logic [4:0] bar_cpl_dw;  // DWs carried by the current CplD
  logic [63:0] bar_cpl_data;
  logic [1:0] bar_cpl_status;

  // TX arbitration fairness: BAR requests normally win in TX_IDLE, which let
  // back-to-back host BAR polling starve DMA TLPs forever. After a BAR request
  // is served while DMA TX work is pending, the next TX_IDLE slot belongs to
  // DMA (rx_st_ready is held low for that cycle).
  logic dma_turn;
  wire dma_tx_pending = host_mrd_pending || host_mwr_pending || msix_valid;

  // TX header/data registers (one TLP, up to 32 DW of payload)
  logic [127:0] tx_hdr_r;
  logic [1023:0] tx_data_r;

  // Host MWr TLP built from the buffered AXI beats and their strobes:
  // starts at the first DW with an enabled byte, ends at the last one.
  wire [4:0] mwr_beats = host_mwr_len[4:0] + 5'd1;  // 1..16
  wire mwr_start_hi = (host_mwr_first_strb[3:0] == 4'h0);
  wire mwr_end_lo = (host_mwr_last_strb[7:4] == 4'h0);
  wire [5:0] mwr_len_dw = {mwr_beats, 1'b0} - 6'(mwr_start_hi) - 6'(mwr_end_lo);
  wire [3:0] mwr_fbe = mwr_start_hi ? host_mwr_first_strb[7:4] : host_mwr_first_strb[3:0];
  wire       [   3:0] mwr_lbe = (mwr_len_dw == 6'd1) ? 4'h0 :
                                mwr_end_lo ? host_mwr_last_strb[3:0] : host_mwr_last_strb[7:4];
  wire [63:0] mwr_addr = {host_mwr_addr[63:3], mwr_start_hi, 2'b00};
  logic [1023:0] mwr_flat;
  always_comb begin
    for (int i = 0; i < 16; i++) mwr_flat[i*64+:64] = host_mwr_buf[i];
  end

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      tx_state <= TX_IDLE;
      s_axi_awvalid <= 0;
      s_axi_wvalid <= 0;
      s_axi_bready <= 0;
      s_axi_arvalid <= 0;
      s_axi_rready <= 0;
      tx_st_hvalid <= 0;
      tx_st_dvalid <= 0;
      tx_st_sop <= 0;
      tx_st_eop <= 0;
      tx_cpl_hdr_dec <= 0;
      tx_cpl_data_dec <= 0;
      msix_ready <= 0;
      host_mrd_ready_pulse <= 0;
      host_mwr_ready_pulse <= 0;
      // BAR request state
      bar_req_rid <= 0;
      bar_req_tag <= 0;
      bar_req_lower_addr <= 0;
      bar_req_len <= 0;
      bar_req_addr <= 0;
      bar_bytes_remaining <= 0;
      bar_cpl_buffer <= 0;
      bar_dw_count <= 0;
      bar_cpl_status <= 0;
      bar_req_fbe <= 0;
      bar_req_lbe <= 0;
      bar_first_cpl <= 0;
      bar_dw1_hi <= 0;
      bar_cpl_dw <= 0;
      dma_turn <= 0;
    end else begin
      tx_cpl_hdr_dec <= 0;
      tx_cpl_data_dec <= 0;
      msix_ready <= 0;
      host_mrd_ready_pulse <= 0;
      host_mwr_ready_pulse <= 0;

      case (tx_state)
        TX_IDLE: begin
          tx_st_hvalid <= 0;
          tx_st_dvalid <= 0;
          tx_st_sop <= 0;
          tx_st_eop <= 0;

          // Priority: BAR requests > Host MRd > Host MWr > MSI-X, except that
          // DMA gets the slot right after a BAR request (see dma_turn).
          if (dma_turn && dma_tx_pending) begin
            dma_turn <= 0;
            if (host_mrd_pending) tx_state <= TX_HOST_MRD;
            else if (host_mwr_pending) tx_state <= TX_HOST_MWR;
            else tx_state <= TX_MSIX;
          end else if (rx_is_mwr && rx_st_bar == 3'd0) begin
            dma_turn <= dma_tx_pending;
            s_axi_awaddr <= rx_addr[AXI_ADDR_W-1:0];
            s_axi_awvalid <= 1;
            // Payload DW0 is always in data[31:0]. A 1-DW write to the upper
            // DW of a QW (addr[2]=1, e.g. Linux writel) goes to lanes [7:4].
            if (rx_dw1_hi) begin
              s_axi_wdata <= {rx_st_data[31:0], rx_st_data[31:0]};
              s_axi_wstrb <= {rx_fbe, 4'b0000};
            end else begin
              s_axi_wdata <= rx_st_data[AXI_DATA_W-1:0];
              s_axi_wstrb <= wstrb_from_be;
            end
            s_axi_wvalid <= 1;
            tx_state <= TX_BAR_WR_ADDR;
          end else if (rx_is_mrd && rx_st_bar == 3'd0) begin
            dma_turn <= dma_tx_pending;
            bar_req_rid <= rx_rid;
            bar_req_tag <= rx_tag;
            bar_req_lower_addr <= rx_addr[6:0];
            bar_req_len <= rx_len;
            bar_req_addr <= rx_addr[AXI_ADDR_W-1:0];
            bar_req_fbe <= rx_fbe;
            bar_req_lbe <= rx_lbe;
            bar_first_cpl <= 1;
            bar_dw1_hi <= rx_dw1_hi;
            // Calculate total bytes: len * 4, adjusted by byte enables
            // For len=1: bytes = popcount(fbe)
            // For len>1: bytes = (len-2)*4 + popcount(fbe) + popcount(lbe)
            // Simplified: just use len*4 for now (full DWs)
            // len * 4 bytes; Length 0 encodes 1024 DW (4 KB)
            bar_bytes_remaining <= (rx_len == 10'd0) ? 13'd4096 : {1'b0, rx_len, 2'b00};
            bar_dw_count <= 0;
            bar_cpl_buffer <= '0;
            s_axi_araddr <= rx_addr[AXI_ADDR_W-1:0];
            s_axi_arvalid <= 1;
            tx_state <= TX_BAR_RD_ADDR;
          end else if (host_mrd_pending) begin
            tx_state <= TX_HOST_MRD;
          end else if (host_mwr_pending) begin
            tx_state <= TX_HOST_MWR;
          end else if (msix_valid) begin
            tx_state <= TX_MSIX;
          end
        end

        //-------------------------------------------------------------
        // BAR Write: Host writes to FPGA via PCIe MWr
        //-------------------------------------------------------------
        TX_BAR_WR_ADDR: begin
          if (s_axi_awready) s_axi_awvalid <= 0;
          if (s_axi_wready) s_axi_wvalid <= 0;
          if ((s_axi_awready || !s_axi_awvalid) && (s_axi_wready || !s_axi_wvalid)) begin
            s_axi_bready <= 1;
            tx_state <= TX_BAR_WR_RESP;
          end
        end

        TX_BAR_WR_RESP: begin
          if (s_axi_bvalid) begin
            s_axi_bready <= 0;
            tx_state <= TX_IDLE;
          end
        end

        //-------------------------------------------------------------
        // BAR Read: Host reads from FPGA via PCIe MRd -> CplD
        // Supports up to 4KB. Completions are split at the 64 B Read
        // Completion Boundary (PCIe 6.0 2.3.1.1): a request inside one 64 B
        // block gets one CplD, otherwise each CplD but the last ends on a
        // 64 B boundary (at most 16 DW each).
        //-------------------------------------------------------------
        TX_BAR_RD_ADDR: begin
          if (s_axi_arready) begin
            s_axi_arvalid <= 0;
            s_axi_rready <= 1;
            tx_state <= TX_BAR_RD_DATA;
          end
        end

        TX_BAR_RD_DATA: begin
          if (s_axi_rvalid) begin
            s_axi_rready   <= 0;
            bar_cpl_status <= s_axi_rresp;

            // Store 64-bit (2 DW = 8 bytes) data into QW slot dw_count/2
            // (0-7). A 1-DW read at offset +4 returns the upper DW as DW0.
            for (int q = 0; q < 8; q++)
            if (bar_dw_count[3:1] == 3'(q))
              bar_cpl_buffer[q*64+:64] <= (q == 0 && bar_dw1_hi) ?
                  {32'b0, s_axi_rdata[63:32]} : s_axi_rdata;

            bar_dw_count <= bar_dw_count + 5'd2;
            bar_req_addr <= bar_req_addr + 32'd8;

            // Send the CplD when this QW is the last of its 64 B block
            // (RCB) or all requested bytes have been read
            if (bar_req_addr[5:3] == 3'b111 ||
                {6'b0, bar_dw_count + 5'd2, 2'b00} >= bar_bytes_remaining) begin
              // Send this CplD
              tx_state <= TX_BAR_CPL;
            end else begin
              // Continue filling buffer
              s_axi_araddr <= bar_req_addr + 32'd8;
              s_axi_arvalid <= 1;
              tx_state <= TX_BAR_RD_ADDR;
            end
          end
        end

        TX_BAR_CPL: begin
          // DWs in this CplD: what was collected (whole 64-bit beats),
          // capped at the DWs still owed, so odd-length requests (e.g. a
          // 1-DW readl) get a CplD whose Length matches the request.
          logic [4:0] cpl_dw_this;
          cpl_dw_this = (bar_bytes_remaining[12:2] < {6'b0, bar_dw_count}) ?
              bar_bytes_remaining[6:2] : bar_dw_count;
          bar_cpl_dw <= cpl_dw_this;

          // Build CplD TLP header
          tx_st_sop <= 1;
          tx_st_eop <= 1;
          tx_st_hvalid <= 1;
          tx_st_dvalid <= 1;
          tx_cpl_hdr_dec <= 1;
          tx_cpl_data_dec <= 1;

          tx_hdr_r <= {
            // DW0: Fmt=010 (3DW+data), Type=01010 (CplD), Length in DW
            {
              3'b010, 5'b01010, 8'b0, 6'b0, 5'b0, cpl_dw_this
            },
            // DW1: Completer ID, Status, BCM=0, ByteCount (remaining bytes)
            {
              completer_id,
              (bar_cpl_status == AXI_OKAY) ? 3'b000 : 3'b001,
              1'b0,
              bar_bytes_remaining[11:0]  // 4096 encodes as 0
            },
            // DW2: Requester ID, Tag, Lower Address (for this CplD)
            {
              bar_req_rid, bar_req_tag, 1'b0, bar_req_lower_addr
            },
            32'b0
          };
          tx_data_r <= {512'b0, bar_cpl_buffer};
          tx_state <= TX_SEND_CPL;
        end

        TX_SEND_CPL: begin
          // Wait for tx_st_ready, then update counters
          if (tx_st_ready) begin
            tx_st_hvalid <= 0;
            tx_st_dvalid <= 0;
            tx_st_sop <= 0;
            tx_st_eop <= 0;

            // Update byte count (sent bar_cpl_dw * 4 bytes)
            bar_bytes_remaining <= bar_bytes_remaining - {6'b0, bar_cpl_dw, 2'b00};
            // Lower Address of the next CplD = first byte it carries
            bar_req_lower_addr <= bar_req_lower_addr + 7'({bar_cpl_dw, 2'b00});
            bar_first_cpl <= 0;

            // More data to read?
            if (bar_bytes_remaining > {6'b0, bar_cpl_dw, 2'b00}) begin
              // Reset buffer for next CplD
              bar_dw_count <= 0;
              bar_cpl_buffer <= '0;
              // Start next AXI read
              s_axi_araddr <= bar_req_addr;
              s_axi_arvalid <= 1;
              tx_state <= TX_BAR_RD_ADDR;
            end else begin
              // All done
              tx_state <= TX_IDLE;
            end
          end
        end

        //-------------------------------------------------------------
        // Host Memory Read: FPGA reads from host via PCIe MRd
        // Length = (arlen + 1) * 2 DW = (arlen + 1) * 8 bytes
        //-------------------------------------------------------------
        TX_HOST_MRD: begin
          // MRd (no data), Length = (arlen+1)*2 DW, BE F/F (QW aligned).
          // 3DW header below 4 GB, 4DW above (PCIe 6.0 2.2.4.1).
          tx_st_sop <= 1;
          tx_st_eop <= 1;
          tx_st_hvalid <= 1;
          tx_st_dvalid <= 0;
          host_mrd_ready_pulse <= 1;
          if (host_mrd_addr[63:32] == 32'b0) begin
            tx_hdr_r <= {
              {3'b000, 5'b00000, 8'b0, 6'b0, ({2'b0, host_mrd_len} + 10'd1) << 1},
              {completer_id, host_mrd_tag, 4'hF, 4'hF},
              {host_mrd_addr[31:2], 2'b00},
              32'b0
            };
          end else begin
            tx_hdr_r <= {
              {3'b001, 5'b00000, 8'b0, 6'b0, ({2'b0, host_mrd_len} + 10'd1) << 1},
              {completer_id, host_mrd_tag, 4'hF, 4'hF},
              host_mrd_addr[63:32],
              {host_mrd_addr[31:2], 2'b00}
            };
          end
          tx_data_r <= '0;
          tx_state  <= TX_SEND;
        end

        //-------------------------------------------------------------
        // Host Memory Write: FPGA writes to host via PCIe MWr
        // Length = (awlen + 1) * 2 DW, data from buffer
        //-------------------------------------------------------------
        TX_HOST_MWR: begin
          // MWr: payload from the first to the last DW with an enabled byte
          // (mwr_*), First/Last DW BE from the strobes. 3DW below 4 GB.
          tx_st_sop <= 1;
          tx_st_eop <= 1;
          tx_st_hvalid <= 1;
          tx_st_dvalid <= 1;
          host_mwr_ready_pulse <= 1;
          if (mwr_addr[63:32] == 32'b0) begin
            tx_hdr_r <= {
              {3'b010, 5'b00000, 8'b0, 6'b0, 4'b0, mwr_len_dw},
              {completer_id, 8'h00, mwr_lbe, mwr_fbe},
              {mwr_addr[31:2], 2'b00},
              32'b0
            };
          end else begin
            tx_hdr_r <= {
              {3'b011, 5'b00000, 8'b0, 6'b0, 4'b0, mwr_len_dw},
              {completer_id, 8'h00, mwr_lbe, mwr_fbe},
              mwr_addr[63:32],
              {mwr_addr[31:2], 2'b00}
            };
          end
          // Payload DW0 = first enabled DW: drop the low DW if it is empty
          tx_data_r <= mwr_start_hi ? {32'b0, mwr_flat[1023:32]} : mwr_flat;
          tx_state  <= TX_SEND;
        end

        //-------------------------------------------------------------
        // MSI-X: Send interrupt to host (1-DW posted MWr of Message Data)
        // PCIe rules: Length=1 requires Last BE=0000, and addresses below
        // 4 GB (x86 MSI window 0xFEExxxxx) must use the 3DW header.
        //-------------------------------------------------------------
        TX_MSIX: begin
          tx_st_sop <= 1;
          tx_st_eop <= 1;
          tx_st_hvalid <= 1;
          tx_st_dvalid <= 1;
          msix_ready <= 1;
          if (msix_addr[63:32] == 32'b0) begin
            tx_hdr_r <= {
              // DW0: Fmt=010 (3DW+data), Type=00000 (MWr), Length=1DW
              {
                3'b010, 5'b00000, 8'b0, 6'b0, 10'd1
              },
              // DW1: Requester ID (us), Tag=0, Last BE=0, First BE=F
              {
                completer_id, 8'h00, 4'h0, 4'hF
              },
              // DW2: Address[31:2], reserved
              {
                msix_addr[31:2], 2'b00
              },
              32'b0
            };
          end else begin
            tx_hdr_r <= {
              // DW0: Fmt=011 (4DW+data), Type=00000 (MWr), Length=1DW
              {
                3'b011, 5'b00000, 8'b0, 6'b0, 10'd1
              },
              // DW1: Requester ID (us), Tag=0, Last BE=0, First BE=F
              {
                completer_id, 8'h00, 4'h0, 4'hF
              },
              // DW2: Address[63:32]
              msix_addr[63:32],
              // DW3: Address[31:2], reserved
              {
                msix_addr[31:2], 2'b00
              }
            };
          end
          tx_data_r <= {992'b0, msix_data};
          tx_state  <= TX_SEND;
        end

        //-------------------------------------------------------------
        // TX_SEND: Wait for R-Tile to accept the TLP
        //-------------------------------------------------------------
        TX_SEND: begin
          if (tx_st_ready) begin
            // R-Tile accepted the TLP
            tx_st_hvalid <= 0;
            tx_st_dvalid <= 0;
            tx_st_sop <= 0;
            tx_st_eop <= 0;
            tx_state <= TX_IDLE;
          end
          // Keep valid signals asserted while waiting
        end
      endcase
    end
  end

  //=========================================================================
  // TX Output
  //=========================================================================
  assign tx_st_hdr   = tx_hdr_r;
  assign tx_st_data  = tx_data_r;

  // Only accept new RX TLPs when in IDLE state and it is not DMA's turn
  assign rx_st_ready = (tx_state == TX_IDLE) && !(dma_turn && dma_tx_pending);

endmodule
