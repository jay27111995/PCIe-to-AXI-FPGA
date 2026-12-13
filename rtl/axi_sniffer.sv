//-----------------------------------------------------------------------------
// axi_sniffer.sv - AXI4 Bus Trace with Burst Support
//
// Direct 64-bit AXI interface - host reads RAM directly.
// Used for both AXI Slave (BAR access) and AXI Master (DMA) sniffing.
//
// Memory Map (0x000-0x7FF within sniffer region):
//   0x000: control/status  - write [0]=start, [1]=stop, [2]=clear
//                          - read  [0]=running, [1]=full
//   0x008: write_ptr       - [5:0] current entry (0-63)
//   0x010: entry_count     - [6:0] entries captured
//   0x018: aw_count        - AW transactions seen
//   0x020: ar_count        - AR transactions seen
//   0x028: timestamp       - current global timestamp
//   0x030-0x03F: reserved
//   0x040-0x7FF: trace entries (64 entries x 32 bytes each)
//
// Trace entry format (256 bits = 4 QWs = 32 bytes):
//   QW0 [63:0]:    {24'b0, arlen/awlen[7:0], addr[31:0]}
//   QW1 [127:64]:  data[63:0]
//   QW2 [191:128]: {beat_num[15:0], timestamp[31:0], 16'b0}
//   QW3 [255:192]: {48'b0, last, channel, phase[1:0], strb_resp[7:0]}
//
// Channel: 0=Write, 1=Read
// Phase: 0=addr (AW/AR), 1=data (W/Rdata), 2=resp (B)
// last: wlast or rlast flag
//-----------------------------------------------------------------------------
module axi_sniffer #(
    parameter DEPTH = 64
)(
    input  logic        clk,
    input  logic        rst_n,

    // Global timestamp
    input  logic [31:0] global_timestamp,

    // Snoop AXI Write Channel (AXI4 with burst)
    input  logic [31:0] axi_awaddr,
    input  logic [7:0]  axi_awlen,     // Burst length - 1
    input  logic        axi_awvalid,
    input  logic        axi_awready,
    input  logic [63:0] axi_wdata,
    input  logic [7:0]  axi_wstrb,
    input  logic        axi_wlast,     // Last write beat
    input  logic        axi_wvalid,
    input  logic        axi_wready,
    input  logic [1:0]  axi_bresp,
    input  logic        axi_bvalid,
    input  logic        axi_bready,

    // Snoop AXI Read Channel (AXI4 with burst)
    input  logic [31:0] axi_araddr,
    input  logic [7:0]  axi_arlen,     // Burst length - 1
    input  logic        axi_arvalid,
    input  logic        axi_arready,
    input  logic [63:0] axi_rdata,
    input  logic [1:0]  axi_rresp,
    input  logic        axi_rlast,     // Last read beat
    input  logic        axi_rvalid,
    input  logic        axi_rready,

    // AXI-lite interface (directly from bridge)
    input  logic [12:0] s_araddr,
    input  logic        s_arvalid,
    output logic        s_arready,
    output logic [63:0] s_rdata,
    output logic        s_rvalid,
    input  logic        s_rready,

    input  logic [12:0] s_awaddr,
    input  logic [63:0] s_wdata,
    input  logic        s_awvalid,
    input  logic        s_wvalid,
    output logic        s_awready,
    output logic        s_wready,
    output logic        s_bvalid,
    input  logic        s_bready
);

    localparam PTR_W = $clog2(DEPTH);
    localparam RAM_ADDR_W = PTR_W + 2;  // Entry index + QW index

    //=========================================================================
    // State registers
    //=========================================================================
    logic running;
    logic full;
    logic [PTR_W-1:0] write_ptr;
    logic [PTR_W:0] entry_count;
    logic [31:0] aw_count, ar_count;

    // Pending AW info for pairing with W beats
    logic [31:0] pending_awaddr;
    logic [7:0]  pending_awlen;
    logic        pending_awvalid;
    logic [15:0] wr_beat_num;      // Current write beat number

    // Pending AR info for pairing with R beats
    logic [31:0] pending_araddr;
    logic [7:0]  pending_arlen;
    logic        pending_arvalid;
    logic [15:0] rd_beat_num;      // Current read beat number

    //=========================================================================
    // Trace RAM: DEPTH entries x 4 QWs = DEPTH*4 x 64-bit words
    // Use M20K block RAM for timing closure at high depths
    //=========================================================================
    (* ramstyle = "M20K" *)
    logic [63:0] trace_ram [0:DEPTH*4-1];

    // Block RAM read port - registered address and data
    logic [RAM_ADDR_W-1:0] ram_rd_addr;
    logic [63:0] ram_rd_data;

    // Synchronous read for block RAM inference
    always_ff @(posedge clk) begin
        ram_rd_data <= trace_ram[ram_rd_addr];
    end

    //=========================================================================
    // AXI Transaction Detection
    //=========================================================================
    wire aw_handshake = axi_awvalid && axi_awready;
    wire w_handshake  = axi_wvalid  && axi_wready;
    wire b_handshake  = axi_bvalid  && axi_bready;
    wire ar_handshake = axi_arvalid && axi_arready;
    wire r_handshake  = axi_rvalid  && axi_rready;

    wire capture_ok = running && !full;

    //=========================================================================
    // Capture logic
    // Channel encoding: 0=write, 1=read
    // Phase encoding: 0=addr/req (AW/AR), 1=data (W/Rdata), 2=resp (B)
    //=========================================================================
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            running <= 0;
            full <= 0;
            write_ptr <= 0;
            entry_count <= 0;
            aw_count <= 0;
            ar_count <= 0;
            pending_awaddr <= 0;
            pending_awlen <= 0;
            pending_awvalid <= 0;
            pending_araddr <= 0;
            pending_arlen <= 0;
            pending_arvalid <= 0;
            wr_beat_num <= 0;
            rd_beat_num <= 0;
        end else begin
            //=================================================================
            // Write Channel Tracking
            //=================================================================
            
            // Track AW for pairing with W beats
            if (aw_handshake) begin
                pending_awaddr <= axi_awaddr;
                pending_awlen <= axi_awlen;
                pending_awvalid <= 1;
                aw_count <= aw_count + 1;
                wr_beat_num <= 0;
                
                // Capture AW phase
                if (capture_ok) begin
                    trace_ram[{write_ptr, 2'd0}] <= {24'b0, axi_awlen, axi_awaddr};
                    trace_ram[{write_ptr, 2'd1}] <= 64'b0;  // No data for AW
                    trace_ram[{write_ptr, 2'd2}] <= {16'b0, global_timestamp, 16'b0};
                    trace_ram[{write_ptr, 2'd3}] <= {48'b0, 1'b0, 1'b0, 2'd0, 8'b0};  // ch=0(W), phase=0(addr)
                    write_ptr <= write_ptr + 1;
                    if (entry_count < DEPTH) entry_count <= entry_count + 1;
                    if (write_ptr == PTR_W'(DEPTH - 1)) full <= 1;
                end
            end

            // Capture write data beats
            // Note: Use axi_awlen if AW is happening on same cycle (pending not yet updated)
            if (w_handshake && capture_ok) begin
                logic [7:0] wr_len;
                logic [31:0] wr_addr;
                wr_len = aw_handshake ? axi_awlen : pending_awlen;
                wr_addr = (aw_handshake ? axi_awaddr : pending_awaddr) + {21'b0, wr_beat_num[7:0], 3'b0};
                trace_ram[{write_ptr, 2'd0}] <= {24'b0, wr_len, wr_addr};
                trace_ram[{write_ptr, 2'd1}] <= axi_wdata;
                trace_ram[{write_ptr, 2'd2}] <= {wr_beat_num, global_timestamp, 16'b0};
                trace_ram[{write_ptr, 2'd3}] <= {48'b0, axi_wlast, 1'b0, 2'd1, axi_wstrb};  // ch=0(W), phase=1(data)
                write_ptr <= write_ptr + 1;
                if (entry_count < DEPTH) entry_count <= entry_count + 1;
                if (write_ptr == PTR_W'(DEPTH - 1)) full <= 1;
                
                wr_beat_num <= wr_beat_num + 1;
                if (axi_wlast) begin
                    pending_awvalid <= 0;
                    wr_beat_num <= 0;
                end
            end else if (w_handshake) begin
                // Not capturing but still track state
                wr_beat_num <= wr_beat_num + 1;
                if (axi_wlast) begin
                    pending_awvalid <= 0;
                    wr_beat_num <= 0;
                end
            end

            // Capture write response (B channel)
            if (b_handshake && capture_ok) begin
                trace_ram[{write_ptr, 2'd0}] <= 64'b0;  // No address for response
                trace_ram[{write_ptr, 2'd1}] <= 64'b0;  // No data for B
                trace_ram[{write_ptr, 2'd2}] <= {16'b0, global_timestamp, 16'b0};
                trace_ram[{write_ptr, 2'd3}] <= {48'b0, 1'b0, 1'b0, 2'd2, 6'b0, axi_bresp};  // ch=0(W), phase=2(resp)
                write_ptr <= write_ptr + 1;
                if (entry_count < DEPTH) entry_count <= entry_count + 1;
                if (write_ptr == PTR_W'(DEPTH - 1)) full <= 1;
            end

            //=================================================================
            // Read Channel Tracking
            //=================================================================
            
            // Capture read request (AR)
            if (ar_handshake) begin
                pending_araddr <= axi_araddr;
                pending_arlen <= axi_arlen;
                pending_arvalid <= 1;
                ar_count <= ar_count + 1;
                rd_beat_num <= 0;
                
                if (capture_ok) begin
                    trace_ram[{write_ptr, 2'd0}] <= {24'b0, axi_arlen, axi_araddr};
                    trace_ram[{write_ptr, 2'd1}] <= 64'b0;
                    trace_ram[{write_ptr, 2'd2}] <= {16'b0, global_timestamp, 16'b0};
                    trace_ram[{write_ptr, 2'd3}] <= {48'b0, 1'b0, 1'b1, 2'd0, 8'b0};  // ch=1(R), phase=0(addr)
                    write_ptr <= write_ptr + 1;
                    if (entry_count < DEPTH) entry_count <= entry_count + 1;
                    if (write_ptr == PTR_W'(DEPTH - 1)) full <= 1;
                end
            end

            // Capture read data beats
            // Note: Use axi_arlen if AR is happening on same cycle (pending not yet updated)
            if (r_handshake && capture_ok) begin
                logic [7:0] rd_len;
                logic [31:0] rd_addr;
                rd_len = ar_handshake ? axi_arlen : pending_arlen;
                rd_addr = (ar_handshake ? axi_araddr : pending_araddr) + {21'b0, rd_beat_num[7:0], 3'b0};
                trace_ram[{write_ptr, 2'd0}] <= {24'b0, rd_len, rd_addr};
                trace_ram[{write_ptr, 2'd1}] <= axi_rdata;
                trace_ram[{write_ptr, 2'd2}] <= {rd_beat_num, global_timestamp, 16'b0};
                trace_ram[{write_ptr, 2'd3}] <= {48'b0, axi_rlast, 1'b1, 2'd1, 6'b0, axi_rresp};  // ch=1(R), phase=1(data)
                write_ptr <= write_ptr + 1;
                if (entry_count < DEPTH) entry_count <= entry_count + 1;
                if (write_ptr == PTR_W'(DEPTH - 1)) full <= 1;
                
                rd_beat_num <= rd_beat_num + 1;
                if (axi_rlast) begin
                    pending_arvalid <= 0;
                    rd_beat_num <= 0;
                end
            end else if (r_handshake) begin
                rd_beat_num <= rd_beat_num + 1;
                if (axi_rlast) begin
                    pending_arvalid <= 0;
                    rd_beat_num <= 0;
                end
            end

            //=================================================================
            // Control writes
            //=================================================================
            if (s_awvalid && s_wvalid && s_awaddr[12:3] == 0) begin
                if (s_wdata[0]) running <= 1;  // start
                if (s_wdata[1]) running <= 0;  // stop
                if (s_wdata[2]) begin          // clear
                    write_ptr <= 0;
                    entry_count <= 0;
                    full <= 0;
                    aw_count <= 0;
                    ar_count <= 0;
                    wr_beat_num <= 0;
                    rd_beat_num <= 0;
                end
            end
        end
    end

    //=========================================================================
    // Write response
    //=========================================================================
    logic wr_pending;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            wr_pending <= 0;
        end else begin
            if (s_awvalid && s_wvalid && !wr_pending)
                wr_pending <= 1;
            else if (wr_pending && s_bready)
                wr_pending <= 0;
        end
    end
    assign s_awready = !wr_pending;
    assign s_wready = !wr_pending;
    assign s_bvalid = wr_pending;

    //=========================================================================
    // Read logic - 3-cycle pipelined read for block RAM
    //
    // Cycle 0: Accept AR, latch address
    // Cycle 1: Calculate RAM address, start RAM read
    // Cycle 2: RAM data available
    // Cycle 3: Drive s_rdata and s_rvalid
    //=========================================================================
    typedef enum logic [2:0] {
        RD_IDLE,
        RD_CALC_ADDR,   // Calculate RAM address from registered input
        RD_RAM_WAIT,    // Waiting for block RAM read
        RD_VALID        // Data valid on s_rdata
    } rd_state_e;

    rd_state_e rd_state;
    logic [12:0] rd_addr_r;         // Registered read address
    logic rd_is_status;             // 1 = status reg, 0 = trace RAM
    logic [63:0] status_data_r;     // Registered status data

    // Calculate RAM address from registered AXI address (pipelined)
    // Entry N at 0x040 + N*0x20, QW M at offset M*8
    logic [RAM_ADDR_W-1:0] calc_ram_addr_r;
    
    always_ff @(posedge clk) begin
        calc_ram_addr_r <= {PTR_W'((rd_addr_r - 13'h040) >> 5), rd_addr_r[4:3]};
    end

    // Status register read (combinational, available immediately)
    logic [63:0] status_data;
    always_comb begin
        status_data = 64'b0;
        case (rd_addr_r[5:3])
            3'd0: status_data = {62'b0, full, running};                    // 0x000
            3'd1: status_data = {{(58-PTR_W){1'b0}}, write_ptr};           // 0x008
            3'd2: status_data = {{(57-PTR_W){1'b0}}, entry_count};         // 0x010
            3'd3: status_data = {32'b0, aw_count};                         // 0x018
            3'd4: status_data = {32'b0, ar_count};                         // 0x020
            3'd5: status_data = {32'b0, global_timestamp};                 // 0x028
            default: status_data = 64'b0;
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rd_state <= RD_IDLE;
            rd_addr_r <= 0;
            rd_is_status <= 0;
            status_data_r <= 0;
            ram_rd_addr <= 0;
            s_rdata <= 0;
            s_rvalid <= 0;
        end else begin
            case (rd_state)
                RD_IDLE: begin
                    s_rvalid <= 0;
                    if (s_arvalid && s_arready) begin
                        rd_addr_r <= s_araddr;
                        rd_is_status <= (s_araddr < 13'h040);
                        
                        if (s_araddr < 13'h040) begin
                            // Status register - can respond next cycle
                            rd_state <= RD_VALID;
                        end else begin
                            // Trace RAM - need to calculate address first
                            rd_state <= RD_CALC_ADDR;
                        end
                    end
                end

                RD_CALC_ADDR: begin
                    // Address calculation completes this cycle in calc_ram_addr_r
                    // Start RAM read
                    ram_rd_addr <= calc_ram_addr_r;
                    rd_state <= RD_RAM_WAIT;
                end

                RD_RAM_WAIT: begin
                    // Block RAM read completes this cycle, data in ram_rd_data
                    // Also capture status data in case we need it
                    status_data_r <= status_data;
                    rd_state <= RD_VALID;
                end

                RD_VALID: begin
                    // Output the data - set rdata and rvalid
                    if (!s_rvalid) begin
                        // First cycle in RD_VALID: set up data and valid
                        if (rd_is_status) begin
                            s_rdata <= status_data;  // Use live status for freshness
                        end else begin
                            s_rdata <= ram_rd_data;
                        end
                        s_rvalid <= 1;
                    end else if (s_rready) begin
                        // rvalid is high and rready received - complete handshake
                        s_rvalid <= 0;
                        rd_state <= RD_IDLE;
                    end
                end

                default: rd_state <= RD_IDLE;
            endcase
        end
    end

    assign s_arready = (rd_state == RD_IDLE);

endmodule
