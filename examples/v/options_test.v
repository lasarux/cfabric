struct WalkEntry {
	err ?IError
}

fn checked(value int) ?int {
	if value < 0 {
		return none
	}
	return value
}

fn next(value int) ?int {
	present := checked(value)?
	return present + 1
}

fn test_optional_error_field() {
	assert WalkEntry{}.err == none
	entry := WalkEntry{ err: error('directory unavailable') }
	assert entry.err != none
	failure := entry.err or { panic('missing error') }
	assert failure.msg() == 'directory unavailable'
}

fn test_option_propagation() {
	assert (next(41) or { 0 }) == 42
	assert (next(-1) or { 7 }) == 7
	assert (checked(0) or { 7 }) == 0
}
