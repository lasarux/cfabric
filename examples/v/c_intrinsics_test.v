fn C.__builtin_clz(u32) int
fn C.__builtin_clzll(u64) int
fn C.__builtin_ctz(u32) int
fn C.__builtin_ctzll(u64) int
fn C.__builtin_popcount(u32) int
fn C.__builtin_popcountll(u64) int
fn C._wymix(u64, u64) u64

fn check_bit_counts(short u32, wide u64) {
	assert C.__builtin_clz(short) == 1
	assert C.__builtin_ctz(short) == 8
	assert C.__builtin_popcount(short) == 2
	assert C.__builtin_clzll(wide) == 0
	assert C.__builtin_ctzll(wide) == 40
	assert C.__builtin_popcountll(wide) == 2
}

fn test_c_bit_intrinsics() {
	check_bit_counts(u32(0x40000100), u64(0x8000010000000000))
	assert C._wymix(11, 17) == 187
	assert C._wymix(u64(0xfedcba9876543210), u64(0xe0123456789abcd)) == u64(0x39c3108a6e4ad443)
	assert C._wymix(u64(0xfedcba9876543210), u64(0x40123456789abcd)) == u64(0x97ceb0405bea0e4e)
	assert C._wymix(u64(0x8000000000000000), 2) == 1
}
