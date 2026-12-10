const tty_mouse_drag = '\x1b[?1002h'
const tty_setup = '\x1B[?1049h' + tty_mouse_drag

fn test_hexadecimal_string_escapes() {
	assert tty_mouse_drag[0] == 27 && tty_mouse_drag.len == 8
	assert tty_setup[0] == 27 && tty_setup[8] == 27
	assert '\x41\x42\x43' == 'ABC'
	name := 'up'
	text := '\x1b${name}\x1b'
	assert text.len == 4 && text[0] == 27 && text[3] == 27
}
