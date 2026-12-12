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
//
// The AXI master port can be used by any module needing host memory access
// (DMA engines, scatter-gather controllers, etc.)
//-----------------------------------------------------------------------------
module pcie_axi_bridge
    import rtile_pkg::*;
#(
    parameter int AXI_ADDR_W = 32,
    parameter int AXI_DATA_W = 64
)(
    input  logic clk,
    input  logic rst_n,

    //=========================================================================
    // PCIe R-Tile Interface (directly connects to R-Tile IP)
    //=========================================================================
    input  logic [127:0] rx_st_hdr,
    input  logic [255:0] rx_st_data,
    input  logic         rx_st_sop,
    input  logic         rx_st_eop,
    input  logic         rx_st_hvalid,
    input  logic         rx_st_dvalid,
    input  logic [2:0]   rx_st_bar,
    output logic         rx_st_ready,

    output logic [127:0] tx_st_hdr,
    output logic [255:0] tx_st_data,
    output logic         tx_st_sop,
    output logic         tx_st_eop,
    output logic         tx_st_hvalid,
    output logic         tx_st_dvalid,
    input  logic         tx_st_ready,

    // Credits (directly connects to R-Tile IP)
    output logic [2:0]   rx_hcrdt_init,
    output logic [2:0]   rx_hcrdt_update,
    output logic [5:0]   rx_hcrdt_update_cnt,
    output logic [2:0]   rx_dcrdt_init,
    output logic [2:0]   rx_dcrdt_update,
    output logic [11:0]  rx_dcrdt_update_cnt,
    input  logic [2:0]   tx_hcrdt_init,
    output logic [2:0]   tx_hcrdt_init_ack,
    input  logic [2:0]   tx_hcrdt_update,
    input  logic [5:0]   tx_hcrdt_update_cnt,
    input  logic [2:0]   tx_dcrdt_init,
    output logic [2:0]   tx_dcrdt_init_ack,
    input  logic [2:0]   tx_dcrdt_update,
    input  logic [11:0]  tx_dcrdt_update_cnt,

    input  logic         link_up,
    input  logic [5:0]   ltssm_state,

    //=========================================================================
    // AXI Slave Interface - BAR access (host reads/writes FPGA)
    // Connect to: register files, SRAM, FIFOs, etc.
    //=========================================================================
    output logic [AXI_ADDR_W-1:0]   s_axi_awaddr,
    output logic                    s_axi_awvalid,
    input  logic                    s_axi_awready,
    output logic [AXI_DATA_W-1:0]   s_axi_wdata,
    output logic [AXI_DATA_W/8-1:0] s_axi_wstrb,
    output logic                    s_axi_wvalid,
    input  logic                    s_axi_wready,
    input  logic [1:0]              s_axi_bresp,
    input  logic                    s_axi_bvalid,
    output logic                    s_axi_bready,
    output logic [AXI_ADDR_W-1:0]   s_axi_araddr,
    output logic                    s_axi_arvalid,
    input  logic                    s_axi_arready,
    input  logic [AXI_DATA_W-1:0]   s_axi_rdata,
    input  logic [1:0]              s_axi_rresp,
    input  logic                    s_axi_rvalid,
    output logic                    s_axi_rready,

    //=========================================================================
    // AXI Master Interface - Host memory access (FPGA reads/writes host)
    // Connect to: DMA engines, scatter-gather controllers, etc.
    // Note: Burst signals accepted but currently treated as single-beat
    //=========================================================================
    input  logic [63:0]             m_axi_awaddr,
    input  logic [7:0]              m_axi_awlen,    // Burst length - 1 (ignored, treated as 0)
    input  logic [2:0]              m_axi_awsize,   // Beat size (ignored, uses 8 bytes)
    input  logic [1:0]              m_axi_awburst,  // Burst type (ignored)
    input  logic                    m_axi_awvalid,
    output logic                    m_axi_awready,
    input  logic [AXI_DATA_W-1:0]   m_axi_wdata,
    input  logic [AXI_DATA_W/8-1:0] m_axi_wstrb,
    input  logic                    m_axi_wlast,    // Last write beat (ignored)
    input  logic                    m_axi_wvalid,
    output logic                    m_axi_wready,
    output logic [1:0]              m_axi_bresp,
    output logic                    m_axi_bvalid,
    input  logic                    m_axi_bready,
    input  logic [63:0]             m_axi_araddr,
    input  logic [7:0]              m_axi_arlen,    // Burst length - 1 (ignored, treated as 0)
    input  logic [2:0]              m_axi_arsize,   // Beat size (ignored, uses 8 bytes)
    input  logic [1:0]              m_axi_arburst,  // Burst type (ignored)
    input  logic                    m_axi_arvalid,
    output logic                    m_axi_arready,
    output logic [AXI_DATA_W-1:0]   m_axi_rdata,
    output logic                    m_axi_rlast,    // Last read beat
    output logic [1:0]              m_axi_rresp,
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
        .clk, .rst_n,
        .rx_hcrdt_init, .rx_hcrdt_update, .rx_hcrdt_update_cnt,
        .rx_dcrdt_init, .rx_dcrdt_update, .rx_dcrdt_update_cnt,
        .tx_hcrdt_init, .tx_hcrdt_init_ack, .tx_hcrdt_update, .tx_hcrdt_update_cnt,
        .tx_dcrdt_init, .tx_dcrdt_init_ack, .tx_dcrdt_update, .tx_dcrdt_update_cnt,
        .rx_cpl_hdr_ret(1'b0), .rx_cpl_data_ret(1'b0), .rx_cpl_data_cnt(12'b0),
        .tx_cpl_hdr_ok, .tx_cpl_data_ok,
        .tx_cpl_hdr_dec, .tx_cpl_data_dec, .tx_cpl_data_amt(12'd1),
        .init_done()
    );

    //=========================================================================
    // RX: Decode incoming TLPs
    //=========================================================================
    wire [2:0]  rx_fmt  = hdr_fmt(rx_st_hdr);
    wire [4:0]  rx_type = hdr_type(rx_st_hdr);
    wire [9:0]  rx_len  = hdr_len(rx_st_hdr);
    wire [15:0] rx_rid  = hdr_rid(rx_st_hdr);
    wire [7:0]  rx_tag  = hdr_tag(rx_st_hdr);
    wire [3:0]  rx_fbe  = hdr_fbe(rx_st_hdr);
    wire [3:0]  rx_lbe  = hdr_lbe(rx_st_hdr);
    wire [63:0] rx_addr = is_4dw(rx_fmt) ? hdr_addr64(rx_st_hdr) : {32'b0, hdr_addr32(rx_st_hdr)};

    wire rx_is_mrd  = rx_st_hvalid && rx_st_sop && (rx_type == 5'b00000) && !has_data(rx_fmt);
    wire rx_is_mwr  = rx_st_hvalid && rx_st_sop && (rx_type == 5'b00000) && has_data(rx_fmt);
    wire rx_is_cpld = rx_st_hvalid && rx_st_sop && (rx_type == 5'b01010) && has_data(rx_fmt);

    wire [7:0] cpl_rx_tag = rx_st_hdr[47:40];
    wire [7:0] wstrb_from_be = {rx_lbe, rx_fbe};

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
    logic [7:0]  host_mrd_len;       // Burst length - 1 (from arlen)
    logic [7:0]  host_mrd_tag;
    logic        host_mrd_pending;   // Request waiting to be sent
    logic        host_mrd_inflight;  // MRd TLP sent, waiting for CplD(s)
    logic [7:0]  host_mrd_beats_left; // R beats remaining to send
    logic [7:0]  host_mrd_beats_rcvd; // CplD beats received so far
    
    // Buffer for received CplD data (up to 16 beats = 128 bytes)
    logic [63:0] host_mrd_buf [16];
    logic [3:0]  host_mrd_buf_wr_ptr;
    logic [3:0]  host_mrd_buf_rd_ptr;
    
    // Track rlast
    logic host_mrd_rlast_r;
    assign m_axi_rlast = host_mrd_rlast_r;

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
        end else begin
            // Accept new read request from AXI master
            if (m_axi_arvalid && m_axi_arready && !host_mrd_pending && !host_mrd_inflight) begin
                host_mrd_addr <= m_axi_araddr;
                host_mrd_len <= m_axi_arlen;
                host_mrd_pending <= 1;
                host_mrd_tag <= host_mrd_tag + 1;
                host_mrd_beats_left <= m_axi_arlen + 1;
                host_mrd_beats_rcvd <= 0;
                host_mrd_buf_wr_ptr <= 0;
                host_mrd_buf_rd_ptr <= 0;
                m_axi_arready <= 0;
            end

            // TX sent the MRd TLP
            if (host_mrd_pending && host_mrd_ready_pulse) begin
                host_mrd_pending <= 0;
                host_mrd_inflight <= 1;
            end

            // Receive CplD from host - may contain multiple DWs
            // CplD data layout: rx_st_data[63:0] = first QW, [127:64] = second QW, etc.
            if (host_mrd_inflight && rx_is_cpld && cpl_rx_tag == host_mrd_tag) begin
                // Store received data in buffer (up to 4 QWs per CplD)
                // CplD length is in rx_len (DW count), we get len/2 QWs
                if (host_mrd_beats_rcvd < host_mrd_len + 1) begin
                    host_mrd_buf[host_mrd_buf_wr_ptr] <= rx_st_data[63:0];
                    host_mrd_buf_wr_ptr <= host_mrd_buf_wr_ptr + 1;
                    host_mrd_beats_rcvd <= host_mrd_beats_rcvd + 1;
                end
                if (host_mrd_beats_rcvd + 1 < host_mrd_len + 1 && rx_len >= 4) begin
                    host_mrd_buf[host_mrd_buf_wr_ptr + 1] <= rx_st_data[127:64];
                    host_mrd_buf_wr_ptr <= host_mrd_buf_wr_ptr + 2;
                    host_mrd_beats_rcvd <= host_mrd_beats_rcvd + 2;
                end
                if (host_mrd_beats_rcvd + 2 < host_mrd_len + 1 && rx_len >= 6) begin
                    host_mrd_buf[host_mrd_buf_wr_ptr + 2] <= rx_st_data[191:128];
                    host_mrd_buf_wr_ptr <= host_mrd_buf_wr_ptr + 3;
                    host_mrd_beats_rcvd <= host_mrd_beats_rcvd + 3;
                end
                if (host_mrd_beats_rcvd + 3 < host_mrd_len + 1 && rx_len >= 8) begin
                    host_mrd_buf[host_mrd_buf_wr_ptr + 3] <= rx_st_data[255:192];
                    host_mrd_buf_wr_ptr <= host_mrd_buf_wr_ptr + 4;
                    host_mrd_beats_rcvd <= host_mrd_beats_rcvd + 4;
                end
            end
            
            // Output R beats from buffer when available
            if (host_mrd_inflight && !m_axi_rvalid && host_mrd_buf_rd_ptr < host_mrd_buf_wr_ptr) begin
                m_axi_rdata <= host_mrd_buf[host_mrd_buf_rd_ptr];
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
    // Supports burst: awlen beats buffered, sent as one MWr TLP
    // Max burst: 4 beats (32 bytes) to fit in 256-bit data bus
    //=========================================================================
    logic [63:0] host_mwr_addr;
    logic [7:0]  host_mwr_len;        // Burst length - 1 (from awlen)
    logic [63:0] host_mwr_buf [4];    // Buffer for up to 4 beats (256 bits)
    logic [2:0]  host_mwr_buf_cnt;    // Beats buffered so far
    logic        host_mwr_aw_rcvd;    // AW received
    logic        host_mwr_pending;    // All beats received, ready to send TLP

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
        end else begin
            // Accept AW (address phase)
            if (m_axi_awvalid && m_axi_awready && !host_mwr_aw_rcvd && !host_mwr_pending) begin
                host_mwr_addr <= m_axi_awaddr;
                // Limit burst to 4 beats (fits in one TLP data)
                host_mwr_len <= (m_axi_awlen > 3) ? 8'd3 : m_axi_awlen;
                host_mwr_aw_rcvd <= 1;
                host_mwr_buf_cnt <= 0;
                m_axi_awready <= 0;
            end

            // Accept W beats
            if (m_axi_wvalid && m_axi_wready && host_mwr_aw_rcvd && !host_mwr_pending) begin
                host_mwr_buf[host_mwr_buf_cnt[1:0]] <= m_axi_wdata;
                host_mwr_buf_cnt <= host_mwr_buf_cnt + 1;
                
                // Check if all beats received
                if (m_axi_wlast || host_mwr_buf_cnt == host_mwr_len) begin
                    host_mwr_pending <= 1;
                    host_mwr_aw_rcvd <= 0;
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
                m_axi_bvalid <= 0;
                m_axi_awready <= 1;
                m_axi_wready <= 1;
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
        TX_SEND       // Wait for tx_st_ready handshake
    } tx_state_e;

    tx_state_e tx_state;

    // Pulses to signal host memory request consumed by TX
    logic host_mrd_ready_pulse;
    logic host_mwr_ready_pulse;

    // BAR completion info (saved from RX)
    logic [15:0] bar_req_rid;
    logic [7:0]  bar_req_tag;
    logic [6:0]  bar_req_lower_addr;  // Lower addr for current CplD
    logic [9:0]  bar_req_len;         // Original requested length in DWs
    logic [31:0] bar_req_addr;        // Current AXI read address
    logic [11:0] bar_bytes_remaining; // Bytes still to complete (max 4KB = 4096)
    logic [255:0] bar_cpl_buffer;     // Accumulate up to 8 DW (32 bytes) per CplD
    logic [3:0]  bar_dw_count;        // DWs collected for current CplD (0-8)
    logic [3:0]  bar_req_fbe;         // First byte enable (from MRd)
    logic [3:0]  bar_req_lbe;         // Last byte enable (from MRd)
    logic        bar_first_cpl;       // Is this the first CplD?
    logic [63:0] bar_cpl_data;
    logic [1:0]  bar_cpl_status;

    // TX header/data registers
    logic [127:0] tx_hdr_r;
    logic [255:0] tx_data_r;  // Expanded for multi-DW CplD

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

                    // Priority: BAR requests > Host MRd > Host MWr > MSI-X
                    if (rx_is_mwr && rx_st_bar == 3'd0) begin
                        s_axi_awaddr <= rx_addr[AXI_ADDR_W-1:0];
                        s_axi_awvalid <= 1;
                        s_axi_wdata <= rx_st_data[AXI_DATA_W-1:0];
                        s_axi_wstrb <= wstrb_from_be;
                        s_axi_wvalid <= 1;
                        tx_state <= TX_BAR_WR_ADDR;
                    end
                    else if (rx_is_mrd && rx_st_bar == 3'd0) begin
                        bar_req_rid <= rx_rid;
                        bar_req_tag <= rx_tag;
                        bar_req_lower_addr <= rx_addr[6:0];
                        bar_req_len <= rx_len;
                        bar_req_addr <= rx_addr[AXI_ADDR_W-1:0];
                        bar_req_fbe <= rx_fbe;
                        bar_req_lbe <= rx_lbe;
                        bar_first_cpl <= 1;
                        // Calculate total bytes: len * 4, adjusted by byte enables
                        // For len=1: bytes = popcount(fbe)
                        // For len>1: bytes = (len-2)*4 + popcount(fbe) + popcount(lbe)
                        // Simplified: just use len*4 for now (full DWs)
                        bar_bytes_remaining <= {rx_len, 2'b00};  // len * 4 bytes
                        bar_dw_count <= 0;
                        bar_cpl_buffer <= 256'b0;
                        s_axi_araddr <= rx_addr[AXI_ADDR_W-1:0];
                        s_axi_arvalid <= 1;
                        tx_state <= TX_BAR_RD_ADDR;
                    end
                    else if (host_mrd_pending) begin
                        tx_state <= TX_HOST_MRD;
                    end
                    else if (host_mwr_pending) begin
                        tx_state <= TX_HOST_MWR;
                    end
                    else if (msix_valid) begin
                        tx_state <= TX_MSIX;
                    end
                end

                //-------------------------------------------------------------
                // BAR Write: Host writes to FPGA via PCIe MWr
                //-------------------------------------------------------------
                TX_BAR_WR_ADDR: begin
                    if (s_axi_awready) s_axi_awvalid <= 0;
                    if (s_axi_wready)  s_axi_wvalid <= 0;
                    if ((s_axi_awready || !s_axi_awvalid) &&
                        (s_axi_wready || !s_axi_wvalid)) begin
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
                // Supports up to 4KB by sending multiple 32-byte CplDs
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
                        s_axi_rready <= 0;
                        bar_cpl_status <= s_axi_rresp;

                        // Store 64-bit (2 DW = 8 bytes) data into buffer
                        case (bar_dw_count[2:1])  // Which 64-bit slot (0-3)
                            2'd0: bar_cpl_buffer[63:0]   <= s_axi_rdata;
                            2'd1: bar_cpl_buffer[127:64] <= s_axi_rdata;
                            2'd2: bar_cpl_buffer[191:128] <= s_axi_rdata;
                            2'd3: bar_cpl_buffer[255:192] <= s_axi_rdata;
                        endcase

                        bar_dw_count <= bar_dw_count + 4'd2;
                        bar_req_addr <= bar_req_addr + 32'd8;

                        // Buffer will be full after this (8 DW) or is this the last data?
                        // dw_count before update: 0,2,4,6 -> after: 2,4,6,8
                        // Send CplD when: buffer full (count will be 8) OR we've read all needed bytes
                        if (bar_dw_count == 4'd6 || {bar_dw_count + 4'd2, 2'b00} >= bar_bytes_remaining) begin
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
                    // Calculate bytes in this CplD (dw_count is what we collected)
                    // After last AXI read, bar_dw_count was updated
                    logic [5:0] cpl_bytes_this;
                    logic [3:0] cpl_dw_this;
                    cpl_dw_this = bar_dw_count;  // DWs collected
                    cpl_bytes_this = {cpl_dw_this, 2'b00};  // * 4

                    // Build CplD TLP header
                    tx_st_sop <= 1;
                    tx_st_eop <= 1;
                    tx_st_hvalid <= 1;
                    tx_st_dvalid <= 1;
                    tx_cpl_hdr_dec <= 1;
                    tx_cpl_data_dec <= 1;

                    tx_hdr_r <= {
                        // DW0: Fmt=010 (3DW+data), Type=01010 (CplD), Length in DW
                        {3'b010, 5'b01010, 8'b0, 6'b0, 6'b0, cpl_dw_this},
                        // DW1: Completer ID, Status, BCM=0, ByteCount (remaining bytes)
                        {completer_id, (bar_cpl_status == AXI_OKAY) ? 3'b000 : 3'b001, 1'b0, bar_bytes_remaining},
                        // DW2: Requester ID, Tag, Lower Address (for this CplD)
                        {bar_req_rid, bar_req_tag, 1'b0, bar_req_lower_addr},
                        32'b0
                    };
                    tx_data_r <= bar_cpl_buffer;
                    tx_state <= TX_SEND_CPL;
                end

                TX_SEND_CPL: begin
                    // Wait for tx_st_ready, then update counters
                    if (tx_st_ready) begin
                        tx_st_hvalid <= 0;
                        tx_st_dvalid <= 0;
                        tx_st_sop <= 0;
                        tx_st_eop <= 0;

                        // Update byte count (sent bar_dw_count * 4 bytes)
                        bar_bytes_remaining <= bar_bytes_remaining - {6'b0, bar_dw_count, 2'b00};
                        // Update lower addr for next CplD
                        bar_req_lower_addr <= bar_req_lower_addr + {bar_dw_count[2:0], 2'b00};
                        bar_first_cpl <= 0;

                        // More data to read?
                        if (bar_bytes_remaining > {6'b0, bar_dw_count, 2'b00}) begin
                            // Reset buffer for next CplD
                            bar_dw_count <= 0;
                            bar_cpl_buffer <= 256'b0;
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
                    // Build MRd TLP header (4DW, no data)
                    tx_st_sop <= 1;
                    tx_st_eop <= 1;
                    tx_st_hvalid <= 1;
                    tx_st_dvalid <= 0;
                    host_mrd_ready_pulse <= 1;
                    tx_hdr_r <= {
                        // DW0: Fmt=001 (4DW no data), Type=00000 (MRd), Length=(len+1)*2 DW
                        {3'b001, 5'b00000, 8'b0, 6'b0, ({2'b0, host_mrd_len} + 10'd1) << 1},
                        // DW1: Requester ID (us), Tag, First/Last BE
                        {completer_id, host_mrd_tag, 4'hF, 4'hF},
                        // DW2: Address[63:32]
                        host_mrd_addr[63:32],
                        // DW3: Address[31:2], reserved
                        {host_mrd_addr[31:2], 2'b00}
                    };
                    tx_data_r <= 256'b0;
                    tx_state <= TX_SEND;
                end

                //-------------------------------------------------------------
                // Host Memory Write: FPGA writes to host via PCIe MWr
                // Length = (awlen + 1) * 2 DW, data from buffer
                //-------------------------------------------------------------
                TX_HOST_MWR: begin
                    // Build MWr TLP header (4DW with data)
                    tx_st_sop <= 1;
                    tx_st_eop <= 1;
                    tx_st_hvalid <= 1;
                    tx_st_dvalid <= 1;
                    host_mwr_ready_pulse <= 1;
                    tx_hdr_r <= {
                        // DW0: Fmt=011 (4DW+data), Type=00000 (MWr), Length=(len+1)*2 DW
                        {3'b011, 5'b00000, 8'b0, 6'b0, ({2'b0, host_mwr_len} + 10'd1) << 1},
                        // DW1: Requester ID (us), Tag=0, First/Last BE
                        {completer_id, 8'h00, 4'hF, 4'hF},
                        // DW2: Address[63:32]
                        host_mwr_addr[63:32],
                        // DW3: Address[31:2], reserved
                        {host_mwr_addr[31:2], 2'b00}
                    };
                    // Pack buffer into tx_data (up to 4 QWs = 256 bits)
                    tx_data_r <= {host_mwr_buf[3], host_mwr_buf[2], host_mwr_buf[1], host_mwr_buf[0]};
                    tx_state <= TX_SEND;
                end

                //-------------------------------------------------------------
                // MSI-X: Send interrupt to host
                //-------------------------------------------------------------
                TX_MSIX: begin
                    // Build MSI-X MWr TLP header (4DW with 1DW data)
                    tx_st_sop <= 1;
                    tx_st_eop <= 1;
                    tx_st_hvalid <= 1;
                    tx_st_dvalid <= 1;
                    msix_ready <= 1;
                    tx_hdr_r <= {
                        // DW0: Fmt=011 (4DW+data), Type=00000 (MWr), Length=1DW
                        {3'b011, 5'b00000, 8'b0, 6'b0, 10'd1},
                        // DW1: Requester ID (us), Tag=0, First/Last BE
                        {completer_id, 8'h00, 4'hF, 4'hF},
                        // DW2: MSI-X address[63:32]
                        msix_addr[63:32],
                        // DW3: MSI-X address[31:2], reserved
                        {msix_addr[31:2], 2'b00}
                    };
                    tx_data_r <= {224'b0, msix_data};
                    tx_state <= TX_SEND;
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
    assign tx_st_hdr = tx_hdr_r;
    assign tx_st_data = tx_data_r;

    // Only accept new RX TLPs when in IDLE state
    assign rx_st_ready = (tx_state == TX_IDLE);

endmodule
