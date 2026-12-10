const preset = {
	'HOME': 'root'
	'TERM': 'dumb'
}

const replacement = {
	'TERM': 'xterm'
}

fn environment() map[string]string {
	return preset
}

fn replacement_environment() map[string]string {
	return replacement
}

fn clear_home(mut values map[string]string) {
	for key, mut value in values {
		if key == 'HOME' {
			value = ''
		}
	}
}

fn replace_environment(mut values map[string]string) {
	values = replacement_environment()
}

fn clear_environment(mut values map[string]string) {
	values = map[string]string{}
}

fn test_mutable_map_parameters() {
	mut values := environment()
	clear_home(mut values)
	assert values['HOME'] == '' && values['TERM'] == 'dumb'
	assert preset['HOME'] == 'root'

	replace_environment(mut values)
	assert values.len == 1 && values['TERM'] == 'xterm'
	mut seen := 0
	for key, value in values {
		assert key == 'TERM' && value == 'xterm'
		seen++
	}
	assert seen == 1
	clear_environment(mut values)
	assert values.len == 0
}

fn test_mutable_array_iteration() {
	mut values := [f64(1.25), 2.5]
	for index, mut value in values {
		value += f64(index) + 1.0
	}
	assert values[0] == 2.25 && values[1] == 4.5
}
