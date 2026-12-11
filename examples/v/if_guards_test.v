struct Reading {
mut:
	value int
}

fn option(available bool) ?Reading {
	if !available {
		return none
	}
	return Reading{value: 7}
}

fn result(available bool) !int {
	if !available {
		return error('unavailable')
	}
	return 42
}

fn update() ! {
	return
}

fn test_option_guard() {
	if missing := option(false) {
		assert missing.value == 0
		assert false
	} else if mut reading := option(true) {
		reading.value += 1
		assert reading.value == 8
	} else {
		assert false
	}
	selected := if reading := option(false) { reading.value } else { -1 }
	assert selected == -1
}

fn test_result_guard() {
	success := if value := result(true) { value } else { -1 }
	assert success == 42
	if value := result(false) {
		assert value == 0
		assert false
	} else {
		assert err.msg() == 'unavailable'
	}
	if _ := update() {
		assert true
	} else {
		assert false
	}
}

const guard_values = {'zero': 0, 'answer': 42}

fn test_map_guard() {
	values := guard_values
	missing := if value := values['missing'] { value } else { -1 }
	assert missing == -1
	if value := values['zero'] {
		assert value == 0
	} else {
		assert false
	}
	if value := values['answer'] {
		assert value == 42
	} else {
		assert false
	}
}
