@[has_globals]
module main

type DecodeFn = fn () int

struct Format {
	decode DecodeFn @[required]
	magic  []int
}

__global (
	registered_formats []Format
)

__global tags = []int{}

fn decode() int {
	return 42
}

fn register_format(magic int) {
	registered_formats << Format{decode: decode, magic: [magic]}
	tags << magic
}

fn test_dynamic_global_arrays() {
	assert registered_formats.len == 0 && tags.len == 0
	register_format(10)
	first := registered_formats[..1]
	for i in 11 .. 30 {
		register_format(i)
	}
	assert first.len == 1 && first[0].magic[0] == 10
	assert registered_formats.len == 20 && tags.len == 20
	for i, format in registered_formats {
		assert format.decode() == 42
		assert format.magic[0] == tags[i] && tags[i] == 10 + i
	}
}
