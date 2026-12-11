@[has_globals]
module main

__global head &Link
__global active_link = ?&Link(none)

struct Link {
mut:
	next &Link = unsafe { nil }
}

struct LinkOf[T] {
	value T
	next  &LinkOf[T] = unsafe { nil }
}

fn forward(link &Link) &Link {
	return link
}

fn (link &Link) tail() &Link {
	return link.next
}

fn (link Link) terminal() bool {
	return link.next == unsafe { nil }
}

fn make_link[T](value T) LinkOf[T] {
	return LinkOf[T]{ value: value }
}

fn test_record_pointer_types() {
	assert head == unsafe { nil }
	assert forward(head) == unsafe { nil }
	assert Link{}.next == unsafe { nil }
	generic := make_link[int](7)
	assert generic.value == 7 && generic.next == unsafe { nil }
}

fn test_global_optional_pointer() {
	assert active_link == none
	mut link := Link{}
	reference := unsafe { &link }
	active_link = reference
	saved := active_link
	active_link = none
	assert (saved or { panic('missing link') }) == reference
	if current := saved {
		assert current.tail() == unsafe { nil }
		assert current.terminal()
		assert current.next == unsafe { nil }
	} else {
		assert false
	}
	assert active_link == none
}

@[heap]
struct ReferencedRows {
	rows [][]string
	name string = 'kept'
}

fn make_referenced_rows(word string) !&ReferencedRows {
	mut rows := [['first']]
	rows << [word]
	return &ReferencedRows{rows: rows}
}

fn test_record_reference_literal() {
	first := make_referenced_rows('one') or { panic(err.msg()) }
	second := make_referenced_rows('two') or { panic(err.msg()) }
	assert first != second && first.name == 'kept'
	assert first.rows == [['first'], ['one']]
	assert second.rows == [['first'], ['two']]
	generic := &LinkOf[int]{value: 7}
	assert generic.value == 7 && generic.next == unsafe { nil }
	assert (&LinkOf[int]{value: 8}).value == 8
}

struct LinkStore {
	links []LinkOf[int]
}

struct LinkView {
	source &LinkStore
}

fn test_address_through_record_reference_field() {
	view := &LinkView{ source: &LinkStore{ links: [make_link(10), make_link(20)] } }
	link := &view.source.links[1]
	assert link.value == 20
	assert &view.source.links[0] != link
}

struct WordPair {
mut:
	low  u64
	high u64
}

struct ReferenceDefaults {
	ptr &WordPair = &WordPair{low: 11}
}

fn test_record_reference_defaults_are_independent() {
	first := ReferenceDefaults{}
	second := ReferenceDefaults{}
	assert first.ptr.low == 11 && second.ptr.low == 11
	assert first.ptr != second.ptr
}

const words = [u64(0), u64(5), u64(9)]

fn test_record_reference_dereference() {
	index := u32(1)
	mut pair := unsafe { *(&WordPair(&words[index])) }
	assert pair.low == 5 && pair.high == 9
	pair.low = 11
	assert words[index] == 5

	reference := &WordPair{low: 2, high: 3}
	copied := *reference
	assert copied.low == 2 && copied.high == 3
}

struct Counter {
mut:
	value int
}

fn (mut counter Counter) add(amount int) {
	counter.value += amount
}

fn increment(mut counter Counter) {
	counter.add(1)
}

fn new_counter() &Counter {
	return &Counter{value: 41}
}

fn increment_and_read(mut counter Counter) int {
	increment(mut counter)
	return counter.value
}

fn test_mutable_record_factory_argument() {
	assert increment_and_read(mut new_counter()) == 42
}

fn test_mutable_reference_iteration_over_slice() {
	values := [&Counter{value: 1}, &Counter{value: 2}]
	for mut value in values[1..] {
		value.add(40)
		value = &Counter{value: 99}
		assert value.value == 99
	}
	assert values[0].value == 1 && values[1].value == 42
}

fn test_mutable_record_reference_method() {
	mut counter := &Counter{value: 1}
	alias := counter
	counter.add(4)
	assert alias.value == 5
	increment(mut counter)
	assert alias.value == 6
}

struct Holder {
mut:
	counter &Counter
}

fn test_mutable_record_reference_field() {
	mut holder := Holder{counter: &Counter{value: 1}}
	view := holder.counter
	increment(mut holder.counter)
	holder.counter.add(3)
	assert view.value == 5
	holder.counter.value = 42
	assert view.value == 42
}

struct Row {
	items []Counter
	label ?string
}

fn test_record_field_equality() {
	assert Counter{} == Counter{value: 0}
	assert Counter{value: 1} != Counter{}
	assert Row{} == Row{}
	assert Row{label: 'item'} != Row{}
	assert Row{label: 'item'} == Row{label: 'item'}
	assert Row{items: [Counter{value: 2}]} == Row{items: [Counter{value: 2}]}
	assert Row{items: [Counter{value: 2}]} != Row{items: [Counter{value: 9}]}
}

fn test_write_through_scalar_reference() {
	mut value := Counter{value: 1}
	reference := &value.value
	unsafe { *reference = 42 }
	assert value.value == 42
}

@[heap]
struct ParentRecord {
mut:
	count int
}

struct ChildRecord {
	parent &ParentRecord
}

fn (mut parent ParentRecord) child() ChildRecord {
	assert &parent == ChildRecord{parent: parent}.parent
	return ChildRecord{parent: parent}
}

fn build_child() ChildRecord {
	mut parent := ParentRecord{count: 2}
	child := parent.child()
	parent.count = 42
	return child
}

fn test_heap_receiver_reference() {
	child := build_child()
	assert child.parent.count == 42
}

@[heap]
struct CounterTable {
mut:
	values [2]Counter
}

fn (mut table CounterTable) update(index int) {
	mut counter := &table.values[index]
	counter.add(42)
}

fn test_array_field_element_reference() {
	mut table := &CounterTable{}
	table.update(1)
	assert table.values[0].value == 0 && table.values[1].value == 42
}

struct RowCounter {
	base int
}

fn (counter &RowCounter) count(row &Row) int {
	return counter.base + row.items.len
}

fn (counter &RowCounter) forward_count(row &Row) int {
	return counter.count(row)
}

fn (row &Row) item_count() int {
	return row.items.len
}

fn measure_row(extra int, row &Row) int {
	return extra + row.items.len
}

fn (counter &RowCounter) measure(row &Row, extra int) int {
	return counter.base + measure_row(extra, row) + row.item_count()
}

fn measure_through(counter &RowCounter, row &Row) int {
	return counter.measure(row, 3)
}

fn preserve_row(row &Row) &Row {
	return row
}

struct NamedRow {
	label string
}

fn upper_name(row &NamedRow) string {
	return row.label[1..].to_upper()
}

fn new_row_reference(value int) &Row {
	row := Row{items: [Counter{value: value}]}
	return preserve_row(row)
}

fn test_implicit_record_borrow() {
	counter := RowCounter{base: 10}
	row := Row{items: [Counter{value: 7}, Counter{value: 11}]}
	assert counter.count(row) == 12
	assert counter.forward_count(row) == 12
	assert counter.measure(&row, 3) == 17
	assert measure_through(&counter, &row) == 17
	named := NamedRow{label: '.txt'}
	assert upper_name(&named) == 'TXT'
	first := new_row_reference(21)
	second := new_row_reference(42)
	assert first.items[0].value == 21 && second.items[0].value == 42
}
