// @hls kernel
pub fn gcd8(a: u8, b: u8) u8 {
    var x: u8 = a;
    var y: u8 = b;
    while (y != 0) {
        var t: u8 = x % y;
        x = y;
        y = t;
    }
    return x;
}

pub fn main() void {
    var g: u8 = gcd8(12, 8);
    std.debug.print("{d}\n", .{g});
}
