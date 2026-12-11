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
	missing := if value := guard_values['missing'] { value } else { -1 }
	assert missing == -1
	if value := guard_values['zero'] {
		assert value == 0
	} else {
		assert false
	}
	if value := guard_values['answer'] {
		assert value == 42
	} else {
		assert false
	}
}

struct Gauge {
	level int
}

struct Meter {
	reading ?&Gauge
}

fn test_option_member_guards() {
	meter := Meter{reading: &Gauge{level: 42}}
	empty := Meter{}
	assert meter.reading != none && meter.reading.level == 42
	// This disjunction also covers the reference C backend issue in UPSTREAM.md.
	assert empty.reading == none || empty.reading.level == 42
	if empty.reading != none {
		assert empty.reading.level == 0
		assert false
	}
	other := Meter{reading: &Gauge{level: 42}}
	if other.reading == none {
		assert false
	} else {
		assert other.reading.level == 42
	}
	meters := [&Meter{reading: &Gauge{level: 42}}, &Meter{}]
	assert meters.any(it.reading != none && it.reading.level == 42)
}

struct Panel {
mut:
	reading ?&Reading
}

fn (mut reading Reading) set_value(value int) bool {
	reading.value = value
	return true
}

fn update_reading(mut panel Panel, value int) bool {
	return panel.reading != none && panel.reading.set_value(value)
}

fn test_mutable_option_member_guard() {
	mut panel := Panel{reading: &Reading{value: 7}}
	mut empty := Panel{}
	assert update_reading(mut panel, 42)
	assert panel.reading != none && panel.reading.value == 42
	assert !update_reading(mut empty, 19)
}

fn test_bind_checked_option_values() {
	panel := Panel{reading: &Reading{value: 42}}
	reading := panel.reading
	other := option(true)
	if reading != none && other != none {
		first, second := reading, other
		assert first.value == 42 && second.value == 7
	} else {
		assert false
	}
}

fn reads_value(reading &Reading, value int) bool {
	return reading.value == value
}

fn test_pass_checked_option_payload() {
	panel := Panel{reading: &Reading{value: 42}}
	empty := Panel{}
	assert panel.reading != none && reads_value(panel.reading, 42)
	assert !(empty.reading != none && reads_value(empty.reading, 42))
}

fn test_assign_checked_option_member() {
	mut panel := Panel{reading: &Reading{value: 7}}
	if panel.reading != none {
		panel.reading.value = panel.reading.value + 35
	}
	assert panel.reading != none && panel.reading.value == 42
}
