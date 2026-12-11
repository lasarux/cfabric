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

fn (mut bytes Bytes) write_byte(value u8) {
	bytes << value
}

fn (mut bytes Bytes) clear_buffer() {
	bytes.clear()
}

fn test_array_clear() {
	mut bytes := Bytes([]u8{cap: 8})
	bytes.write_byte(u8(1))
	data := bytes.data
	bytes.clear_buffer()
	assert bytes.len == 0 && bytes.cap == 8 && bytes.data == data
	bytes.write_byte(u8(2))
	assert bytes.data == data

	view := unsafe { bytes[..] }
	bytes.clear_buffer()
	assert bytes.len == 0 && bytes.cap == 0 && bytes.offset == 0
	bytes.write_byte(u8(3))
	assert view.len == 1 && view[0] == 2 && bytes[0] == 3

	mut sliced := unsafe { [u8(4), 5, 6][1..] }
	assert sliced.offset == 1 && sliced.flags.has(.is_slice)
	sliced.clear()
	assert sliced.len == 0 && sliced.cap == 0 && sliced.offset == 0
	assert !sliced.flags.has(.is_slice)
}

fn (mut bytes Bytes) go_back(count int) {
	bytes.trim(bytes.len - count)
}

fn test_array_trim() {
	mut bytes := Bytes([]u8{cap: 8})
	bytes << [u8(1), 2, 3, 4]
	data := bytes.data
	bytes.trim(10)
	assert bytes.len == 4 && bytes.data == data
	bytes.go_back(1)
	assert bytes.len == 3 && bytes.cap == 8 && bytes.data == data

	view := unsafe { bytes[..] }
	bytes.go_back(1)
	assert bytes.len == 2 && bytes.cap == 2 && bytes.data != data
	bytes[0] = 9
	assert view[0] == 1 && view[2] == 3

	mut sliced := unsafe { view[1..] }
	sliced.trim(0)
	assert sliced.len == 0 && sliced.cap == 0 && sliced.offset == 0
	assert view[1] == 2
}

fn (mut bytes Bytes) reserve_bytes(required int) {
	pointer := unsafe { &[]u8(bytes) }
	pointer.ensure_cap(required)
}

fn test_array_ensure_cap() {
	mut bytes := Bytes([]u8{len: 1, cap: 3, init: 42})
	data := bytes.data
	bytes.reserve_bytes(-1)
	bytes.reserve_bytes(3)
	assert bytes.len == 1 && bytes.cap == 3 && bytes.data == data

	view := unsafe { bytes[..] }
	bytes.reserve_bytes(7)
	assert bytes.len == 1 && bytes.cap == 12 && bytes.data != data
	bytes[0] = 43
	assert view[0] == 42 && bytes[0] == 43

	mut empty := []u8{}
	empty.ensure_cap(1)
	assert empty.len == 0 && empty.cap == 2
	empty << u8(4)
	assert empty.len == 1 && empty[0] == 4 && empty.cap == 2
}

struct Span {
	start int
}

struct SpanTable {
mut:
	spans []Span
}

fn test_array_grow_cap() {
	mut table := SpanTable{spans: []Span{len: 1, cap: 3, init: Span{start: 4}}}
	data := table.spans.data
	table.spans.grow_cap(0)
	table.spans.grow_cap(-1)
	assert table.spans.data == data && table.spans.cap == 3

	view := unsafe { table.spans[..] }
	table.spans.grow_cap(4)
	assert table.spans.len == 1 && table.spans.cap == 12 && table.spans.data != data
	table.spans[0] = Span{start: 8}
	assert table.spans[0].start == 8 && view[0].start == 4
}

@[unsafe]
fn (mut bytes Bytes) release_bytes() {
	if bytes.data != 0 {
		pointer := unsafe { &[]u8(bytes) }
		unsafe { pointer.free() }
	}
}

fn test_array_free() {
	mut bytes := Bytes([]u8{len: 1, cap: 8, init: 42})
	bytes.flags.set(.nofree)
	unsafe { bytes.release_bytes() }
	assert bytes.len == 1 && bytes.cap == 8 && bytes[0] == 42
	bytes.flags.clear(.nofree)
	unsafe { bytes.release_bytes() }
	assert bytes.data == 0 && bytes.len == 0 && bytes.cap == 0 && bytes.offset == 0

	mut base := [u8(1), 2, 3]
	mut view := unsafe { base[1..] }
	unsafe { view.free() }
	assert view.len == 2 && view[0] == 2 && base[1] == 2
}

fn list_labels() ![]string {
	return ['one', 'two']
}

fn test_free_read_only_arrays() {
	items := list_labels() or { panic(err.msg()) }
	assert items.len == 2
	unsafe { items.free() }

	numbers := [1, 2, 3]
	assert numbers.len == 3
	unsafe { numbers.free() }
}

fn (mut bytes Bytes) append_bytes(mut other Bytes) {
	bytes << *other
}

fn (mut bytes Bytes) drain_bytes(mut other Bytes, capacity int) {
	bytes << *other
	other = Bytes([]u8{cap: capacity})
}

fn (mut bytes Bytes) swap_bytes(mut other Bytes) {
	mut scratch := array{}
	assert sizeof(Bytes) == sizeof([]u8)
	unsafe {
		vmemcpy(&scratch, &bytes, int(sizeof(Bytes)))
		assert scratch.element_size == 1
		vmemmove(&bytes, &other, int(sizeof(Bytes)))
		vmemcpy(&other, &scratch, int(sizeof(Bytes)))
	}
}

fn swap_temporary(mut bytes Bytes) {
	mut temporary := Bytes([u8(11), 12, 13])
	bytes.swap_bytes(mut temporary)
	assert temporary.len == 2 && temporary[0] == 4 && temporary[1] == 5
}

fn matches_array_header(mut bytes Bytes, address voidptr) bool {
	return voidptr(&bytes) == address
}

fn (mut bytes Bytes) check_array_header(mut other Bytes) {
	assert voidptr(&bytes) != voidptr(&other)
	assert matches_array_header(mut bytes, voidptr(&bytes))
	assert !matches_array_header(mut other, voidptr(&bytes))
}

fn test_array_header_swaps() {
	mut left := Bytes([u8(1), 2, 3])
	mut right := Bytes([u8(4), 5])
	left.check_array_header(mut right)
	left_data := left.data
	right_data := right.data
	left.swap_bytes(mut right)
	assert left.len == 2 && left.data == right_data && left[1] == 5
	assert right.len == 3 && right.data == left_data && right[2] == 3
	swap_temporary(mut left)
	assert left.len == 3 && left[0] == 11 && left[2] == 13
	left.write_byte(u8(14))
	assert left[3] == 14 && right[2] == 3
}

fn test_array_replacement_through_receiver() {
	mut bytes := Bytes([u8(1), 2])
	mut other := Bytes([u8(3), 4, 5])
	previous := unsafe { other[..] }
	bytes.drain_bytes(mut other, 64)
	assert bytes.len == 5 && bytes[4] == 5
	assert other.len == 0 && other.cap == 64
	assert previous.len == 3 && previous[2] == 5
	other.write_byte(u8(6))
	assert other.len == 1 && other[0] == 6 && other.cap == 64
}

fn test_array_append_ranges() {
	mut bytes := Bytes([u8(1), 2])
	mut other := Bytes([u8(3), 4, 5])
	previous := unsafe { bytes[..] }
	bytes.append_bytes(mut other)
	assert bytes.len == 5 && bytes[4] == 5
	assert other.len == 3 && other[0] == 3
	assert previous.len == 2 && previous[1] == 2
	bytes << bytes
	assert bytes.len == 10 && bytes[5] == 1 && bytes[9] == 5
	bytes << []u8{}
	assert bytes.len == 10

	mut buffer := Buffer{bytes: [u8(6)]}
	buffer.bytes << [u8(7), 8]
	assert buffer.bytes == [u8(6), 7, 8]
}

fn test_append_through_mutable_receiver() {
	mut bytes := Bytes([u8(1), 2])
	previous := unsafe { bytes[..] }
	for i in 0 .. 64 {
		bytes.write_byte(u8(i))
	}
	assert bytes.len == 66 && bytes[0] == 1 && bytes[1] == 2 && bytes[65] == 63
	assert previous.len == 2 && previous[0] == 1 && previous[1] == 2
}

fn (mut bytes Bytes) allow_slices() {
	bytes.flags.clear(.noslices)
}

fn (mut bytes Bytes) as_bytes() []u8 {
	bytes.flags.clear(.noslices)
	return *bytes
}

fn (bytes &Bytes) read_bytes() []u8 {
	return *bytes
}

fn dereference_bytes(bytes &[]u8) []u8 {
	return *bytes
}

fn make_bytes() []u8 {
	mut bytes := Bytes([]u8{cap: 2})
	bytes.flags.set(.noslices)
	bytes << u8(7)
	return bytes.as_bytes()
}

fn test_array_references() {
	bytes := make_bytes()
	assert bytes.len == 1 && bytes[0] == 7
	assert !bytes.flags.has(.noslices)
	named := Bytes(bytes)
	assert named.read_bytes()[0] == 7
	assert dereference_bytes(unsafe { &bytes })[0] == 7
}

fn test_array_memory_moves() {
	mut bytes := [u8(1), 2, 3, 4]
	mut copy := []u8{len: bytes.len}
	unsafe {
		start := &u8(bytes.data)
		assert vmemmove(start + 1, start, 3) == voidptr(start + 1)
		assert vmemmove(nil, start, 3) == nil
		assert vmemmove(start, nil, 3) == voidptr(start)
		assert vmemmove(start, start + 1, 0) == voidptr(start)
		assert vmemcpy(copy.data, bytes.data, bytes.len) == copy.data
	}
	assert bytes == [u8(1), 1, 2, 3]
	assert copy == bytes
}

fn read_word(pointer &u64) u64 {
	return unsafe { *pointer }
}

fn test_address_taken_scalar() {
	mut word := u64(1)
	for i := 1; i < 3; i++ {
		if i == 2 {
			unsafe { vmemcpy(&word, c'\x08\x07\x06\x05\x04\x03\x02\x01', 8) }
		}
		word += u64(1)
	}
	assert word == u64(0x0102030405060709)
	assert unsafe { read_word(&word) } == word
}

fn (mut bytes Bytes) write_repeated_byte(byte u8, count int) {
	bytes.ensure_cap(bytes.len + count)
	unsafe {
		dest := &u8(bytes.data) + bytes.len
		assert vmemset(dest, byte, count) == voidptr(dest)
		bytes.len += count
	}
}

fn test_array_memory_fill() {
	mut bytes := Bytes([u8(1), 2])
	bytes.write_repeated_byte(u8(7), 3)
	unsafe {
		assert vmemset(bytes.data, 0x123, 1) == bytes.data
		assert vmemset(bytes.data, 99, 0) == bytes.data
		assert vmemset(nil, 99, 1) == nil
	}
	assert bytes.len == 5 && bytes[0] == 0x23 && bytes[1] == 2
	assert bytes[2] == 7 && bytes[3] == 7 && bytes[4] == 7
}

fn test_memory_compare() {
	bytes := [u8(0), 255, 7]
	text := 'true'
	unsafe {
		assert vmemcmp(bytes.data, bytes.data, bytes.len) == 0
		assert vmemcmp(bytes.data, c'\x00\x01', 2) > 0
		assert vmemcmp(c'\x00\x01', bytes.data, 2) < 0
		assert vmemcmp(text.str, c'true', text.len) == 0
		assert vmemcmp(text.str, c'false', 0) == 0
		assert vmemcmp(text.str, nil, text.len) == 0
		assert vmemcmp(nil, text.str, text.len) == 0
	}
}

fn (mut bytes Bytes) write_repeated_rune(code u32, count int) {
	mut buffer := [5]u8{}
	encoded := unsafe { utf32_to_str_no_malloc(code, mut &buffer[0]) }
	total := count * encoded.len
	bytes.ensure_cap(bytes.len + total)
	mut dest := unsafe { &u8(bytes.data) + bytes.len }
	for _ in 0 .. count {
		unsafe {
			vmemcpy(dest, encoded.str, encoded.len)
			dest += encoded.len
		}
	}
	unsafe { bytes.len += total }
}

fn test_byte_pointer_updates() {
	mut bytes := Bytes([u8(1)])
	bytes.write_repeated_rune(u32(`é`), 2)
	assert bytes.len == 5 && bytes[0] == 1
	unsafe {
		mut pointer := &u8(bytes.data)
		pointer += 3
		assert pointer[0] == 0xc3 && pointer[1] == 0xa9
		pointer -= u8(2)
		pointer++
		assert pointer[0] == 0xa9
		pointer--
		assert pointer[0] == 0xc3
	}
}

@[unsafe]
fn (mut bytes Bytes) write_in_place(src &u8, count int) {
	before := bytes
	reference := unsafe { &[]u8(bytes) }
	unsafe { vmemmove(&u8(bytes.data) + bytes.len, src, count) }
	bytes.len += count
	assert before.len == bytes.len - count
	assert (*reference).len == bytes.len
}

fn test_array_length_assignment() {
	mut bytes := Bytes([]u8{cap: 4})
	data := [u8(11), 12, 13]
	unsafe { bytes.write_in_place(&u8(data.data), data.len) }
	assert bytes.len == 3 && bytes[0] == 11 && bytes[2] == 13
	reference := unsafe { &[]u8(&bytes) }
	unsafe { bytes.len-- }
	assert (*reference).len == 2 && bytes.cap == 4
	unsafe { bytes.len = 0 }
	assert bytes.len == 0

	mut buffer := Buffer{bytes: [u8(7), 8]}
	unsafe { buffer.bytes.len = 1 }
	assert buffer.bytes.len == 1 && buffer.bytes[0] == 7
}

fn append_from_pointer(mut bytes []u8, src voidptr, count int) {
	unsafe { bytes.push_many(src, count) }
}

fn append_encoded_rune(mut bytes []u8, code u32) {
	mut buffer := [5]u8{}
	encoded := unsafe { utf32_to_str_no_malloc(code, mut &buffer[0]) }
	unsafe { bytes.push_many(encoded.str, encoded.len) }
}

fn clone_stack_string() string {
	mut bytes := [5]u8{}
	borrowed := unsafe { utf32_to_str_no_malloc(u32(`é`), mut &bytes[0]) }
	return borrowed.clone()
}

fn test_string_clone() {
	assert clone_stack_string() == 'é'
	assert ''.clone().len == 0

	mut bytes := [5]u8{}
	borrowed := unsafe { utf32_to_str_no_malloc(0, mut &bytes[0]) }
	saved := borrowed.clone()
	bytes[0] = u8(65)
	assert borrowed[0] == 65 && saved[0] == 0 && saved.len == 1
	assert unsafe { saved.str[1] } == 0
}

fn test_string_free() {
	released := 'builder text'.clone()
	pending := 'another string'.clone()
	unsafe { released.free() }
	assert released.len == 0 && pending == 'another string'

	mut bytes := [5]u8{}
	borrowed := unsafe { utf32_to_str_no_malloc(0, mut &bytes[0]) }
	saved := borrowed.clone()
	address := &saved
	unsafe { address.free() }
	assert saved.len == 0
}

fn test_tos_with_a_terminated_buffer() {
	mut bytes := [u8(65), 0, 66, 0]!
	borrowed := unsafe { tos(&bytes[0], 3) }
	assert borrowed.len == 3 && borrowed[1] == 0 && borrowed[2] == 66
	unsafe { assert borrowed.str == &bytes[0] }

	mut pointer := unsafe { malloc_noscan(2) }
	owned := unsafe {
		pointer[0] = 67
		pointer[1] = 0
		tos(pointer, 1)
	}
	assert owned == 'C' && owned.str == pointer
	unsafe { owned.free() }
	assert owned.len == 0
}

fn (mut bytes Bytes) finish_text() string {
	bytes << u8(0)
	raw := unsafe { memdup_noscan(bytes.data, bytes.len) }
	text := unsafe { &u8(raw).vstring_with_len(bytes.len - 1) }
	bytes.clear()
	assert voidptr(text.str) == raw
	return text
}

fn test_memdup_noscan() {
	mut bytes := Bytes([u8(68), 69, 70])
	text := bytes.finish_text()
	bytes << u8(71)
	assert text == 'DEF' && text.len == 3 && bytes[0] == 71
	unsafe { text.free() }

	raw := unsafe { memdup_noscan(nil, 0) }
	empty := unsafe { tos(&u8(raw), 0) }
	assert empty.len == 0 && voidptr(empty.str) == raw
	unsafe { empty.free() }
}

fn test_utf32_buffer() {
	mut bytes := []u8{}
	append_encoded_rune(mut bytes, 0)
	append_encoded_rune(mut bytes, u32(`A`))
	append_encoded_rune(mut bytes, u32(`é`))
	append_encoded_rune(mut bytes, u32(`€`))
	append_encoded_rune(mut bytes, u32(`😀`))
	append_encoded_rune(mut bytes, 0xd800)
	append_encoded_rune(mut bytes, u32(0xffffffff))
	assert bytes == [u8(0), 0x41, 0xc3, 0xa9, 0xe2, 0x82, 0xac, 0xf0, 0x9f, 0x98, 0x80,
		0xef, 0xbf, 0xbd, 0xef, 0xbf, 0xbd]

	mut buffer := [u8(0xaa), 0xaa, 0xaa, 0xaa, 0xaa, 0xaa]!
	mut encoded := 'initial'
	encoded = unsafe { utf32_to_str_no_malloc(0, mut &buffer[1]) }
	assert encoded.len == 1 && encoded[0] == 0
	assert buffer[0] == 0xaa && buffer[1] == 0 && buffer[2] == 0 && buffer[3] == 0xaa
	encoded = 'replacement'
	assert encoded.len == 11

	width := unsafe { utf32_decode_to_buffer(0x10ffff, mut &buffer[1]) }
	assert width == 4 && buffer[1] == 0xf4 && buffer[4] == 0xbf && buffer[5] == 0xaa
}

fn test_push_many() {
	mut bytes := [u8(11), 12, 13]
	original := unsafe { bytes[..] }
	append_from_pointer(mut bytes, bytes.data, bytes.len)
	assert bytes == [u8(11), 12, 13, 11, 12, 13]
	assert original == [u8(11), 12, 13]
	unsafe {
		bytes.push_many(nil, 2)
		bytes.push_many(bytes.data, -1)
	}
	assert bytes.len == 6

	mut values := []i16{}
	source := [i16(7), 8, 9]
	unsafe { values.push_many(source.data, source.len) }
	assert values == source

	mut buffer := Buffer{bytes: [u8(1)]}
	append_from_pointer(mut buffer.bytes, bytes.data, bytes.len)
	assert buffer.bytes == [u8(1), 11, 12, 13, 11, 12, 13]
}

fn bytes_from_pointer(address voidptr, length int) []u8 {
	return unsafe { address.vbytes(length) }
}

fn buffer_from_pointer(address &u8, length int) &Buffer {
	return &Buffer{bytes: unsafe { address.vbytes(length) }}
}

fn byte_argument(value u8) u8 {
	return value
}

fn test_runes_assigned_to_bytes() {
	mut bytes := [u8(92), 0]
	mut separator := `\\`
	separator = `/`
	bytes[0] = separator
	r := rune(0x1f641)
	bytes[1] = r
	assert bytes == [u8(47), 65]
	assert byte_argument(r) == 65
	assert byte_argument(`é`) == 233 && byte_argument(`😀`) == 0
}

fn test_vbytes_borrows_backing_storage() {
	mut raw := [u8(10), 20, 30, 40]!
	address := unsafe { &raw[0] }
	mut bytes := bytes_from_pointer(voidptr(address), 4)
	assert bytes.len == 4 && bytes.cap == 4 && bytes.data == voidptr(address)
	bytes[1] = 21
	assert raw[1] == 21

	buffer := buffer_from_pointer(address, 4)
	assert buffer.bytes.data == voidptr(address)
	copy := buffer.bytes.clone()
	view := unsafe { buffer.bytes[1..3] }
	raw[1] = 22
	assert bytes[1] == 22 && view[0] == 22
	assert copy == [u8(10), 21, 30, 40]

	empty := unsafe { voidptr(nil).vbytes(0) }
	assert empty.len == 0 && empty.cap == 0
}

struct BufferHandle {
mut:
	bytes  []u8
	handle voidptr
}

fn (mut b BufferHandle) reset() {
	b.bytes = []
	b.handle = nil
}

fn test_reset_array_and_opaque_pointer() {
	mut bytes := [u8(1)]
	mut buffer := BufferHandle{bytes: bytes, handle: bytes.data}
	buffer.reset()
	assert buffer.bytes.len == 0 && buffer.handle == 0
	bytes = []
	assert bytes.len == 0
	bytes = []u8{len: 1, init: 2}
	assert bytes[0] == 2
}

fn test_array_flags() {
	mut bytes := Bytes([]u8{cap: 2})
	bytes.flags.set(.noslices)
	bytes.flags.set(.nogrow)
	assert bytes.flags.has(.noslices)
	assert bytes.flags.has(.nogrow)
	assert bytes.cap == 2
	bytes << u8(7)
	assert bytes.flags.has(.noslices)
	bytes.allow_slices()
	assert !bytes.flags.has(.noslices)
	view := unsafe { bytes[..] }
	assert view.flags.has(.is_slice)
	assert !view.clone().flags.has(.is_slice)
	assert view[0] == 7
}

struct Buffer {
mut:
	bytes []u8
}

fn (mut buffer Buffer) disable_slices() {
	unsafe { buffer.bytes.flags |= .noslices }
}

fn test_array_flag_updates() {
	mut buffer := Buffer{bytes: []u8{len: 1, cap: 2, init: 7}}
	buffer.disable_slices()
	assert buffer.bytes.flags.has(.noslices)
	buffer.bytes.flags |= .nogrow | .nofree
	assert buffer.bytes.flags.has(.nogrow | .nofree)
	buffer.bytes.flags &= ~.nogrow
	buffer.bytes.flags ^= .nofree
	assert !buffer.bytes.flags.has(.nogrow)
	assert !buffer.bytes.flags.has(.nofree)
	assert buffer.bytes.len == 1 && buffer.bytes.cap == 2 && buffer.bytes[0] == 7

	mut bytes := []u8{}
	bytes.flags = .noslices
	assert bytes.flags.has(.noslices)
}

fn test_empty_array_header() {
	header := array{}
	assert header.len == 0 && header.cap == 0 && header.element_size == 0
	assert header.offset == 0
	assert header.data == unsafe { nil }
}

fn test_array_offsets_are_byte_offsets() {
	original := [i16(11), 12, 13, 14]
	view := unsafe { original[1..] }
	nested := unsafe { view[1..2] }
	assert original.offset == 0 && view.offset == 2 && nested.offset == 4
	assert nested[0] == 13 && nested.clone().offset == 0
	unsafe {
		assert &u8(nested.data) - nested.offset == &u8(original.data)
		mut header := array{}
		vmemcpy(&header, &nested, int(sizeof([]i16)))
		assert header.offset == 4 && header.element_size == 2
	}

	mut grown := unsafe { original[2..3] }
	assert grown.offset == 4
	grown << i16(20)
	assert grown.offset == 0 && grown[0] == 13 && grown[1] == 20
	assert original[2] == 13 && original[3] == 14
}

fn first_byte(pointer &u8) u8 {
	return unsafe { pointer[0] }
}

fn read_byte_field(pointer &ByteReader) u8 {
	return pointer.value
}

fn has_char_pointer(pointer &char) bool {
	return voidptr(pointer) != unsafe { nil }
}

fn test_voidptr_arguments() {
	bytes := [u8(11), 12]
	assert first_byte(bytes.data) == 11
	reader := ByteReader{value: 42}
	address := unsafe { voidptr(&reader) }
	assert read_byte_field(address) == 42
	assert has_char_pointer(voidptr(c'ok'))
}

fn test_pointer_comparisons_with_zero() {
	null_pointer := voidptr(0)
	assert null_pointer == 0 && 0 == null_pointer
	assert !(null_pointer != 0)
	bytes := [u8(11)]
	assert bytes.data != 0 && 0 != bytes.data
	typed := unsafe { &u8(null_pointer) }
	assert typed == 0 && 0 == typed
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

fn args_after(args []string, marker string) []string {
	if args.len == 0 || marker !in args {
		return args.clone()
	}
	mut selected := []string{}
	selected << args[0]
	mut found := false
	for arg in args[1..] {
		if found {
			selected << arg
		} else if arg == marker {
			found = true
		}
	}
	return selected
}

fn test_local_array_append() {
	args := args_after(['app', 'skip', '--', 'a', 'b', 'c', 'd', 'e'], '--')
	assert args.len == 6 && args[0] == 'app' && args[5] == 'e'
	assert args_after(['app', 'keep'], '--')[1] == 'keep'

	mut first := []int{cap: 8}
	first << 1
	before := first.clone()
	mut second := first.clone()
	second << 2
	first << 3
	assert before.len == 1 && before[0] == 1
	assert second.len == 2 && second[1] == 2
	assert first.len == 2 && first[1] == 3

	first = [8, 9]
	first << first[0]
	assert first.len == 3 && first[2] == 8
}

fn prepend_label(mut labels []string, label string) {
	labels.prepend(label)
}

fn test_array_prepend() {
	mut labels := ['tail']
	prepend_label(mut labels, 'head')
	labels.prepend(['first', 'second'])
	assert labels == ['first', 'second', 'head', 'tail']

	mut values := []int{cap: 8}
	values << [2, 3]
	backing := values.data
	values.prepend(1)
	assert values == [1, 2, 3] && values.data == backing
	values.prepend(values)
	assert values == [1, 2, 3, 1, 2, 3]
	view := unsafe { values[1..3] }
	values.prepend(view)
	assert values == [2, 3, 1, 2, 3, 1, 2, 3]
	assert view == [2, 3]
	empty := []int{}
	values.prepend(empty)
	assert values.len == 8
}

struct PrependItem {
	value int
}

fn take_label(mut labels []string) string {
	return labels.pop()
}

fn test_array_ends() {
	values := Bytes([u8(1), 2])
	pointer := unsafe { &values }
	assert values.first() == 1 && values.last() == 2
	assert pointer.first() == 1 && pointer.last() == 2
	assert ['a', 'b'].last() == 'b'
	assert [[1, 2], [3]].last()[0] == 3

	mut records := [PrependItem{value: 6}, PrependItem{value: 8}]
	first := records.first()
	last := records.last()
	records[0] = PrependItem{value: 1}
	records[1] = PrependItem{value: 2}
	assert first.value == 6 && last.value == 8
	assert records.len == 2
}

fn test_fixed_array_ends() {
	values := [7, 9]!
	assert values.first() == 7 && values.last() == 9
}

fn test_array_pop() {
	mut labels := []string{cap: 8}
	labels << ['first', 'last']
	data := labels.data
	assert take_label(mut labels) == 'last'
	assert labels == ['first'] && labels.data == data && labels.cap == 8

	mut values := [1, 2, 3]
	view := unsafe { values[..] }
	assert values.pop() == 3 && values.len == 2 && values.cap == 2
	values << 9
	assert values == [1, 2, 9] && view == [1, 2, 3]

	mut rows := [['first'], ['last']]
	row := rows.pop()
	rows << ['new']
	assert row == ['last'] && rows[1] == ['new']

	mut records := []PrependItem{cap: 4}
	records << PrependItem{value: 6}
	record := records.pop()
	records << PrependItem{value: 8}
	assert record.value == 6 && records[0].value == 8
}

fn test_prepend_record_from_same_array() {
	mut items := []PrependItem{cap: 6}
	items << PrependItem{value: 1}
	items << PrependItem{value: 2}
	items.prepend(items[1])
	assert items[0].value == 2 && items[1].value == 1 && items[2].value == 2
}

fn counted_filter_predicate(value int, minimum int, mut calls []int) bool {
	calls[0] = calls[0] + 1
	return value >= minimum
}

fn starts_nonempty(text string) bool {
	return text != ''
}

fn make_filter_callback(mut calls []int) fn (string) bool {
	calls[0] = calls[0] + 1
	return starts_nonempty
}

fn select_nonempty_rows(rows [][]string) [][]string {
	return rows.filter(it.len > 0)
}

fn test_array_filter() {
	assert ['', 'a', '', 'β'].filter(it != '') == ['a', 'β']
	assert [true, false, true].filter(it) == [true, true]
	assert [1, 2, 3].filter([2, 3].filter(it > 2).len == it) == [1]
	assert [1, 2, 3]!.filter(it > 1) == [2, 3]
	assert select_nonempty_rows([[]string{}, ['retained']]) == [['retained']]

	mut calls := [0]
	minimum := 3
	assert [5, 1, 4, 2].filter(counted_filter_predicate(it, minimum, mut calls)) == [5, 4]
	assert calls[0] == 4
	assert ['a', '', 'b'].filter(starts_nonempty) == ['a', 'b']
	assert [1, 2, 3, 4].filter(fn (x int) bool { return x % 2 == 0 }) == [2, 4]
	assert ['a', '', 'b'].filter(make_filter_callback(mut calls)) == ['a', 'b']
	assert []string{}.filter(make_filter_callback(mut calls)).len == 0
	assert calls[0] == 6
}

struct RowCollector {
mut:
	rows [][]string
}

fn (mut c RowCollector) add(columns []string) {
	c.rows << columns.clone()
}

fn (mut c RowCollector) reset() {
	c.rows = [][]string{}
}

fn append_row(mut rows [][]string) {
	rows << ['borrowed', 'append']
}

fn append_rows(mut rows [][]string) {
	additions := [['one'], ['two', 'three']]
	rows << additions
}

fn prepend_rows(mut rows [][]string) {
	rows.prepend(['row'])
	rows.prepend([['head', 'start'], ['middle']])
}

fn test_prepend_nested_array_field() {
	mut collector := RowCollector{rows: [['tail']]}
	prepend_rows(mut collector.rows)
	assert collector.rows == [['head', 'start'], ['middle'], ['row'], ['tail']]
}

fn test_append_through_mutable_parameter() {
	mut rows := [['caller']]
	append_row(mut rows)
	assert rows.len == 2 && rows[0][0] == 'caller'
	assert rows[1][0] == 'borrowed' && rows[1][1] == 'append'
	append_rows(mut rows)
	assert rows.len == 4 && rows[2][0] == 'one' && rows[3][1] == 'three'
}

fn replace_rows(mut rows [][]string) {
	mut replacement := [][]string{cap: 8}
	replacement << ['caller', 'storage']
	unsafe { rows = replacement }
}

fn test_array_replacement_through_parameter() {
	mut collector := RowCollector{rows: [['before']]}
	before := unsafe { collector.rows[..] }
	replace_rows(mut collector.rows)
	assert collector.rows.len == 1 && collector.rows.cap >= 8
	assert collector.rows[0][0] == 'caller' && collector.rows[0][1] == 'storage'
	assert before[0][0] == 'before'
}

fn make_collector() RowCollector {
	mut c := RowCollector{}
	c.add(['initial'])
	return c
}

fn test_mutable_array_field_growth() {
	mut collector := make_collector()
	mut columns := ['first', 'row']
	collector.add(columns)
	columns[0] = 'changed'
	assert collector.rows[1][0] == 'first'

	before := collector.rows
	mut copy := collector
	copy.add(['copy'])
	collector.add(['original'])
	assert before.len == 2 && before[1][1] == 'row'
	assert copy.rows.len == 3 && copy.rows[2][0] == 'copy'
	assert collector.rows.len == 3 && collector.rows[2][0] == 'original'

	for i in 0 .. 21 {
		collector.add(['row ${i}'])
	}
	assert collector.rows.len == 24 && collector.rows[23][0] == 'row 20'
	collector.reset()
	collector.add(['new'])
	assert collector.rows.len == 1 && collector.rows[0][0] == 'new'
	assert before.len == 2 && before[0][0] == 'initial'
}

fn test_array_copy() {
	mut values := [1, 2, 3, 4]!
	assert copy(mut values[1..], values[..3]) == 3
	assert values == [1, 1, 2, 3]!
	assert copy(mut values, []int{}) == 0
	mut bytes := []u8{len: 3}
	assert copy(mut bytes, 'abcde') == 3
	assert bytes.bytestr() == 'abc'
}

fn test_array_delete() {
	mut values := []int{len: 5, cap: 8, init: index + 1}
	values.delete(1)
	assert values == [1, 3, 4, 5] && values.cap == 8

	view := unsafe { values[..] }
	values.delete_many(1, 2)
	assert values == [1, 5] && values.cap == 2
	assert view == [1, 3, 4, 5]

	mut bytes := []u8{len: 3, cap: 8, init: u8(index + 1)}
	bytes.delete_last()
	assert bytes.len == 2 && bytes.cap == 8
	assert unsafe { (&u8(bytes.data))[2] == 0 }
	alias := unsafe { bytes[..] }
	bytes.delete_last()
	assert bytes == [u8(1)] && alias == [u8(1), 2]
}

fn test_array_insert() {
	mut values := []int{len: 3, cap: 8, init: 2 * index + 1}
	values.insert(1, 2)
	assert values == [1, 2, 3, 5] && values.cap == 8

	view := unsafe { values[1..3] }
	values.insert(2, view)
	assert values == [1, 2, 2, 3, 3, 5]
	assert view == [2, 3]
	values.insert(values.len, 6)
	assert values.last() == 6

	mut rows := [[3, 4]]
	rows.insert(0, [1, 2])
	assert rows == [[1, 2], [3, 4]]
}

fn test_unsafe_scalar_pointer_indexing() {
	mut values := [i64(10), i64(20), i64(30)]
	unsafe {
		pointer := &values[1]
		back := -1
		assert pointer[back] == i64(10)
		assert &pointer[1] == &values[2]
		pointer[1] = i64(45)
		pointer[back] += i64(2)
	}
	assert values == [i64(12), i64(20), i64(45)]
}

const indexed_numbers = [10, 20, 30]

fn test_wide_array_subscripts() {
	index := u32(1)
	assert unsafe { *(&indexed_numbers[index]) } == 20
	mut values := indexed_numbers.clone()
	values[u64(2)] = 80
	assert values[i64(2)] == 80
	assert (values[u64(0x100000000)] or { -1 }) == -1
	assert (values[i64(-0x100000000)] or { -1 }) == -1
}
fn test_clear_and_trim_array_reference() {
	mut values := ['first', 'second']
	mut reference := unsafe { &values }
	reference.trim(1)
	assert values == ['first']
	reference.clear()
	assert values.len == 0
}

fn test_reverse_array_values() {
	values := [['first'], ['second'], ['third']]
	mut reversed := values.reverse()
	assert reversed == [['third'], ['second'], ['first']]
	reversed[0][0] = 'changed'
	assert values[2][0] == 'third'
	assert []string{}.reverse().len == 0
}

fn spread_element(mut values []int) int {
	values[0] = 9
	return 3
}

fn test_dynamic_array_literal_spreads() {
	mut values := [1, 2]
	empty := []int{}
	result := [0, ...values, ...empty, spread_element(mut values), ...values]
	assert result == [0, 1, 2, 3, 9, 2]
}

fn test_local_array_element_references() {
	numbers := [4, 8]
	number := &numbers[1]
	assert *number == 8
	names := ['first', 'second']
	for i in 0 .. names.len {
		name := &names[i]
		assert '${*name}' == names[i]
	}
}

fn test_free_erased_array_reference() {
	mut values := ['first', 'second']
	alias := values[..]
	raw := unsafe { &array(&values) }
	unsafe { raw.free() }
	assert values.len == 0
	assert alias == ['first', 'second']
	values << 'third'
	assert values == ['third']
}

type ExportBuffer = []u8

fn test_dynamic_array_cast() {
	buffer := ExportBuffer([u8(4), 8])
	assert []u8(buffer) == [u8(4), 8]
}

fn append_sample(mut samples [][]int, value int) {
	samples[0] << value
}

fn test_append_to_indexed_array() {
	mut rows := [[]int{}, [9]]
	append_sample(mut rows, 1)
	before := rows[0]
	append_sample(mut rows, 2)
	assert rows == [[1, 2], [9]]
	assert before == [1]
	mut cube := [[[1]]]
	cube[0][0] << 2
	assert cube == [[[1, 2]]]
}

fn test_append_to_mutable_array_iteration_value() {
	mut rows := [[1], [2, 3]]
	for mut row in rows {
		row << 4
		assert row.last() == 4
	}
	assert rows == [[1, 4], [2, 3, 4]]
	mut table := {'row': [1]}
	for _, mut row in table {
		row << 4
	}
	assert table['row'] == [1, 4]
}
