struct Metadata {
	version string
}

fn metadata(available bool) !Metadata {
	if !available {
		return error('metadata unavailable')
	}
	return Metadata{ version: '1.2.3' }
}

const bundled = metadata(true) or { Metadata{ version: 'unknown' } }
const signed_magnitude = u64(1) << 63

fn test_result_values() ! {
	assert bundled.version == metadata(true)!.version
	fallback := metadata(false) or { Metadata{ version: err.msg() } }
	assert fallback.version == 'metadata unavailable'
	assert signed_magnitude > u64(9_223_372_036_854_775_807)
}

fn optional_metadata(available bool) ?Metadata {
	return metadata(available) or {
		assert err.msg() == 'metadata unavailable'
		none
	}
}

fn optional_version(available bool) ?string {
	return (metadata(available) or { Metadata{ version: 'unknown' } }).version
}

fn test_result_fallback_in_option_context() {
	assert optional_metadata(false) == none
	assert (optional_metadata(true) or { panic('missing metadata') }).version == '1.2.3'
	assert (optional_version(false) or { panic('missing version') }) == 'unknown'
}

fn test_discarded_result_fallback() {
	metadata(false) or {}
	metadata(false) or { assert err.msg() == 'metadata unavailable' }
	metadata(true) or { assert false }
}

struct LoadTracker {
mut:
	failures int
}

fn (mut tracker LoadTracker) note_failure() int {
	tracker.failures++
	return tracker.failures
}

fn load_version(mut tracker LoadTracker, available bool) string {
	info := metadata(available) or {
		tracker.note_failure()
		return 'unknown'
	}
	return info.version
}

fn test_method_statement_in_fallback() {
	mut tracker := LoadTracker{}
	assert load_version(mut tracker, true) == '1.2.3'
	assert load_version(mut tracker, false) == 'unknown'
	assert tracker.failures == 1
}

fn load_paths(available bool) ![]string {
	if !available { return error('paths unavailable') }
	return ['notes.txt']
}

fn test_array_fallback_after_call() {
	mut tracker := LoadTracker{}
	paths := load_paths(false) or {
		tracker.note_failure()
		[]string{}
	}
	assert paths.len == 0 && tracker.failures == 1
	loaded := load_paths(true) or {
		tracker.note_failure()
		[]string{}
	}
	assert loaded == ['notes.txt'] && tracker.failures == 1
}

struct EndOfInput {
	Error
}

struct ParseFailure {
	line int
}

fn (failure ParseFailure) msg() string {
	return 'invalid line'
}

fn (failure ParseFailure) code() int {
	return failure.line
}

fn parse_line(line int) !string {
	if line == 0 {
		return EndOfInput{}
	}
	if line < 0 {
		return error_with_code('invalid position', 22)
	}
	return ParseFailure{line: line}
}

fn forward_line(line int) !string {
	return parse_line(line)!
}

fn test_typed_errors() {
	_ = forward_line(0) or {
		assert err is EndOfInput
		assert err !is ParseFailure
		assert err.msg() == '' && err.code() == 0
		''
	}
	_ = forward_line(7) or {
		assert '${err}' == 'invalid line; code: 7'
		assert err is ParseFailure
		assert err.code() == 7 && err.msg() == 'invalid line'
		details := err as ParseFailure
		assert details.line == 7
		''
	}
	_ = forward_line(-1) or {
		assert err !is EndOfInput
		assert err.code() == 22 && err.msg() == 'invalid position'
		assert err.str() == 'invalid position; code: 22'
		''
	}
}

fn test_error_interpolation() {
	plain := error('parse failed')
	negative := error_with_code('invalid position', -1)
	assert 'error: ${plain}' == 'error: parse failed'
	assert '${negative}' == 'invalid position'
}
