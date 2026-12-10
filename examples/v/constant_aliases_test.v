const nanosecond = Duration(1)
const microsecond = Duration(1000 * nanosecond)
const adjusted = Duration(-2000 + i64(microsecond))
const infinite = Duration(i64(9_223_372_036_854_775_807))
const samples = [Duration(12), adjusted]!
const truth = int(true)
const falsity = f64(false)

type Duration = i64

fn nanoseconds(duration Duration) i64 {
	return i64(duration)
}

fn test_numeric_alias_constants() {
	assert nanoseconds(nanosecond) == i64(1)
	assert nanoseconds(microsecond) == i64(1000)
	assert nanoseconds(adjusted) == i64(-1000)
	assert nanoseconds(infinite) == i64(9_223_372_036_854_775_807)
	assert nanoseconds(samples[0]) == i64(12) && nanoseconds(samples[1]) == i64(-1000)
}

fn score(b bool) int {
	return int(b) + int(!b) * 2
}

fn test_boolean_numeric_casts() {
	assert truth == 1
	assert falsity == 0.0
	assert score(true) == 1 && score(false) == 2
	mut count := 0
	for byte in '[{},true,false]' {
		count += int(byte == `,`) + int(byte == `:`) + int((byte | 0x20) == `{`)
	}
	assert count == 4
	assert u8(count == 4) == u8(1)
	assert f64(count == 5) == 0.0
}
