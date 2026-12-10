#[hw]
fn vga_bars(x: u16, y: u16) -> u8 {
    let c0: u8 = (x < 80);
    let c1: u8 = (x >= 80) & (x < 160);
    let c2: u8 = (x >= 160) & (x < 240);
    let c3: u8 = (x >= 240) & (x < 320);
    let c4: u8 = (x >= 320) & (x < 400);
    let c5: u8 = (x >= 400) & (x < 480);
    let c6: u8 = (x >= 480) & (x < 560);
    let _y_unused: u16 = y;
    let r: u8 = ((0 - (c0 | c1 | c4 | c5)) & 0xE0);
    let g: u8 = ((0 - (c0 | c1 | c2 | c3)) & 0x1C);
    let b: u8 = ((0 - (c0 | c2 | c4 | c6)) & 0x03);
    return r | g | b;
}

fn main() {
    let p0: u8 = vga_bars(0, 0);
    let p1: u8 = vga_bars(100, 0);
    let p2: u8 = vga_bars(200, 0);
    let p7: u8 = vga_bars(600, 0);
    println!("{}", p0 + p1 + p2 + p7);
}
