const preset = {
	'HOME': 'root'
	'TERM': 'dumb'
}

const replacement = {
	'TERM': 'xterm'
}

fn environment() map[string]string {
	return preset
}

fn replacement_environment() map[string]string {
	return replacement
}

fn clear_home(mut values map[string]string) {
	for key, mut value in values {
		if key == 'HOME' {
			value = ''
		}
	}
}

fn replace_environment(mut values map[string]string) {
	values = replacement_environment()
}

fn clear_environment(mut values map[string]string) {
	values = map[string]string{}
}

fn test_mutable_map_parameters() {
	mut values := environment()
	clear_home(mut values)
	assert values['HOME'] == '' && values['TERM'] == 'dumb'
	assert preset['HOME'] == 'root'

	replace_environment(mut values)
	assert values.len == 1 && values['TERM'] == 'xterm'
	mut seen := 0
	for key, value in values {
		assert key == 'TERM' && value == 'xterm'
		seen++
	}
	assert seen == 1
	clear_environment(mut values)
	assert values.len == 0
}

fn test_mutable_array_iteration() {
	mut values := [f64(1.25), 2.5]
	for index, mut value in values {
		value += f64(index) + 1.0
	}
	assert values[0] == 2.25 && values[1] == 4.5
}

fn set_row(mut rows map[int][]int, key int) {
	rows[key] = [key, key * 2]
}

fn test_map_index_assignment() {
	mut rows := map[int][]int{}
	for i in 0 .. 20 {
		set_row(mut rows, i)
	}
	assert rows.len == 20
	for i in 0 .. 20 {
		assert rows[i][0] == i && rows[i][1] == i * 2
	}
	rows[4] = [91]
	assert rows.len == 20 && rows[4].len == 1 && rows[4][0] == 91
}

fn change_count(mut counts map[string]int) int {
	counts['count'] = 100
	counts['new'] = 7
	return 3
}

struct Table {
mut:
	columns map[string][]int
}

fn test_map_field_assignment() {
	mut table := Table{}
	table.columns['first'] = [1, 2]
	assert table.columns['first'] == [1, 2]
	table.columns['first'] = [3]
	assert table.columns['first'] == [3]
	table.columns['second'] = [4, 5]
	assert table.columns['second'] == [4, 5]
	table.columns = {}
	assert table.columns.len == 0
	table.columns['next'] = [7]
	assert table.columns['next'] == [7]
}

fn test_map_index_updates() {
	mut counts := map[string]int{}
	counts['count']++
	assert counts['count'] == 1
	counts['count'] += change_count(mut counts)
	assert counts['count'] == 4 && counts['new'] == 7 && counts.len == 2
	counts['missing'] -= 2
	assert counts['missing'] == -2 && counts.len == 3
}

fn evaluated_key(value int) int {
	return value
}

fn make_literal_map(value int) map[string][]int {
	return {'first': [value], 'second': [value + 1]}
}

fn test_runtime_map_literals() {
	rows := make_literal_map(41)
	assert rows['first'] == [41] && rows['second'] == [42]
	mut order := ''
	for _, value in {1: 'first', 2: 'second'} {
		order += value
	}
	assert order == 'firstsecond'
	entries := {evaluated_key(1): 'first', 2: 'second', evaluated_key(1): 'changed'}
	assert entries.len == 2 && entries[1] == 'changed' && entries[2] == 'second'
}

fn test_map_delete() {
	mut table := Table{columns: {'first': [1], 'middle': [2], 'last': [3]}}
	table.columns.delete('middle')
	table.columns.delete('missing')
	assert table.columns.len == 2 && 'middle' !in table.columns
	assert table.columns['last'] == [3]
	mut order := ''
	for key, _ in table.columns {
		order += key
	}
	assert order == 'firstlast'
	table.columns.delete('first')
	table.columns.delete('last')
	assert table.columns.len == 0
	table.columns['new'] = [4]
	assert table.columns['new'] == [4]
	table.columns.clear()
	table.columns.clear()
	assert table.columns.len == 0 && 'new' !in table.columns
	table.columns['again'] = [5]
	assert table.columns['again'] == [5]
}

fn reserve_columns(mut columns map[string][]int, capacity u32) {
	columns.reserve(capacity)
}

fn test_map_reserve() {
	mut table := Table{}
	table.columns.reserve(4)
	assert table.columns.len == 0
	table.columns['first'] = [1, 2]
	reserve_columns(mut table.columns, 32)
	table.columns.reserve(0)
	table.columns['second'] = [3]
	assert table.columns.len == 2
	assert table.columns['first'] == [1, 2] && table.columns['second'] == [3]
	mut order := ''
	for key, _ in table.columns {
		order += key
	}
	assert order == 'firstsecond'
}

fn test_map_equality() {
	rows := {'a': [1, 2], 'b': [3]}
	reordered := {'b': [3], 'a': [1, 2]}
	assert rows == reordered
	assert rows != {'a': [1, 2], 'c': [3]}
	assert rows != {'a': [1, 2], 'b': [5]}
	assert rows != {'a': [1, 2]}
	assert Table{columns: rows} == Table{columns: reordered}
	assert Table{} == Table{}
}
