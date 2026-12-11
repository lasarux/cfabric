fn C.strnlen(voidptr, uint) uint
fn C.strlen(&char) uint
fn C.strtod(&char, &&char) f64

fn test_double_pointer_cast_for_c() {
	text := '42.5!'
	mut tail := [voidptr(0)]
	assert C.strtod(&char(text.str), &&char(tail.data)) == 42.5
	assert unsafe { (&u8(tail[0]))[0] } == u8(`!`)
}

fn test_indexed_c_string_table() {
	mut storage := [voidptr(0), voidptr(0)]
	table := &&char(storage.data)
	first := 'sample'
	unsafe {
		table[0] = &char(first.str)
		assert voidptr(table[0]) == voidptr(first.str)
		assert table[1] == nil
	}
}

fn check_string_reference_order(first &string, same &string, second &string) {
	assert first != same
	assert first <= same && same >= first
	assert !(first < same) && !(same > first)
	assert first < second && second > first
}

fn test_string_reference_order() {
	first := 'alpha'
	same := first.clone()
	second := 'bravo'
	check_string_reference_order(&first, &same, &second)
}

fn byte_count(data &u8, length int) int {
	assert C.strnlen(voidptr(data), uint(length + 1)) == uint(length)
	return length
}

fn count_string(data &string) int {
	return byte_count(data.str, data.len)
}

fn keep_string(data &string) &string {
	return data
}

fn make_reference(data string) &string {
	return &data
}

fn get_text() string {
	return 'temporary'
}

fn with_optional_borrow(borrow bool) string {
	mut data := 'before'
	if borrow {
		assert count_string(data) == 6
	}
	data = 'after'
	return data
}

fn test_string_reference_arguments() {
	data := 'a café'
	assert count_string(data) == 7
	assert count_string(&data) == 7
	assert count_string(get_text()) == 9
	assert with_optional_borrow(true) == 'after'
	assert with_optional_borrow(false) == 'after'
}

struct CompareLabel {
	text string
}

fn test_pass_string_members_to_compare() {
	values := ['alpha', 'bravo']
	label := CompareLabel{text: 'bravo'}
	assert compare_strings(values[0], label.text) == -1
	assert compare_strings(label.text, values[0]) == 1
	assert compare_strings(values[1], label.text) == 0
}

fn string_length(data string) int {
	return data.len
}

fn string_length_at(values []string, index int) int {
	address := &values[index]
	return string_length(address)
}

fn test_pass_string_reference_by_value() {
	assert string_length_at(['abc', 'café'], 1) == 5
	text := 'alpha'
	assert string_length(keep_string(&text)) == 5
}

fn test_shorten_string_length() {
	mut number := '42.0'
	original := number
	unsafe { number.len -= 2 }
	assert number == '42' && number.len == 2
	assert original == '42.0' && original.len == 4
	assert unsafe { number.str[2] } == 0
	unsafe { number.len = 0 }
	assert number == ''
}

fn first_byte(pointer byteptr) u8 {
	return unsafe { pointer[0] }
}

fn test_legacy_c_pointer_aliases() {
	source := c'abc'
	assert first_byte(byteptr(source)) == 97
	assert C.strnlen(charptr(byteptr(source)), 4) == 3
	assert C.strlen(unsafe { &char(byteptr(source)) }) == 3
	assert voidptr(byteptr(0)) == voidptr(0)
}

fn test_string_reference_lifetime() {
	mut data := 'first'
	reference := keep_string((data))
	assert reference == &data
	data = 'second'
	assert *reference == 'second' && reference.len == 6
	retained := make_reference(data)
	data = 'third'
	assert *retained == 'second' && *reference == 'third'
}
fn test_raw_string_storage() {
	text := 'hello'
	view := unsafe { string{str: text.str, len: text.len, is_lit: 1} }
	assert view.str == text.str && view.len == text.len
	assert view == text && string{}.len == 0
}

fn test_write_string_storage() {
	unsafe {
		data := malloc_noscan(3)
		mut text := string{str: data, len: 2}
		text.str[0] = `b`
		text.str[1] = `c`
		text.str[2] = 0
		assert text == 'bc'
		text.free()
	}
}

fn test_write_through_string_reference() {
	start := 'ab'
	mut text := start + 'cd'
	reference := unsafe { &text }
	unsafe { *reference = 'changed' }
	assert text == 'changed' && text.len == 7
}

struct TextView {
	text string
}

fn test_address_of_string_byte() {
	text := 'hello'
	view := TextView{text: text}
	assert unsafe { *(&text.str[1]) } == u8(`e`)
	assert unsafe { *(&view.text.str[2]) } == u8(`l`)
}

fn tail_reference(text string, start int) &string {
	return &text[start..]
}

fn test_address_of_string_slice() {
	mut text := 'clock'
	tail := tail_reference(text, 2)
	middle := &text[1..3]
	text = 'different'
	assert tail.len == 3 && *tail == 'ock'
	assert middle.len == 2 && *middle == 'lo'
}

fn test_pass_fixed_array_element_address() {
	data := [u8(97), 98, 0]!
	assert first_byte(&data[1]) == 98
	assert first_byte(byteptr(&data[0])) == 97
	assert C.strlen(&char(&data[0])) == 2
}

fn retained_byte(value u8) &u8 {
	return &value
}

fn test_scalar_reference_lifetime() {
	retained := retained_byte(42)
	mut value := 7
	address := &value
	value = 9
	assert address == &value
	assert unsafe { *retained } == 42 && unsafe { *address } == 9
}
