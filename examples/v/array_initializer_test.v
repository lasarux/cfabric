@[has_globals]
module main

__global calls int

fn next_value() int {
	calls++
	return calls
}

fn test_array_initializer_evaluation() {
	index := 40
	values := []int{init: index * 2, len: 3, cap: 8}
	assert values.len == 3 && values.cap == 8
	assert values[0] == 0 && values[1] == 2 && values[2] == 4
	assert index == 40

	calls = 0
	items := []int{len: 3, init: next_value()}
	assert items[0] == 1 && items[1] == 2 && items[2] == 3
	assert []int{len: 0, init: next_value()}.len == 0 && calls == 3
	fixed := [3]int{init: next_value()}
	assert fixed[0] == 4 && fixed[2] == 6 && calls == 6
	assert [2]int{}[1] == 0
}

fn test_array_initializer_nested_scope() {
	mut rows := [][]int{len: 2, init: []int{len: index + 1, init: index + 10}}
	assert rows[0].len == 1 && rows[0][0] == 10
	assert rows[1].len == 2 && rows[1][1] == 11
	rows[0][0] = 42
	assert rows[1][0] == 10

	values := []int{len: 3, init: if index == 1 { 10 } else { index }}
	assert values[0] == 0 && values[1] == 10 && values[2] == 2
}
