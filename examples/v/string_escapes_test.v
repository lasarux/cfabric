const tty_mouse_drag = '\x1b[?1002h'
const tty_setup = '\x1B[?1049h' + tty_mouse_drag
const nul_rune = `\0`

fn test_hexadecimal_string_escapes() {
	assert tty_mouse_drag[0] == 27 && tty_mouse_drag.len == 8
	assert tty_setup[0] == 27 && tty_setup[8] == 27
	assert '\x41\x42\x43' == 'ABC'
	name := 'up'
	text := '\x1b${name}\x1b'
	assert text.len == 4 && text[0] == 27 && text[3] == 27
}

fn test_escape_marker() {
	text := '\e[31m^\e[0m'
	assert text == '\\e[31m^\\e[0m'
	assert text[0] == 92 && text[1] == 101
	marker := unsafe { &u8(c'\e') }
	assert unsafe { marker[0] } == 27
	assert `\e` == `\x1b`
}

fn test_unicode_string_escapes() {
	bom := '\uFEFF'
	assert bom.len == 3 && bom[0] == 239 && bom[1] == 187 && bom[2] == 191
	assert '\u00e9\U0001f642' == 'é🙂'
	name := 'clock'
	assert '\u00e9${name}\U0001f642' == 'éclock🙂'
}

fn test_embedded_nul_in_string_literals() {
	text := 'a\x00b'
	assert text.len == 3 && text[1] == 0 && text[2] == u8(`b`)
	assert text.contains('\u0000')
	assert (text.index('\x00b') or { -1 }) == 1
	assert (text.last_index('\x00') or { -1 }) == 1
	assert text.starts_with('a\x00') && text.ends_with('\x00b')
	assert !'a'.starts_with('a\x00') && !'ab'.contains('\x00')
	assert !'a'.contains('a\x00') && !text.contains('a\x00c')
	assert 'a' < text && text < 'a\x00c' && text != 'a\x00c'
	assert (''.index('') or { -1 }) == 0
}

fn code_point(value u64) rune {
	return rune(value)
}

fn test_rune_from_unsigned_value() {
	assert code_point(u64(0xFEFF)) == `\uFEFF`
	assert code_point(u64(0x100000041)) == `A`
}

fn test_octal_rune_escapes() {
	assert nul_rune == 0
	assert `\0` == `\000` && `\0` == `\x00`
	assert `\1` == 1 && `\7` == 7
	assert `\012` == 10 && `\141` == `a`
}

fn matched_quote(text string) rune {
	mut found := `\0`
	for i := 0; i < text.len; i++ {
		character := rune(text[i])
		match character {
			`"`, `'` {
				found = character
			}
			else {}
		}
	}
	return found
}

fn test_runes_in_match() {
	assert matched_quote('abc') == `\0`
	assert matched_quote('a"b') == `"`
	assert matched_quote("a'b") == `'`
}

fn is_arg_space(byte u8) bool {
	return byte in [` `, `\t`, `\r`, `\n`]
}

fn test_bytes_and_runes() {
	text := 'a\t '
	assert !is_arg_space(text[0])
	assert is_arg_space(text[1]) && is_arg_space(text[2])
	assert text[1] == `\t` && ` ` == text[2]
	assert is_arg_space(`\n`)
}

fn key_matches(key int, code rune) bool {
	return key == code && code == key
}

fn key_before(key int, code rune) bool {
	return key < code && code > key
}

fn test_compare_signed_integer_and_rune() {
	assert key_matches(115, `s`)
	assert key_before(-1, `s`)
	assert key_before(2147483647, code_point(u64(0x80000000)))
	assert !key_matches(-1, code_point(u64(0xffffffff)))
}

fn missing_rune() rune {
	return -1
}

fn test_rune_sentinel() {
	missing := missing_rune()
	assert missing == -1 && -1 == missing
	assert !(missing < 0) && missing != -2
	assert !key_matches(-1, missing)
	assert match missing {
		-1 { true }
		else { false }
	}
}

fn is_control_key(key rune) bool {
	return key !in [8, 9, 10, 13]
}

fn rune_in_ints(code rune, keys []int) bool {
	return code in keys
}

fn int_in_runes(key int, code rune) bool {
	return key in [code]
}

fn test_rune_integer_membership() {
	assert !is_control_key(`\t`)
	assert is_control_key(`a`)
	assert rune_in_ints(`a`, [97])
	assert !rune_in_ints(code_point(u64(0xffffffff)), [-1])
	assert !int_in_runes(-1, code_point(u64(0xffffffff)))
}

const raw_symbols = {'rs': r'\', 'ti': '~'}

fn test_raw_string_literals() {
	assert raw_symbols['rs'] == '\\'
	assert r"\n" == '\\n'
	assert r'${missing}' == '$' + '{missing}'
	assert r'\'.len == 1
}
