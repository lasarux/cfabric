@[_pack: '1']
struct Header {
	kind u8
	tag u32
	bytes [4]u8
}

struct Timestamp {
	ticks i64
}

union Payload {
	Header
	Timestamp
}

const tag_offset = __offsetof(Header, tag)

fn make_payload() Payload {
	return Payload{
		Header: Header{kind: 3, tag: u32(0x10203040), bytes: [u8(1), 2, 3, 4]!}
	}
}

fn test_packed_records() {
	assert sizeof(Header) == 9 && sizeof(Payload) == 16
	assert tag_offset == 1 && __offsetof(Header, bytes) == 5
	assert __offsetof(Payload, Timestamp) == 0
	payload := make_payload()
	value := unsafe { payload.Header }
	assert value.tag == u32(0x10203040) && value.bytes[3] == 4
	assert sizeof(value) == 9 && sizeof(value.tag) == 4
	assert Header{}.bytes[1] == 0
}

struct Container {
	payload Payload
}

fn test_unsafe_write_through_packed_union() {
	mut records := [Container{payload: make_payload()}]
	unsafe {
		records[0].payload.Header.tag = u32(42)
	}
	assert unsafe { records[0].payload.Header.tag } == 42
	assert unsafe { records[0].payload.Header.kind } == 3
}
