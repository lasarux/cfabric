interface Reader {
mut:
	read(mut buffer []u8) !int
}

struct ByteReader {
	value u8
}

fn (mut reader ByteReader) read(mut buffer []u8) !int {
	if buffer.len == 0 {
		return error('empty buffer')
	}
	buffer[0] = reader.value
	return 1
}

type Writer = fn (mut []u8)

fn increment_first(mut buffer []u8) {
	buffer[0] += 1
}

fn write_slice(writer Writer, mut buffer []u8) {
	writer(mut buffer[1..])
}

type Bytes = []u8

fn (mut bytes Bytes) reset_first() {
	bytes[0] = 0
}

struct Buffer {
mut:
	bytes []u8
}

fn test_mutable_array_parameters() {
	mut bytes := [u8(1), 2, 3]
	view := unsafe { bytes[1..] }
	write_slice(increment_first, mut bytes)
	assert bytes[1] == 3 && view[0] == 3

	mut reader := ByteReader{value: 42}
	address := unsafe { &reader }
	mut stream := Reader(address)
	count := stream.read(mut bytes[2..]) or { panic(err.msg()) }
	assert count == 1 && bytes[2] == 42

	mut buffer := Buffer{bytes: bytes}
	increment_first(mut buffer.bytes)
	assert buffer.bytes[0] == 2 && bytes[0] == 2
	buffer.bytes[0] = 7
	assert bytes[0] == 7

	mut named := Bytes([u8(8)])
	named.reset_first()
	assert named[0] == 0
}
