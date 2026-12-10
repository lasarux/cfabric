union NumberBits {
mut:
	word  u64
	value f64
	low   i8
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
