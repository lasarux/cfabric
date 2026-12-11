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

struct Counter {
mut:
	value int
}

struct OptionalCounter {
	counter ?&Counter
}

fn (mut counter Counter) increment() {
	counter.value++
}

fn increment_through_reference(counter &Counter) {
	counter.increment()
}

fn test_mutable_method_on_record_reference() {
	counter := &Counter{}
	container := OptionalCounter{ counter: counter }
	reference := container.counter or { panic('missing counter') }
	reference.increment()
	increment_through_reference(reference)
	assert counter.value == 2
}
