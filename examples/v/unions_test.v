union NumberBits {
mut:
	word  u64
	value f64
	low   i8
}

union WordBytes {
mut:
	word u64
	bytes [8]u8
}

fn copy_bits(bits NumberBits) NumberBits {
	return bits
}

fn test_union_shared_storage() {
	mut bits := NumberBits{}
	assert unsafe { bits.word } == u64(0)
	bits.value = 1.5
	snapshot := copy_bits(bits)
	bits.word = u64(255)
	assert unsafe { bits.low } == i8(-1)
	assert unsafe { snapshot.value } == 1.5

	narrow := NumberBits{ low: -7 }
	assert int(unsafe { narrow.low }) == -7
}

fn test_union_fixed_array_overlay() {
	mut value := WordBytes{bytes: [u8(1), 2, 3, 4, 5, 6, 7, 8]!}
	assert sizeof(WordBytes) == 8
	assert unsafe { value.word } == u64(0x0807060504030201)
	before := value
	value.word = u64(0x2211)
	assert unsafe { value.bytes[0] } == 0x11 && unsafe { value.bytes[1] } == 0x22
	assert unsafe { before.bytes[7] } == 8
	value.bytes = [u8(9), 0, 0, 0, 0, 0, 0, 0]!
	assert unsafe { value.word } == u64(9)
}
