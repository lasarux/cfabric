fn C.free(voidptr)

fn split_at_first(text string, sep string) (string, string, bool) {
	if i := text.index(sep) {
		return text[..i], text[i + sep.len..], true
	}
	return text, '', false
}

fn test_string_search() {
	text := 'α::β::γ'
	assert (text.index('::') or { -1 }) == 2
	assert (text.last_index('::') or { -1 }) == 6
	assert (text.index('') or { -1 }) == 0
	assert (text.last_index('') or { -1 }) == text.len
	assert ('aaaa'.last_index('aa') or { -1 }) == 2
	assert (text.index('z') or { -1 }) == -1
	assert (text.last_index('z') or { -1 }) == -1
	assert ('a'.last_index('aa') or { -1 }) == -1
	assert (''.index('') or { -1 }) == 0
	assert (''.last_index('') or { -1 }) == 0

	assert text.contains('β::') && text.contains('') && !text.contains('z')
	assert text.starts_with('α::') && text.ends_with('::γ')
	assert !text.starts_with('β') && !text.ends_with('β')
	assert 'a'.starts_with('') && 'a'.ends_with('')
	assert !'a'.starts_with('aa') && !'a'.ends_with('aa')
}

fn test_string_index_after() {
	text := 'α::β::γ'
	assert (text.index_after('::', -10) or { -1 }) == 2
	assert (text.index_after('::', 3) or { -1 }) == 6
	assert (text.index_after('::γ', 6) or { -1 }) == 6
	assert (text.index_after('::γ', 7) or { -1 }) == -1
	assert text.index_after_('γ', 6) == 8
	assert text.index_after_('', 3) == 3
	assert text.index_after_('', text.len) == -1
	assert ''.index_after_('', 0) == -1
	assert 'aaaba'.index_after_('aba', 0) == 2

	mut bytes := [u8(97), 0, 98, 97, 0]!
	mut zeros := [u8(0), 0]!
	buffer := unsafe { tos(&bytes[0], 4) }
	needle := unsafe { tos(&zeros[0], 1) }
	assert buffer.index_after_(needle, 0) == 1
	assert buffer.index_after_('b', 0) == 2
	assert buffer.index_after_('a', 1) == 3
}

fn test_string_byte_search() {
	text := 'éaéza'
	assert text.index_u8(`a`) == 2 && text.last_index_u8(`a`) == 6
	assert text.index_u8(u8(0xa9)) == 1 && text.last_index_u8(u8(0xa9)) == 4
	assert text.index_u8(`x`) == -1 && text.last_index_u8(`x`) == -1
	assert text.index_u8(0) == -1 && text.last_index_u8(0) == -1
	assert ''.index_u8(`a`) == -1 && ''.last_index_u8(0) == -1
	assert text.contains_u8(`a`) && text.contains_u8(u8(0xa9))
	assert !text.contains_u8(`x`) && !text.contains_u8(0) && !''.contains_u8(0)

	mut bytes := [u8(97), 0, 98, 0, 97, 0]!
	buffer := unsafe { tos(&bytes[0], 4) }
	assert buffer.contains_u8(0) && buffer.contains_u8(`b`)
	assert buffer.index_u8(0) == 1 && buffer.last_index_u8(0) == 3
	assert buffer.index_u8(`b`) == 2 && buffer.last_index_u8(`a`) == 0
}

fn test_string_replace() {
	assert 'aaaaa'.replace('aa', 'b') == 'bba'
	assert 'aa'.replace('a', 'aa') == 'aaaa'
	assert ':α::β:'.replace(':', '—') == '—α——β—'
	assert 'x'.replace('x', '') == ''
	assert 'ababc'.replace('ab', '') == 'c'
	assert 'text'.replace('', 'X') == 'text'
	assert ''.replace('x', 'y') == ''
	assert 'text'.replace('text extra', '') == 'text'
	assert 'this'.replace('no', 'yes') == 'this'

	mut data := [u8(97), 0, 98, 97, 0, 98, 0]!
	mut pattern := [u8(97), 0, 0]!
	mut insert := [u8(0), 99, 0]!
	text := unsafe { tos(&data[0], 6) }
	needle := unsafe { tos(&pattern[0], 2) }
	replacement := unsafe { tos(&insert[0], 2) }
	result := text.replace(needle, replacement)
	assert result.len == 6
	assert result[0] == 0 && result[1] == 99 && result[2] == 98
	assert result[3] == 0 && result[4] == 99 && result[5] == 98
	assert unsafe { result.str[result.len] } == 0
	copy := text.replace('z', '!')
	data[0] = 120
	assert copy.len == 6 && copy[0] == 97 && copy[1] == 0
}

fn test_string_replace_once() {
	assert 'aaaaa'.replace_once('aa', 'b') == 'baaa'
	assert 'aa'.replace_once('a', 'aa') == 'aaa'
	assert 'α::β::γ'.replace_once('::', '—') == 'α—β::γ'
	assert 'x'.replace_once('x', '') == ''
	assert 'ababc'.replace_once('ab', '') == 'abc'
	assert 'text'.replace_once('', 'X') == 'Xtext'
	assert ''.replace_once('', 'X') == 'X'
	assert ''.replace_once('x', 'y') == ''
	assert 'text'.replace_once('text extra', '') == 'text'

	mut bytes := [u8(97), 0, 98, 97, 0, 98, 0]!
	mut pattern := [u8(97), 0, 0]!
	text := unsafe { tos(&bytes[0], 6) }
	needle := unsafe { tos(&pattern[0], 2) }
	result := text.replace_once(needle, 'x')
	assert result.len == 5 && result[0] == 120 && result[1] == 98
	assert result[2] == 97 && result[3] == 0 && result[4] == 98
	assert unsafe { result.str[5] } == 0
	inserted := text.replace_once('', needle)
	assert inserted.len == 8 && inserted[0] == 97 && inserted[1] == 0 && inserted[2] == 97

	copy := text.replace_once('z', '!')
	bytes[0] = 121
	assert copy.len == 6 && copy[0] == 97 && copy[1] == 0
}

fn trim_dynamic(text string, cutset string) string {
	return text.trim(cutset)
}

fn test_string_trim() {
	assert 'line\r\n\r\n'.trim_right('\r\n') == 'line'
	assert '-- x --'.trim_left(' -') == 'x --'
	assert '-- x --'.trim(' -') == 'x'
	assert '---'.trim('-') == '' && '---'.trim_right('-') == ''
	assert 'x'.trim('') == 'x' && ''.trim('é') == ''
	assert trim_dynamic('-- x --', ' -') == 'x'
	assert trim_dynamic('é💡x💡é', 'é💡') == 'x'
	assert 'é💡x💡é'.trim_left('é💡') == 'x💡é'
	assert 'é💡x💡é'.trim_right('é💡') == 'é💡x'
	assert 'xá'.trim_right('ã') == 'xá'

	space := ' \t\r\nfoo \x0b\x0c'
	assert space.trim_space() == 'foo'
	assert space.trim_space_left() == 'foo \x0b\x0c'
	assert space.trim_space_right() == ' \t\r\nfoo'
	assert '\xc2\xa0foo\xc2\xa0'.trim_space() == '\xc2\xa0foo\xc2\xa0'

	assert '\xffxß'.trim_right('ß') == '�x'
	assert '\xffx\xff'.trim_right('\xff') == '\xffx'

	mut bytes := [u8(97), 0, 98, 13, 0]!
	buffer := unsafe { tos(&bytes[0], 4) }
	trimmed := buffer.trim_right('\r')
	copy := buffer.trim('')
	bytes[0] = 120
	assert trimmed.len == 3 && trimmed[0] == 97 && trimmed[1] == 0 && trimmed[2] == 98
	assert copy.len == 4 && copy[0] == 97
	assert unsafe { trimmed.str[3] } == 0
}

fn test_string_slices() {
	text := 'α::β::γ'
	assert text[..2] == 'α' && text[4..6] == 'β' && text[8..] == 'γ'
	assert text[..] == text && text[2..2] == '' && text[text.len..] == ''
	assert text[4..text.len] == 'β::γ'
	before, after, found := split_at_first(text, '::')
	assert found && before == 'α' && after == 'β::γ'
	original, rest, missing := split_at_first(text, 'z')
	assert !missing && original == text && rest == ''
}

fn test_clamped_string_slices() {
	text := 'αβγ'
	assert text#[-4..-2] == 'β' && text#[-2..] == 'γ'
	assert text#[..-2] == 'αβ' && text#[-20..30] == text
	assert text#[4..2] == '' && text#[10..] == '' && ''#[-1..].len == 0
	assert 'abc'#[-1] == `c`
}

fn split_fields(text string, sep string) []string {
	return text.split(sep)
}

fn test_string_split() {
	fields := split_fields('::a::β::::', '::')
	assert fields.len == 5
	assert fields[0] == '' && fields[1] == 'a' && fields[2] == 'β'
	assert fields[3] == '' && fields[4] == ''

	lines := '\na\n\n'.split('\n')
	assert lines.len == 4 && lines[0] == '' && lines[1] == 'a'
	assert lines[2] == '' && lines[3] == ''
	assert 'plain'.split('::')[0] == 'plain'
	assert 'aaaaa'.split('aa')[2] == 'a'
	assert ''.split(',').len == 1 && ''.split(',')[0] == ''
	assert ''.split('').len == 0

	chars := 'aé€😀'.split('')
	assert chars.len == 4 && chars[0] == 'a' && chars[1] == 'é'
	assert chars[2] == '€' && chars[3] == '😀'
	broken := '\xe0\x80z\xf0\x9f'.split('')
	assert broken.len == 5 && broken[2] == 'z'
	assert broken[0].len == 1 && broken[0][0] == u8(0xe0)
	assert broken[4].len == 1 && broken[4][0] == u8(0x9f)
}

fn join_fields(fields []string, sep string) string {
	return fields.join(sep)
}

fn test_string_join() {
	assert join_fields([]string{}, 'ignored') == ''
	assert join_fields(['only'], 'ignored') == 'only'
	assert join_fields(['', ''], '') == ''
	assert join_fields(['α', '', 'β', ''], '::') == 'α::::β::'
	assert join_fields(['a', 'β', 'c'], '') == 'aβc'
	assert join_fields('a\n\nβ\n'.split('\n'), '\n') == 'a\n\nβ\n'
	labels := ['skip', 'a', 'β', 'skip']
	assert labels[1..3].join('—') == 'a—β'
}

fn decode_runes(text string) []rune {
	return text.runes()
}

fn test_string_runes() {
	points := decode_runes('Aé€😀')
	assert points.len == 4 && points[0] == `A` && points[1] == `é`
	assert points[2] == `€` && points[3] == `😀`
	assert ''.runes().len == 0

	broken := '\xc0\xaf\xed\xa0\x80\xf4\x90\x80\x80\xf0\x9f'.runes()
	assert broken.len == 11
	for point in broken {
		assert point == `�`
	}
}

fn encode_runes(points []rune) string {
	return points.string()
}

fn test_runes_string() {
	assert encode_runes([]rune{}) == ''
	assert encode_runes([rune(`A`), rune(`é`), rune(`€`), rune(`😀`)]) == 'Aé€😀'
	assert encode_runes([rune(0xd800), rune(0xdfff), rune(0x110000), rune(0xffffffff)]) == '����'

	points := [rune(0x7f), rune(0x80), rune(0x7ff), rune(0x800), rune(0xffff), rune(0x10000),
		rune(0x10ffff)]
	encoded := encode_runes(points)
	assert encoded.len == 19
	decoded := encoded.runes()
	assert decoded.len == points.len
	for i, point in points {
		assert decoded[i] == point
	}
}

fn test_byte_predicates() {
	for code in 0 .. 256 {
		upper := code >= 65 && code <= 90
		lower := code >= 97 && code <= 122
		digit := code >= 48 && code <= 57
		byte := u8(code)
		assert byte.is_capital() == upper
		assert byte.is_letter() == (upper || lower)
		assert byte.is_alnum() == (upper || lower || digit)
		assert byte.is_space() == ((code >= 9 && code <= 13) || code == 32 || code == 133 || code == 160)
		assert byte.is_digit() == digit
		assert byte.is_hex_digit() == (digit || (code >= 65 && code <= 70) || (code >= 97 && code <= 102))
		assert byte.is_oct_digit() == (code >= 48 && code <= 55)
		assert byte.is_bin_digit() == (code == 48 || code == 49)
	}
}

fn test_byte_strings() {
	assert u8(0).str() == '0' && u8(255).str() == '255'
	assert u8(0).hex() == '00' && u8(15).hex() == '0f'
	assert u8(16).hex_full() == '10' && u8(255).hex_full() == 'ff'
	assert u8(97).ascii_str() == 'a' && u8(97).repeat(3) == 'aaa'
	assert u8(97).repeat(0) == '' && u8(97).repeat(-5) == ''
	assert u8(10).str_escaped() == '`\\n`' && u8(27).str_escaped() == '`\\e`'
	assert u8(127).str_escaped() == '0x7f' && u8(160).str_escaped() == '0xa0'
	assert u8(126).str_escaped() == '~'

	nul := u8(0).ascii_str()
	assert nul.len == 1 && nul[0] == 0
	raw := u8(0).repeat(3)
	assert raw.len == 3 && raw[2] == 0
	assert unsafe { raw.str[3] } == 0
	for code in 128 .. 256 {
		text := u8(code).ascii_str()
		assert text.len == 1 && text[0] == u8(code)
	}
}

fn make_owned_string() string {
	bytes := unsafe { malloc_noscan(4) }
	alias := bytes
	unsafe {
		C.memset(bytes, 65, 3)
		bytes[3] = 0
		text := bytes.vstring_with_len(3)
		assert text.str == bytes
		assert alias.vstring_with_len(3).str == bytes
		return text
	}
}

fn test_vstring_with_len() {
	assert make_owned_string() == 'AAA'
	assert unsafe { c'hello'.vstring_with_len(3) } == 'hel'
	assert unsafe { c'hello'.vstring_with_len(0) } == ''

	unsafe {
		bytes := malloc_noscan(4)
		C.memset(bytes, 66, 3)
		bytes[3] = 0
		copy := bytes.vstring_with_len(3).clone()
		C.free(bytes)
		assert copy == 'BBB'
	}
}

fn test_vstring_from_terminated_pointer() {
	assert unsafe { c'café'.vstring() } == 'café'
	unsafe {
		bytes := malloc_noscan(4)
		bytes[0] = `x`
		bytes[1] = `y`
		bytes[2] = 0
		bytes[3] = `z`
		text := bytes.vstring()
		assert text == 'xy' && text.str == bytes
		text.free()
	}
}
