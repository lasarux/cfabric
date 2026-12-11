struct WalkEntry {
	err ?IError
}

struct CloseState {
mut:
	failure IError = none @[json: '-']
}

const error_code_not_set = int(-1)

@[params]
struct SystemError {
	code int = error_code_not_set
}

fn system_code(failure SystemError) int {
	return failure.code
}

const separator = `é`

@[params]
struct LineOptions {
	delim u8 = `\n`
	separator u8 = separator
}

fn delimiter(options LineOptions) u8 {
	return options.delim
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

fn test_absent_error() {
	mut state := CloseState{}
	assert state.failure == none && state.failure.msg() == '' && state.failure.code() == 0
	state.failure = error('closed')
	assert state.failure != none && state.failure.msg() == 'closed'
	state.failure = none
	assert none == state.failure
}

fn test_option_propagation() {
	assert (next(41) or { 0 }) == 42
	assert (next(-1) or { 7 }) == 7
	assert (checked(0) or { 7 }) == 0
}

fn test_discarded_option_fallback() {
	checked(-1) or {}
	checked(-1) or { 42 }
	checked(7) or { assert false }
}

fn test_explicit_option_values() {
	missing := ?bool(none)
	present := ?bool(false)
	assert missing == none && present != none
	assert !(present or { true })
	assert (?i64(9223372036854775807) or { i64(0) }) == max_i64
}

fn test_named_field_default() {
	assert system_code() == -1
	assert system_code(code: 0) == 0
}

fn test_rune_field_defaults() {
	assert delimiter() == 10
	assert delimiter(delim: 0) == 0
	assert LineOptions{}.separator == 233
}
