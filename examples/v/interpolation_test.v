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

fn test_string_append() {
	text := 'zero one'
	mut context := '...'
	context += text[..5]
	context += '${text[5..]}'
	context += '!'
	assert context == '...zero one!' && context.len == 12

	mut bytes := [u8(97), 0, 98, 0]!
	part := unsafe { tos(&bytes[0], 3) }
	mut joined := part
	joined += part
	assert joined.len == 6
	assert joined[1] == 0 && joined[2] == 98 && joined[4] == 0 && joined[5] == 98
	assert unsafe { joined.str[6] } == 0
	combined := '!' + joined
	assert combined.len == 7 && combined[5] == 0 && combined[6] == 98
}

enum TokenKind as int {
	whitespace
	keyword = 7
}

enum Severity {
	warning
	error
}

fn (severity Severity) str() string {
	return match severity {
		.warning { 'warning!' }
		.error { 'error!' }
	}
}

fn describe(kind TokenKind, severity Severity) string {
	return 'token ${kind}: ${severity}'
}

fn test_enum_interpolation() {
	assert describe(.keyword, .warning) == 'token keyword: warning!'
	assert describe(.whitespace, .error) == 'token whitespace: error!'
	unknown := -3
	assert describe(unsafe { TokenKind(unknown) }, .error) == 'token -3: error!'
}

struct ItemCount {
	count int
}

fn (item &ItemCount) str() string {
	return 'count=${item.count}'
}

fn test_record_interpolation() {
	item := ItemCount{count: 42}
	assert 'item ${item}' == 'item count=42'
	assert 'item ${&ItemCount{count: 10}}' == 'item &count=10'
	empty := unsafe { &ItemCount(nil) }
	assert 'item ${empty}' == 'item &nil'
}

fn test_numeric_interpolation_format() {
	hours, minutes, seconds := 7, 8, 9
	assert '${hours:02}:${minutes:02}:${seconds:02}' == '07:08:09'
	negative := -4
	assert '[${negative:04}][${negative:-4}]' == '[-004][-4  ]'
	denominator := 8.0
	assert '${1.0 / denominator:.3f}' == '0.125'
}
