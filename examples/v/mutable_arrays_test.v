interface Reader {
mut:
	read(mut buffer []u8) !int
}

interface Writer {
mut:
	write(buffer []u8) !int
}

interface StreamReader {
	Reader
}

interface ReaderWriter {
	Writer
	Reader
	StreamReader
}

struct ByteReader {
mut:
	value u8
}

fn (mut reader ByteReader) read(mut buffer []u8) !int {
	if buffer.len == 0 {
		return error('empty buffer')
	}
	buffer[0] = reader.value
	return 1
}

fn (mut reader ByteReader) write(buffer []u8) !int {
	if buffer.len == 0 {
		return error('empty buffer')
	}
	reader.value = buffer[0]
	return 1
}

fn as_reader(stream ReaderWriter) Reader {
	return stream
}

fn read_into(mut reader Reader, mut bytes []u8) !int {
	return reader.read(mut bytes)
}

type BufferEdit = fn (mut []u8)

fn increment_first(mut buffer []u8) {
	buffer[0] += 1
}

fn write_slice(writer BufferEdit, mut buffer []u8) {
	writer(mut buffer[1..])
}

fn test_embedded_interfaces() {
	mut bytes := [u8(0)]
	mut storage := ByteReader{value: 7}
	address := unsafe { &storage }
	mut stream := ReaderWriter(address)
	assert (stream.read(mut bytes) or { 0 }) == 1
	assert bytes[0] == 7

	mut writer := Writer(stream)
	assert (writer.write([u8(42)]) or { 0 }) == 1
	assert (read_into(mut stream, mut bytes) or { 0 }) == 1
	assert bytes[0] == 42
	mut reader := as_reader(stream)
	assert (reader.read(mut bytes) or { 0 }) == 1
	assert bytes[0] == 42 && storage.value == 42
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
