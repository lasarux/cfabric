struct RuneField {
mut:
	value ?rune
}

fn update_rune(field &?rune, value rune, clear bool) ! {
	if clear {
		unsafe { *field = none }
		return
	}
	unsafe { *field = value }
}

fn read_rune(field &?rune) ?rune {
	return *field
}

fn clear_rune(field &?rune) {
	unsafe { *(field) = none }
}

fn test_pointer_to_option() ! {
	mut field := RuneField{}
	reference := unsafe { &field.value }
	assert read_rune(reference) == none
	update_rune(reference, `é`, false)!
	assert (field.value or { panic('missing rune') }) == `é`
	assert (read_rune(reference) or { panic('missing rune') }) == `é`

	update_rune(reference, `z`, true)!
	assert field.value == none
	update_rune(reference, `😀`, false)!
	assert (read_rune(reference) or { panic('missing rune') }) == `😀`
	clear_rune(reference)
	assert read_rune(reference) == none
}
