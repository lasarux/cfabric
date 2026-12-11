type ByteLoader = fn (name string) ![]u8

struct Packet {
	bytes []u8
	labels [][]string
}

struct PacketSlot {
mut:
	packet ?Packet
}

@[heap]
struct PacketStore {
mut:
	slot PacketSlot
}

fn (mut store PacketStore) set_packet(last u8) {
	mut slot := PacketSlot{}
	mut bytes := [u8(1), 2]
	bytes << last
	slot.packet = Packet{bytes: bytes}
	store.slot = slot
}

fn test_replace_nested_array_storage() {
	mut store := &PacketStore{}
	store.set_packet(42)
	first := store.slot.packet or { panic('missing first packet') }
	store.set_packet(7)
	second := store.slot.packet or { panic('missing second packet') }
	assert first.bytes == [u8(1), 2, 42]
	assert second.bytes == [u8(1), 2, 7]
}

fn load_bytes(name string) ![]u8 {
	if name == '' {
		return error('missing name')
	}
	bytes := [u8(1), 2, 3]
	return bytes[1..]
}

fn relay(loader ByteLoader, name string) ![]u8 {
	return loader(name)!
}

fn make_packets(loader ByteLoader) ?[]Packet {
	bytes := relay(loader, 'demo') or { return none }
	return [Packet{bytes: bytes, labels: [['alpha'], ['beta', 'gamma']]}]
}

fn consume(loader ByteLoader) int {
	packets := make_packets(loader) or { return 0 }
	defer {
		assert packets[0].labels[1][1] == 'gamma'
	}
	return int(packets[0].bytes[1])
}

fn test_owned_array_returns() {
	for _ in 0 .. 64 {
		assert consume(load_bytes) == 3
	}
	loader := fn (_ string) ![]u8 {
		return []u8{}
	}
	assert (relay(loader, 'empty') or { panic(err.msg()) }).len == 0
	empty := []u8{}
	failed := relay(load_bytes, '') or {
		assert err.msg() == 'missing name'
		empty
	}
	assert failed.len == 0
}

fn copy_and_update(values []int) []int {
	mut result := []int{}
	result = values.clone()
	result[0] += 5
	return result
}

fn test_array_clones() {
	values := []int{len: 1, cap: 8}
	cloned := copy_and_update(values)
	assert values[0] == 0 && cloned[0] == 5 && cloned.cap == 8
	assert [[1, 2]].clone()[0][1] == 2
	assert [1, 2]!.clone()[1] == 2
}
