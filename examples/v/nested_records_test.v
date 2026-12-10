struct Item {
	label string = 'item'
mut:
	count int
}

struct Box {
	index u8
mut:
	item Item
}

struct Envelope {
	Error
	Box
	marker bool
}

fn (mut item Item) increment() {
	item.count++
}

fn make_box() Box {
	return Box{
		index: 3
		item:  Item{ count: 40 }
	}
}

fn test_nested_records() {
	empty := Box{}
	assert empty.item.label == 'item' && empty.item.count == 0

	mut box := make_box()
	before := box
	box.item.increment()
	box.item.count++
	assert box.index == u8(3) && box.item.count == 42
	assert before.item.count == 40

	box.item = Item{ count: 5 }
	assert box.item.count == 5 && before.item.count == 40
}

fn test_embedded_records() {
	mut value := Envelope{
		marker: true
		Box:    make_box()
	}
	assert value.marker && value.index == u8(3)
	value.item.count++
	assert value.Box.item.count == 41
	assert value.msg() == '' && value.code() == 0
}
