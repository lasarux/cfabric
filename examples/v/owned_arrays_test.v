type ByteLoader = fn (name string) ![]u8

struct Packet {
	bytes []u8
	labels [][]string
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
