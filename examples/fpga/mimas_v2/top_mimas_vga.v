// Numato Mimas V2 (XC6SLX9-2CSG324) Top-Level VGA 640x480@60Hz Wrapper
// Drives a CFabric-compiled `vga_bars` kernel from the 100 MHz oscillator (V10).
module top_mimas_vga (
    input  wire       Clk,
    input  wire [1:0] SW,         // SW[0] = active-low reset (M16)
    output reg        VGA_HSYNC,
    output reg        VGA_VSYNC,
    output reg  [2:0] VGA_RED,
    output reg  [2:0] VGA_GREEN,
    output reg  [1:0] VGA_BLUE,
    output wire [7:0] LED
);
    wire rst_n = SW[0];

    // 640x480 @ 60Hz timing (25 MHz pixel clock = 100 MHz / 4)
    localparam [9:0] H_ACTIVE = 10'd640;
    localparam [9:0] H_FP     = 10'd16;
    localparam [9:0] H_SYNC   = 10'd96;
    localparam [9:0] H_TOTAL  = 10'd800;

    localparam [9:0] V_ACTIVE = 10'd480;
    localparam [9:0] V_FP     = 10'd10;
    localparam [9:0] V_SYNC   = 10'd2;
    localparam [9:0] V_TOTAL  = 10'd525;

    reg [1:0] pix_phase;
    reg [9:0] h_cnt;
    reg [9:0] v_cnt;
    reg [7:0] rgb_latched;

    reg        k_start;
    wire [7:0] k_result;
    wire       k_done;

    vga_bars u_vga_bars (
        .clk    (Clk),
        .rst_n  (rst_n),
        .start  (k_start),
        .arg0   ({6'd0, h_cnt}),
        .arg1   ({6'd0, v_cnt}),
        .result (k_result),
        .done   (k_done)
    );

    wire active_video = (h_cnt < H_ACTIVE) && (v_cnt < V_ACTIVE);

    always @(posedge Clk or negedge rst_n) begin
        if (!rst_n) begin
            pix_phase   <= 2'd0;
            h_cnt       <= 10'd0;
            v_cnt       <= 10'd0;
            k_start     <= 1'b0;
            rgb_latched <= 8'd0;
            VGA_HSYNC   <= 1'b1;
            VGA_VSYNC   <= 1'b1;
            VGA_RED     <= 3'd0;
            VGA_GREEN   <= 3'd0;
            VGA_BLUE    <= 2'd0;
        end else begin
            pix_phase <= pix_phase + 2'd1;
            k_start   <= (pix_phase == 2'd0);

            if (k_done) begin
                rgb_latched <= k_result;
            end

            if (pix_phase == 2'd3) begin
                VGA_HSYNC <= ~((h_cnt >= (H_ACTIVE + H_FP)) &&
                               (h_cnt <  (H_ACTIVE + H_FP + H_SYNC)));
                VGA_VSYNC <= ~((v_cnt >= (V_ACTIVE + V_FP)) &&
                               (v_cnt <  (V_ACTIVE + V_FP + V_SYNC)));

                if (active_video) begin
                    VGA_RED   <= rgb_latched[7:5];
                    VGA_GREEN <= rgb_latched[4:2];
                    VGA_BLUE  <= rgb_latched[1:0];
                end else begin
                    VGA_RED   <= 3'd0;
                    VGA_GREEN <= 3'd0;
                    VGA_BLUE  <= 2'd0;
                end

                if (h_cnt == H_TOTAL - 10'd1) begin
                    h_cnt <= 10'd0;
                    if (v_cnt == V_TOTAL - 10'd1)
                        v_cnt <= 10'd0;
                    else
                        v_cnt <= v_cnt + 10'd1;
                end else begin
                    h_cnt <= h_cnt + 10'd1;
                end
            end
        end
    end

    assign LED = {k_done, rgb_latched[6:0]};
endmodule
