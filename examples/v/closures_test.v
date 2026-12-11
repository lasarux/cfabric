fn make_counter(start int) fn (int) int {
	mut count := start
	return fn [mut count] (step int) int {
		count += step
		return count
	}
}

fn test_closure_state() {
	first := make_counter(10)
	second := make_counter(30)
	assert first(2) == 12 && first(4) == 16 && second(1) == 31

	mut value := 5
	next := fn [mut value] () int {
		value++
		return value
	}
	assert next() == 6 && value == 5
	value = 20
	assert next() == 7 && value == 20
}

fn make_row() fn (int) ![]int {
	mut row := [10]
	return fn [mut row] (value int) ![]int {
		row << value
		return row
	}
}

fn test_closure_result_storage() {
	extend := make_row()
	first := extend(20) or { panic(err.msg()) }
	second := extend(30) or { panic(err.msg()) }
	assert first == [10, 20]
	assert second == [10, 20, 30]
}

struct Row {
	items []int
}

fn read_row_field(row Row, index int) int {
	items := &row.items
	return unsafe { (*items)[index] }
}

fn test_addressed_parameter_with_trailing_argument() {
	assert read_row_field(Row{items: [10, 20]}, 1) == 20
}

@[heap]
struct SharedState {
mut:
    value int
}

fn (mut state SharedState) getter() fn () int {
    get := fn [mut state] () int { return state.value }
    state.value = 42
    return get
}

fn make_getter() fn () int {
    mut state := &SharedState{value: 7}
    return state.getter()
}

fn test_mutable_heap_receiver_capture() {
    get := make_getter()
    assert get() == 42
}
