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

type ItemAlias = Item

fn (item Item) read_count() int {
	return item.count
}

fn (item ItemAlias) next_count() int {
	return item.count + 1
}

fn first_item(items []Item) Item {
	return items[0]
}

const base_box = Box{index: 7, item: Item{label: 'base', count: 8}}
const inherited_box = Box{
	...base_box
	index: 9
}
const inherited_label = base_box.item.label + ' suffix'

const default_x = f32(1)

struct Axis {
	x f32
	y f32
	z f32
}

struct Transform {
mut:
	scale Axis = Axis{default_x, 1, 1}
	box   Box  = Box{
		item: Item{ count: 2 }
	}
}

struct Palette {
	title int = rgb(112, 168, 224)
}

const saved_box = Box{index: 5, item: Item{count: 19}}

struct Defaults {
	palette Palette = make_palette()
	cached  Box     = saved_box
}

fn rgb(red int, green int, blue int) int {
	assert red == 112 && green == 168 && blue == 224
	return 0x1000000 | red << 16 | green << 8 | blue
}

fn make_palette() Palette {
	return Palette{}
}

struct Envelope {
	Error
	Box
	marker bool
}

fn (mut item Item) increment() {
	item.count++
}

fn (mut box Box) advance() {
	box.item.increment()
}

fn (box &Box) item_count() int {
	return box.item.count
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
	value.advance()
	assert value.item_count() == 42
	assert value.msg() == '' && value.code() == 0

	promoted := Envelope{index: 7, marker: true}
	assert promoted.Box.index == 7 && promoted.Box.item.label == 'item' && promoted.marker
	spread := Envelope{...promoted, index: 8}
	assert spread.index == 8 && promoted.index == 7
}

fn test_record_field_defaults() {
	default_x := f32(4)
	mut first := Transform{}
	second := Transform{
		scale: Axis{default_x, 2, 3}
	}
	first.box.item.increment()
	assert first.scale.x == 1 && first.scale.y == 1 && first.scale.z == 1
	assert second.scale.x == 4 && second.scale.y == 2 && second.scale.z == 3
	assert first.box.item.count == 3 && second.box.item.count == 2
	assert second.box.item.label == 'item' && second.box.index == u8(0)
}

fn test_function_field_defaults() {
	rgb := 12
	saved_box := Box{index: 1}
	first := Defaults{}
	second := Defaults{palette: Palette{title: rgb}, cached: saved_box}
	assert first.palette.title == 0x170a8e0
	assert first.cached.index == 5 && first.cached.item.count == 19
	assert second.palette.title == 12 && second.cached.index == 1
}

fn test_record_update() {
	assert inherited_box.index == 9 && inherited_box.item.count == 8
	assert inherited_box.item.label == 'base' && inherited_label == 'base suffix'
	parent := make_box()
	updated := Box{...parent, index: 4}
	assert updated.index == 4 && updated.item.count == 40
	assert parent.index == 3
}

fn test_record_alias() {
	item := ItemAlias{count: 8}
	assert item.read_count() == 8 && item.next_count() == 9
	assert first_item([item]).count == 8
	assert Item(item).count == 8 && ItemAlias(Item{count: 9}).next_count() == 10
}
