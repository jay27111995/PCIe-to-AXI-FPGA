//-----------------------------------------------------------------------------
// axi_ram_burst.sv - AXI4 RAM with burst support
//
// 4KB RAM accessible via AXI4 with INCR burst support
// Uses M20K block RAM on Intel FPGAs
//
// Supported burst types: INCR only (ARBURST/AWBURST = 2'b01)
// Max burst length: 256 beats (ARLEN/AWLEN up to 255)
//-----------------------------------------------------------------------------
module axi_ram_burst
    import rtile_pkg::*;
#(
    parameter int ADDR_W = 32,
    parameter int DATA_W = 64,
    parameter int DEPTH  = 512   // 512 x 64b = 4KB
)(
    input  logic clk,
    input  logic rst_n,

    // AXI4 Slave - Write Address Channel
    input  logic [ADDR_W-1:0]   s_axi_awaddr,
    input  logic [7:0]          s_axi_awlen,    // Burst length - 1
    input  logic [2:0]          s_axi_awsize,   // Beat size (3 = 8 bytes)
    input  logic [1:0]          s_axi_awburst,  // Burst type (01 = INCR)
    input  logic                s_axi_awvalid,
    output logic                s_axi_awready,

    // AXI4 Slave - Write Data Channel
    input  logic [DATA_W-1:0]   s_axi_wdata,
    input  logic [DATA_W/8-1:0] s_axi_wstrb,
    input  logic                s_axi_wlast,    // Last beat of burst
    input  logic                s_axi_wvalid,
    output logic                s_axi_wready,

    // AXI4 Slave - Write Response Channel
    output logic [1:0]          s_axi_bresp,
    output logic                s_axi_bvalid,
    input  logic                s_axi_bready,

    // AXI4 Slave - Read Address Channel
    input  logic [ADDR_W-1:0]   s_axi_araddr,
    input  logic [7:0]          s_axi_arlen,    // Burst length - 1
    input  logic [2:0]          s_axi_arsize,   // Beat size (3 = 8 bytes)
    input  logic [1:0]          s_axi_arburst,  // Burst type (01 = INCR)
    input  logic                s_axi_arvalid,
    output logic                s_axi_arready,

    // AXI4 Slave - Read Data Channel
    output logic [DATA_W-1:0]   s_axi_rdata,
    output logic [1:0]          s_axi_rresp,
    output logic                s_axi_rlast,    // Last beat of burst
    output logic                s_axi_rvalid,
    input  logic                s_axi_rready
);

    localparam ADDR_BITS = $clog2(DEPTH);
    localparam BYTE_OFFSET = $clog2(DATA_W/8);  // 3 for 64-bit

    // RAM storage - explicit M20K inference for Intel FPGAs
    (* ramstyle = "M20K" *)
    logic [DATA_W-1:0] mem [DEPTH];

    //=========================================================================
    // Write Channel State Machine
    //=========================================================================
    typedef enum logic [1:0] {
        WR_IDLE,
        WR_DATA,
        WR_RESP
    } wr_state_e;

    wr_state_e wr_state;
    logic [ADDR_BITS-1:0] wr_addr;
    logic [7:0] wr_beats_left;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            wr_state <= WR_IDLE;
            wr_addr <= '0;
            wr_beats_left <= '0;
            s_axi_awready <= 1;
            s_axi_wready <= 0;
            s_axi_bvalid <= 0;
            s_axi_bresp <= AXI_OKAY;
        end else begin
            case (wr_state)
                WR_IDLE: begin
                    s_axi_awready <= 1;
                    s_axi_wready <= 0;
                    s_axi_bvalid <= 0;
                    
                    if (s_axi_awvalid && s_axi_awready) begin
                        // Latch burst parameters
                        wr_addr <= s_axi_awaddr[ADDR_BITS+BYTE_OFFSET-1:BYTE_OFFSET];
                        wr_beats_left <= s_axi_awlen;  // len-1, so 0 means 1 beat
                        s_axi_awready <= 0;
                        s_axi_wready <= 1;
                        wr_state <= WR_DATA;
                    end
                end

                WR_DATA: begin
                    if (s_axi_wvalid && s_axi_wready) begin
                        // Write data to RAM with byte strobes
                        for (int i = 0; i < DATA_W/8; i++) begin
                            if (s_axi_wstrb[i])
                                mem[wr_addr][i*8 +: 8] <= s_axi_wdata[i*8 +: 8];
                        end

                        // Increment address for next beat
                        wr_addr <= wr_addr + 1;

                        if (s_axi_wlast || wr_beats_left == 0) begin
                            // Last beat - go to response
                            s_axi_wready <= 0;
                            s_axi_bvalid <= 1;
                            wr_state <= WR_RESP;
                        end else begin
                            wr_beats_left <= wr_beats_left - 1;
                        end
                    end
                end

                WR_RESP: begin
                    if (s_axi_bvalid && s_axi_bready) begin
                        s_axi_bvalid <= 0;
                        wr_state <= WR_IDLE;
                    end
                end

                default: wr_state <= WR_IDLE;
            endcase
        end
    end

    //=========================================================================
    // Read Channel State Machine
    //=========================================================================
    typedef enum logic [1:0] {
        RD_IDLE,
        RD_DATA
    } rd_state_e;

    rd_state_e rd_state;
    logic [ADDR_BITS-1:0] rd_addr;
    logic [7:0] rd_beats_left;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rd_state <= RD_IDLE;
            rd_addr <= '0;
            rd_beats_left <= '0;
            s_axi_arready <= 1;
            s_axi_rdata <= '0;
            s_axi_rresp <= AXI_OKAY;
            s_axi_rlast <= 0;
            s_axi_rvalid <= 0;
        end else begin
            case (rd_state)
                RD_IDLE: begin
                    s_axi_arready <= 1;
                    s_axi_rvalid <= 0;
                    s_axi_rlast <= 0;

                    if (s_axi_arvalid && s_axi_arready) begin
                        // Latch burst parameters
                        rd_addr <= s_axi_araddr[ADDR_BITS+BYTE_OFFSET-1:BYTE_OFFSET];
                        rd_beats_left <= s_axi_arlen;
                        s_axi_arready <= 0;
                        // Output first data beat
                        s_axi_rdata <= mem[s_axi_araddr[ADDR_BITS+BYTE_OFFSET-1:BYTE_OFFSET]];
                        s_axi_rvalid <= 1;
                        s_axi_rlast <= (s_axi_arlen == 0);
                        rd_state <= RD_DATA;
                    end
                end

                RD_DATA: begin
                    if (s_axi_rvalid && s_axi_rready) begin
                        if (s_axi_rlast) begin
                            // Done with burst
                            s_axi_rvalid <= 0;
                            s_axi_rlast <= 0;
                            rd_state <= RD_IDLE;
                        end else begin
                            // Next beat
                            rd_addr <= rd_addr + 1;
                            rd_beats_left <= rd_beats_left - 1;
                            s_axi_rdata <= mem[rd_addr + 1];
                            s_axi_rlast <= (rd_beats_left == 1);
                        end
                    end
                end

                default: rd_state <= RD_IDLE;
            endcase
        end
    end

endmodule
