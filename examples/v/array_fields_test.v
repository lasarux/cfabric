struct Table {
    scale int = 2
    rows [][]string
    labels []string = []string{}
}

type ByteRow = []u8

struct Scratch {
mut:
    small []u8 = [u8(0), 0]
    named ByteRow = [0, 7, 0, 0]
    fixed [2]u8 = [1, 2]!
    zeros [2]u8 = [2]u8{}
    pending []u8 = []u8{cap: 1024}
}

fn (row ByteRow) checksum() int {
    mut total := 0
    for cell in row {
        total += int(cell)
    }
    return total
}

fn (row &ByteRow) byte_at(index int) u8 {
    return unsafe { (&[]u8(row))[index] }
}

fn first_byte(row &[]u8) u8 {
    return unsafe { row[0] }
}

fn first_named_byte(row &ByteRow) u8 {
    return unsafe { row[0] }
}

fn dimensions(row &ByteRow) (int, int) {
    return row.len, row.cap
}

fn test_array_reference_members() {
    scratch := Scratch{}
    ref := &scratch.named
    len, cap := dimensions(ref)
    assert len == 4 && cap >= len
    assert ref.len == len && ref.cap == cap
}

fn (t Table) cell(row int, column int) string {
    return t.rows[row][column]
}

fn total_length(rows [][]string) int {
    mut total := 0
    for row in rows {
        for cell in row {
            total += cell.len
        }
    }
    return total
}

fn test_array_fields() {
    empty := Table{}
    assert empty.rows.len == 0
    assert empty.labels.len == 0
    rows := [['first', 'second'], []string{}, ['third']]
    t := Table{rows: rows}
    assert t.scale == 2 && t.rows.len == 3
    assert t.cell(0, 1) == 'second' && t.rows[1].len == 0
    assert total_length(t.rows) == 16
    assert 'third' in t.rows[2]
}

fn test_array_branch_values() {
    a := if true { [1.25, 2.5] } else { []f64{} }
    assert a.len == 2 && a[1] == 2.5
    b := [[true, false], [false, true]]
    assert b[0][0] && !b[0][1] && b[1][1]
}

fn test_array_slices() {
    args := ['desktop', 'help', 'version']
    flags := args[1..]
    assert flags.len == 2 && flags[0] == 'help'
    assert args[..1][0] == 'desktop'
    assert args[1..2].len == 1
    assert args[3..].len == 0
    assert args[..].len == args.len
    assert ([]string{})[..].len == 0
}

fn test_named_byte_array() {
    row := ByteRow([u8(250), 5, 6])
    assert row.len == 3 && row[1] == u8(5)
    assert row.checksum() == 261
    assert row.byte_at(1) == 5
    raw := [u8(42)]
    raw_ref := unsafe { &raw }
    named_ref := unsafe { &row }
    assert first_byte(raw_ref) == 42 && first_named_byte(named_ref) == 250
    assert row[0] + 10 == u8(4)
    assert u8(-1) == 255
}

fn test_array_literal_field_defaults() {
    mut first := Scratch{}
    second := Scratch{}
    first.small[0] = 42
    assert first.small[0] == 42 && second.small[0] == 0
    assert second.small.len == 2 && second.named.checksum() == 7
    assert second.fixed[1] == 2 && second.zeros[1] == 0
    assert Scratch{small: [u8(9)]}.small.len == 1
    assert second.pending.len == 0 && second.pending.cap == 1024
}

fn reserve_bytes(length int, capacity int) []u8 {
    return []u8{
        len: length
        cap: capacity
    }
}

fn reserve_scratch() Scratch {
    return Scratch{}
}

fn test_array_length_and_capacity() {
    scratch := reserve_scratch()
    assert scratch.pending.len == 0 && scratch.pending.cap == 1024

    mut bytes := reserve_bytes(3, 8)
    assert bytes.len == 3 && bytes.cap == 8
    assert bytes[0] == 0 && bytes[2] == 0
    bytes[1] = 42
    assert bytes[1] == 42 && bytes[1..].cap == 2

    minimum := reserve_bytes(3, 1)
    assert minimum.len == 3 && minimum.cap == 3
    assert ([]string{len: 1})[0] == ''
}

fn test_clamped_array_slices() {
    values := [0, 1, 2, 3]
    assert values#[-3..-1].len == 2 && values#[-3..-1][1] == 2
    assert values#[..-1].len == 3 && values#[-20..][0] == 0
    assert values#[2..30].len == 2 && values#[2..30][1] == 3
    assert values#[3..1].len == 0 && values#[20..30].len == 0
    assert values#[-20..-10].len == 0 && values#[-1] == 3
    assert []int{}#[-1..].len == 0
    assert [4, 5, 6]!#[-2..][0] == 5
}

fn test_narrow_integer_indices() {
    text := 'aé'
    mut seen := [256]bool{}
    for byte in text {
        seen[byte] = true
    }
    assert seen[u8(0xc3)] && seen[u8(0xa9)] && !seen[u8(0xff)]
    assert text[u8(1)..u8(3)] == 'é'
    assert text#[i8(-1)] == u8(0xa9)

    mut values := [1, 2, 3]
    values[u16(1)] = 7
    assert values[i16(1)] == 7
}

fn quotient(numerator f64, denominator f64) f64 {
    return numerator / denominator
}

fn test_array_equality() {
    runes := 'aéβ'.runes()
    assert runes#[-2..] == 'éβ'.runes()
    assert runes#[2..20] != 'βx'.runes()
    assert []int{} == []int{} && []int{} != [0]
    assert [4, 5, 6]! == [4, 5, 6]! && [4, 5, 6]! != [4, 5, 7]!
    assert ['a' + 'b', 'é'] == ['ab', 'é']
    assert [[1], [2, 3]] != [[1], [2, 4]]
    assert [[1], [2, 3]] == [[1], [2, 3]]

    negative_zero := quotient(0.0, -1.0)
    assert [negative_zero] == [0.0]
    nan := quotient(0.0, 0.0)
    assert [nan] != [nan]
}
