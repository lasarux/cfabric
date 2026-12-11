const escapes = {
	98: `\b`
	110: `\n`
	116: `\t`
}

const aliases = {
	'first': first_value
	'second': 42
}

const first_value = 41

struct Header {
	fields map[string]int
}

fn find_escape(table map[int]rune, code int) rune {
	return table[code] or { `?` }
}

fn test_constant_maps() {
	assert escapes.len == 3 && 116 in escapes && 42 !in escapes
	assert find_escape(escapes, 110) == `\n`
	assert find_escape(escapes, 32) == `?`
	assert escapes[0] == 0
	assert aliases['first'] == 41 && aliases['second'] == 42
	header := Header{fields: aliases}
	assert header.fields['second'] == 42
	assert Header{}.fields.len == 0
}

fn test_map_keys_snapshot() {
	mut table := {'first': 1, 'second': 2, 'third': 3}
	mut snapshot := table.keys()
	table.delete('second')
	table['fourth'] = 4
	assert snapshot == ['first', 'second', 'third']
	assert table.keys() == ['first', 'third', 'fourth']
	snapshot[0] = 'changed'
	assert 'first' in table && 'changed' !in table
	assert map[string]int{}.keys().len == 0
}
