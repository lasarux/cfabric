fn label(name string, count int) string {
	return '${name}: ${count} items (100%)'
}

fn last_byte_error(text string, position int) !string {
	return error('position ${position}, found "${[
		text[text.len - 1],
	].bytestr()}"')
}

fn test_interpolated_strings() {
	first := label('draft', 2)
	second := label('final', 3)
	assert first == 'draft: 2 items (100%)'
	assert second == 'final: 3 items (100%)'
	assert 'nested ${'result ${true}'}' == 'nested result true'
	assert 'literal $name costs ${2}' == 'literal $name costs 2'
}

fn test_multiline_interpolated_error() {
	message := last_byte_error('12x', 2) or { err.msg() }
	assert message == 'position 2, found "x"'
	assert [u8(86), 33].bytestr() == 'V!'
}
