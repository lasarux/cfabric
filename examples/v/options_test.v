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

fn test_multiline_named_options() {
	actual := delimiter(
		delim: u8(42)
		separator: u8(0)
	)
	assert actual == 42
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

struct AvailableCode {
	value int
}

fn select_code(code &AvailableCode, enabled bool) ?&AvailableCode {
	return if enabled { code } else { none }
}

fn select_number(mode int) ?i64 {
	return (match mode {
		0 { none }
		1 { i64(4_294_967_296) }
		else { if mode > 1 { i64(42) } else { none } }
	})
}

fn test_optional_branch_values() {
	code := &AvailableCode{value: 42}
	assert (select_code(code, true) or { panic('missing code') }).value == 42
	assert select_code(code, false) == none
	assert select_number(0) == none
	assert (select_number(1) or { i64(0) }) == i64(4_294_967_296)
	assert (select_number(2) or { i64(0) }) == i64(42)
	assert select_number(-1) == none
}

fn lookup_text(data []string, index int) string {
	return data[index] or { 'missing' }
}

fn test_optional_collection_indices() {
	data := ['clock']
	assert lookup_text(data, 0) == 'clock'
	assert lookup_text(data, -1) == 'missing'
	assert lookup_text(data, 1) == 'missing'
	if value := data[1] {
		panic(value)
	}
	if value := data[0] {
		assert value == 'clock'
	} else {
		assert false
	}
	optional := [?int(none), ?int(5)]
	assert (optional[0] or { 9 }) == 9
	assert (optional[1] or { 9 }) == 5
	assert (optional[2] or { 9 }) == 9
	assert ('ab'[5] or { u8(0) }) == 0
}
