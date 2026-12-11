const nanosecond = Duration(1)
const microsecond = Duration(1000 * nanosecond)
const adjusted = Duration(-2000 + i64(microsecond))
const infinite = Duration(i64(9_223_372_036_854_775_807))
const samples = [Duration(12), adjusted]!
const truth = int(true)
const falsity = f64(false)

type Duration = i64

fn nanoseconds(duration Duration) i64 {
	return i64(duration)
}

fn test_numeric_alias_constants() {
	assert nanoseconds(nanosecond) == i64(1)
	assert nanoseconds(microsecond) == i64(1000)
	assert nanoseconds(adjusted) == i64(-1000)
	assert nanoseconds(infinite) == i64(9_223_372_036_854_775_807)
	assert nanoseconds(samples[0]) == i64(12) && nanoseconds(samples[1]) == i64(-1000)
}

fn test_numeric_alias_operations() {
    mut duration := microsecond
    scale := i64(3)
    assert nanoseconds(scale * duration) == 3000
    assert duration > i64(1) && i64(1) < duration
    duration += scale
    assert nanoseconds(duration) == 1003
    assert -duration == i64(-1003)
    assert duration >> 1 == i64(501)
}

fn score(b bool) int {
	return int(b) + int(!b) * 2
}

fn test_boolean_numeric_casts() {
	assert truth == 1
	assert falsity == 0.0
	assert score(true) == 1 && score(false) == 2
	mut count := 0
	for byte in '[{},true,false]' {
		count += int(byte == `,`) + int(byte == `:`) + int((byte | 0x20) == `{`)
	}
	assert count == 4
	assert u8(count == 4) == u8(1)
	assert f64(count == 5) == 0.0
}

fn crc_step(initial u32, polynomial u32, shift int) u32 {
	mut state := initial
	if state & u32(0x80000000) != 0 {
		state = (state << shift) ^ polynomial
	} else {
		state <<= shift
	}
	return state
}

fn test_unsigned_word_arithmetic() {
	assert crc_step(u32(0x80000000), u32(0x814141ab), 1) == u32(0x814141ab)
	assert crc_step(u32(0x01000000), u32(0x814141ab), 1) == u32(0x02000000)
	mut bits := ~u32(0)
	assert bits == u32(0xffffffff) && bits / u32(2) == u32(0x7fffffff)
	bits >>= 1
	assert bits == u32(0x7fffffff)
	bits += u8(1)
	assert bits == u32(0x80000000)
	assert bits ^ u8(1) == u32(0x80000001)
	assert bits + u32(0x80000000) == u32(0)
}
fn signed_clock_millis(seconds i64, microseconds i32) i64 {
	return i64(seconds * u64(1000) + microseconds / u64(1000))
}

fn check_mixed_integer_order(signed i64, unsigned u64) {
	assert signed < unsigned && signed <= unsigned
	assert unsigned > signed && unsigned >= signed
	assert signed != unsigned && unsigned != signed
	assert !(signed == unsigned) && !(unsigned == signed)
}

fn test_mixed_integer_comparisons() {
	check_mixed_integer_order(-1, u64(0xffffffffffffffff))
	check_mixed_integer_order(i64(0x7fffffffffffffff), u64(0x8000000000000000))
	exponent := u64(1074)
	assert exponent < 1023 + (64 - 11 - 1)
}

fn lowest_set_bit(value u64) u64 {
	return value & -value
}

fn negate_byte(value u8) u8 {
	return -value
}

fn test_wrapping_unsigned_negation() {
	assert lowest_set_bit(u64(0xfedcba9876543210)) == u64(16)
	assert lowest_set_bit(u64(0x8000000000000000)) == u64(0x8000000000000000)
	assert lowest_set_bit(0) == 0
	assert negate_byte(5) == u8(251)
}

fn test_mixed_integer_arithmetic() {
	assert signed_clock_millis(100, 200_000) == 100_200
	assert signed_clock_millis(-1, -2_000) == -1002
}

const lookup_numbers = [8, 21, 34]

fn lookup_address(index int) &int {
	return unsafe { &lookup_numbers[index] }
}

fn test_address_constant_elements() {
	assert lookup_numbers.len == 3 && samples.len == 2
	first := lookup_address(1)
	assert voidptr(first) == voidptr(lookup_address(1))
	assert unsafe { *first } == 21
	assert unsafe { *(&samples[0]) } == Duration(12)
}

fn test_scalar_pointer_arithmetic() {
	base := lookup_address(1)
	assert unsafe { *(base + 1) } == 34
	assert unsafe { *(base - 1) } == 8
	mut pointer := lookup_address(1)
	unsafe {
		pointer++
		assert *pointer == 34
		pointer -= 2
		assert *pointer == 8
	}
}
const sha256_words = [0x428a2f98, 0xb5c0fbcf, 0x112233]
const signed_table = [-1, -2147483649, 0]!

fn test_wide_integer_constant_arrays() {
	assert sha256_words[0] == i64(0x428a2f98)
	assert sha256_words[1] == i64(0xb5c0fbcf)
	assert u32(sha256_words[2]) == u32(0x112233)
	assert signed_table[0] == i64(-1)
	assert signed_table[1] == i64(-2147483649)
}
