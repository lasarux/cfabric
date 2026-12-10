// Numato Mimas V2 (XC6SLX9-2CSG324) Top-Level DIP-Switch + LED GCD Wrapper
module top_mimas_v2 (
    input  wire       Clk,
    input  wire [1:0] SW,         // SW[0] = active-low reset, SW[1] = active-low start
    input  wire [7:0] DIP,        // Active-low DIP switches: DIP[3:0] = a, DIP[7:4] = b
    output wire [7:0] LED
);
    wire rst_n = SW[0];
    wire btn_start = ~SW[1];

    reg [7:0] prev_dip;
    reg       auto_start;
    wire      k_start = btn_start | auto_start;
    wire [7:0] k_result;
    wire       k_done;

    always @(posedge Clk or negedge rst_n) begin
        if (!rst_n) begin
            prev_dip   <= 8'hFF;
            auto_start <= 1'b1;
        end else begin
            prev_dip   <= DIP;
            auto_start <= (DIP != prev_dip);
        end
    end

    gcd8 u_gcd8 (
        .clk    (Clk),
        .rst_n  (rst_n),
        .start  (k_start),
        .arg0   ({4'd0, ~DIP[3:0]}),
        .arg1   ({4'd0, ~DIP[7:4]}),
        .result (k_result),
        .done   (k_done)
    );

    assign LED = {k_done, k_result[6:0]};
endmodule
