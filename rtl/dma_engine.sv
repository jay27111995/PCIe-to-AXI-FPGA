//-----------------------------------------------------------------------------
// dma_engine_burst.sv - DMA controller with burst support
//
// Supports configurable burst lengths for higher throughput.
// Default burst: 8 beats = 64 bytes (1 cache line)
//
// Register Map (AXI slave):
//   0x00: ctrl       - [0]=start, [1]=dir (0=H2C, 1=C2H), [2]=irq_en
//   0x08: status     - [0]=busy, [1]=done, [2]=error
//   0x10: host_addr  - 64-bit host memory address
//   0x18: local_addr - 32-bit local RAM address
//   0x20: length     - bytes to transfer
//   0x28: burst_len  - burst length in beats (1-16, default 8)
//-----------------------------------------------------------------------------
module dma_engine
    import rtile_pkg::*;
#(
    parameter int DEFAULT_BURST_LEN = 8  // 8 beats = 64 bytes
)(
    input logic clk,
    input logic rst_n,

    // AXI Slave - config registers (unchanged interface)
    input  logic [31:0]  s_axi_awaddr,
    input  logic         s_axi_awvalid,
    output logic         s_axi_awready,
    input  logic [63:0]  s_axi_wdata,
    input  logic [7:0]   s_axi_wstrb,
    input  logic         s_axi_wvalid,
    output logic         s_axi_wready,
    output logic [1:0]   s_axi_bresp,
    output logic         s_axi_bvalid,
    input  logic         s_axi_bready,
    input  logic [31:0]  s_axi_araddr,
    input  logic         s_axi_arvalid,
    output logic         s_axi_arready,
    output logic [63:0]  s_axi_rdata,
    output logic [1:0]   s_axi_rresp,
    output logic         s_axi_rvalid,
    input  logic         s_axi_rready,

    // AXI4 Master - local RAM (with burst support)
    output logic [31:0]  m_local_awaddr,
    output logic [7:0]   m_local_awlen,
    output logic [2:0]   m_local_awsize,
    output logic [1:0]   m_local_awburst,
    output logic         m_local_awvalid,
    input  logic         m_local_awready,
    output logic [63:0]  m_local_wdata,
    output logic [7:0]   m_local_wstrb,
    output logic         m_local_wlast,
    output logic         m_local_wvalid,
    input  logic         m_local_wready,
    input  logic [1:0]   m_local_bresp,
    input  logic         m_local_bvalid,
    output logic         m_local_bready,
    output logic [31:0]  m_local_araddr,
    output logic [7:0]   m_local_arlen,
    output logic [2:0]   m_local_arsize,
    output logic [1:0]   m_local_arburst,
    output logic         m_local_arvalid,
    input  logic         m_local_arready,
    input  logic [63:0]  m_local_rdata,
    input  logic [1:0]   m_local_rresp,
    input  logic         m_local_rlast,
    input  logic         m_local_rvalid,
    output logic         m_local_rready,

    // AXI4 Master - host memory (with burst support)
    output logic [63:0]  m_host_awaddr,
    output logic [7:0]   m_host_awlen,
    output logic [2:0]   m_host_awsize,
    output logic [1:0]   m_host_awburst,
    output logic         m_host_awvalid,
    input  logic         m_host_awready,
    output logic [63:0]  m_host_wdata,
    output logic [7:0]   m_host_wstrb,
    output logic         m_host_wlast,
    output logic         m_host_wvalid,
    input  logic         m_host_wready,
    input  logic [1:0]   m_host_bresp,
    input  logic         m_host_bvalid,
    output logic         m_host_bready,
    output logic [63:0]  m_host_araddr,
    output logic [7:0]   m_host_arlen,
    output logic [2:0]   m_host_arsize,
    output logic [1:0]   m_host_arburst,
    output logic         m_host_arvalid,
    input  logic         m_host_arready,
    input  logic [63:0]  m_host_rdata,
    input  logic [1:0]   m_host_rresp,
    input  logic         m_host_rlast,
    input  logic         m_host_rvalid,
    output logic         m_host_rready,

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

    wire start = ctrl_reg[0];
    wire dir = ctrl_reg[1];     // 0=H2C, 1=C2H
    wire irq_en = ctrl_reg[2];

    // Engine status
    logic h2c_busy, h2c_done;
    logic c2h_busy, c2h_done;
    wire busy = h2c_busy | c2h_busy;
    wire done = h2c_done | c2h_done;

    // Latch done status
    logic done_latch;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            done_latch <= 0;
        end else begin
            if (done && !done_latch)
                done_latch <= 1;
            else if (s_axi_arvalid && s_axi_arready && s_axi_araddr[7:0] == 8'h08)
                done_latch <= 0;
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
            burst_len_reg <= DEFAULT_BURST_LEN;
            s_axi_awready <= 1;
            s_axi_wready <= 1;
            s_axi_bvalid <= 0;
            s_axi_bresp <= AXI_OKAY;
        end else begin
            if (start && !busy)
                ctrl_reg[0] <= 0;

            if (s_axi_awvalid && s_axi_wvalid && s_axi_awready) begin
                case (s_axi_awaddr[7:0])
                    8'h00: ctrl_reg <= s_axi_wdata[31:0];
                    8'h10: host_addr <= s_axi_wdata;
                    8'h18: local_addr <= s_axi_wdata[31:0];
                    8'h20: length_reg <= s_axi_wdata[31:0];
                    8'h28: burst_len_reg <= (s_axi_wdata[7:0] == 0) ? 8'd1 : 
                                            (s_axi_wdata[7:0] > 16) ? 8'd16 : s_axi_wdata[7:0];
                endcase
                s_axi_awready <= 0;
                s_axi_wready <= 0;
                s_axi_bvalid <= 1;
            end

            if (s_axi_bvalid && s_axi_bready) begin
                s_axi_bvalid <= 0;
                s_axi_awready <= 1;
                s_axi_wready <= 1;
            end
        end
    end

    // Register read
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            s_axi_arready <= 1;
            s_axi_rvalid <= 0;
            s_axi_rresp <= AXI_OKAY;
            s_axi_rdata <= 0;
        end else begin
            if (s_axi_arvalid && s_axi_arready) begin
                case (s_axi_araddr[7:0])
                    8'h00: s_axi_rdata <= {32'b0, ctrl_reg};
                    8'h08: s_axi_rdata <= {32'b0, status_reg};
                    8'h10: s_axi_rdata <= host_addr;
                    8'h18: s_axi_rdata <= {32'b0, local_addr};
                    8'h20: s_axi_rdata <= {32'b0, length_reg};
                    8'h28: s_axi_rdata <= {56'b0, burst_len_reg};
                    default: s_axi_rdata <= 64'hDEAD_DEAD;
                endcase
                s_axi_arready <= 0;
                s_axi_rvalid <= 1;
            end

            if (s_axi_rvalid && s_axi_rready) begin
                s_axi_rvalid <= 0;
                s_axi_arready <= 1;
            end
        end
    end

    //=========================================================================
    // Interrupt Request
    //=========================================================================
    logic done_r;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            irq_req <= 0;
            done_r <= 0;
        end else begin
            done_r <= done;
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
        // Host write (AXI4)
        .m_host_awaddr,
        .m_host_awlen,
        .m_host_awsize,
        .m_host_awburst,
        .m_host_awvalid,
        .m_host_awready,
        .m_host_wdata,
        .m_host_wstrb,
        .m_host_wlast,
        .m_host_wvalid,
        .m_host_wready,
        .m_host_bresp,
        .m_host_bvalid,
        .m_host_bready
    );

endmodule

//=============================================================================
// H2C Burst Engine: Host → FPGA
// Reads burst from host, writes burst to local RAM
//=============================================================================
module dma_h2c (
    input  logic        clk,
    input  logic        rst_n,

    input  logic        start,
    input  logic [63:0] host_addr,
    input  logic [31:0] local_addr,
    input  logic [31:0] length,
    input  logic [7:0]  burst_len,      // Beats per burst (1-16)
    output logic        busy,
    output logic        done,

    // AXI4 Master - read from host
    output logic [63:0] m_host_araddr,
    output logic [7:0]  m_host_arlen,
    output logic [2:0]  m_host_arsize,
    output logic [1:0]  m_host_arburst,
    output logic        m_host_arvalid,
    input  logic        m_host_arready,
    input  logic [63:0] m_host_rdata,
    input  logic [1:0]  m_host_rresp,
    input  logic        m_host_rlast,
    input  logic        m_host_rvalid,
    output logic        m_host_rready,

    // AXI4 Master - write to local
    output logic [31:0] m_local_awaddr,
    output logic [7:0]  m_local_awlen,
    output logic [2:0]  m_local_awsize,
    output logic [1:0]  m_local_awburst,
    output logic        m_local_awvalid,
    input  logic        m_local_awready,
    output logic [63:0] m_local_wdata,
    output logic [7:0]  m_local_wstrb,
    output logic        m_local_wlast,
    output logic        m_local_wvalid,
    input  logic        m_local_wready,
    input  logic [1:0]  m_local_bresp,
    input  logic        m_local_bvalid,
    output logic        m_local_bready
);

    // Data buffer for burst (max 16 beats)
    logic [63:0] data_buf [16];
    logic [3:0]  buf_wr_ptr, buf_rd_ptr;
    logic [4:0]  beats_buffered;

    typedef enum logic [3:0] {
        IDLE,
        CALC_BURST,     // Calculate burst size for this iteration
        RD_ADDR,        // Issue read address to host
        RD_DATA,        // Receive read data burst
        WR_ADDR,        // Issue write address to local
        WR_DATA,        // Send write data burst
        WR_RESP,        // Wait for write response
        NEXT_BURST,     // Prepare for next burst
        DONE_STATE
    } state_e;

    state_e state;
    logic [63:0] cur_host;
    logic [31:0] cur_local;
    logic [31:0] bytes_left;
    logic [7:0]  cur_burst_len;    // Actual burst length for current iteration
    logic [7:0]  beats_to_read;
    logic [7:0]  beats_to_write;

    assign busy = (state != IDLE) && (state != DONE_STATE);
    assign done = (state == DONE_STATE);

    // Fixed AXI parameters
    assign m_host_arsize = 3'b011;   // 8 bytes per beat
    assign m_host_arburst = 2'b01;   // INCR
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
                        cur_burst_len <= ((bytes_left + 7) >> 3);
                    end
                    
                    buf_wr_ptr <= 0;
                    buf_rd_ptr <= 0;
                    beats_buffered <= 0;
                    state <= RD_ADDR;
                end

                RD_ADDR: begin
                    m_host_araddr <= cur_host;
                    // Bridge supports burst up to 16 beats, but limit to 4 for efficiency
                    // (4 beats = 32 bytes fits in one CplD)
                    m_host_arlen <= (cur_burst_len > 4) ? 8'd3 : (cur_burst_len - 1);
                    m_host_arvalid <= 1;
                    beats_to_read <= (cur_burst_len > 4) ? 8'd4 : cur_burst_len;
                    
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
                        
                        // Check for last beat (rlast) or beat count
                        if (m_host_rlast || beats_to_read == 1) begin
                            m_host_rready <= 0;
                            // Check if we have all beats for this burst
                            if (beats_buffered + 1 >= cur_burst_len) begin
                                state <= WR_ADDR;
                            end else begin
                                // Need more data from host, issue another read
                                cur_host <= cur_host + ({24'b0, beats_buffered + 1} << 3);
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
                        
                        // Update pointers - bytes_transferred = cur_burst_len * 8
                        cur_host <= cur_host + ({24'b0, cur_burst_len} << 3);
                        cur_local <= cur_local + ({24'b0, cur_burst_len} << 3);
                        
                        if (bytes_left <= ({24'b0, cur_burst_len} << 3))
                            state <= DONE_STATE;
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
    input  logic        clk,
    input  logic        rst_n,

    input  logic        start,
    input  logic [63:0] host_addr,
    input  logic [31:0] local_addr,
    input  logic [31:0] length,
    input  logic [7:0]  burst_len,
    output logic        busy,
    output logic        done,

    // AXI4 Master - read from local
    output logic [31:0] m_local_araddr,
    output logic [7:0]  m_local_arlen,
    output logic [2:0]  m_local_arsize,
    output logic [1:0]  m_local_arburst,
    output logic        m_local_arvalid,
    input  logic        m_local_arready,
    input  logic [63:0] m_local_rdata,
    input  logic [1:0]  m_local_rresp,
    input  logic        m_local_rlast,
    input  logic        m_local_rvalid,
    output logic        m_local_rready,

    // AXI4 Master - write to host
    output logic [63:0] m_host_awaddr,
    output logic [7:0]  m_host_awlen,
    output logic [2:0]  m_host_awsize,
    output logic [1:0]  m_host_awburst,
    output logic        m_host_awvalid,
    input  logic        m_host_awready,
    output logic [63:0] m_host_wdata,
    output logic [7:0]  m_host_wstrb,
    output logic        m_host_wlast,
    output logic        m_host_wvalid,
    input  logic        m_host_wready,
    input  logic [1:0]  m_host_bresp,
    input  logic        m_host_bvalid,
    output logic        m_host_bready
);

    // Data buffer for burst (max 16 beats)
    logic [63:0] data_buf [16];
    logic [3:0]  buf_wr_ptr, buf_rd_ptr;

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
    logic [7:0]  cur_burst_len;
    logic [7:0]  beats_to_read;
    logic [7:0]  beats_to_write;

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
                    if (((bytes_left + 7) >> 3) >= burst_len)
                        cur_burst_len <= burst_len;
                    else
                        cur_burst_len <= ((bytes_left + 7) >> 3);
                    
                    buf_wr_ptr <= 0;
                    buf_rd_ptr <= 0;
                    state <= RD_ADDR;
                end

                RD_ADDR: begin
                    m_local_araddr <= cur_local;
                    m_local_arlen <= cur_burst_len - 1;
                    m_local_arvalid <= 1;
                    beats_to_read <= cur_burst_len;
                    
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
                    if (buf_wr_ptr - buf_rd_ptr >= 4) begin
                        m_host_awlen <= 8'd3;  // 4 beats
                        beats_to_write <= 8'd4;
                    end else begin
                        m_host_awlen <= buf_wr_ptr - buf_rd_ptr - 1;
                        beats_to_write <= buf_wr_ptr - buf_rd_ptr;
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
                            m_host_wdata <= data_buf[buf_rd_ptr];
                            m_host_wvalid <= 1;
                            m_host_wlast <= (beats_to_write == 1);
                        end
                    end
                    
                    // W beat accepted
                    if (m_host_wvalid && m_host_wready) begin
                        buf_rd_ptr <= buf_rd_ptr + 1;
                        beats_to_write <= beats_to_write - 1;
                        
                        if (m_host_wlast) begin
                            m_host_wvalid <= 0;
                            m_host_wlast <= 0;
                            m_host_bready <= 1;
                            state <= WR_RESP;
                        end else begin
                            // Send next beat
                            m_host_wdata <= data_buf[buf_rd_ptr + 1];
                            m_host_wlast <= (beats_to_write == 2);
                        end
                    end
                end

                WR_RESP: begin
                    if (m_host_bvalid && m_host_bready) begin
                        m_host_bready <= 0;
                        // Update host address by bytes written (beats * 8)
                        cur_host <= cur_host + ({24'b0, m_host_awlen + 1} << 3);
                        
                        // Check if more beats in buffer to write
                        if (buf_rd_ptr < buf_wr_ptr) begin
                            // More data in buffer, issue another write burst
                            state <= WR_ADDR;
                        end else begin
                            // Buffer empty, update counters and check if done
                            // bytes_transferred = cur_burst_len * 8
                            cur_local <= cur_local + ({24'b0, cur_burst_len} << 3);
                            
                            if (bytes_left <= ({24'b0, cur_burst_len} << 3))
                                state <= DONE_STATE;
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
