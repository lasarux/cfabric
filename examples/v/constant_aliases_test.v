const nanosecond = Duration(1)
const microsecond = Duration(1000 * nanosecond)
const adjusted = Duration(-2000 + i64(microsecond))
const infinite = Duration(i64(9_223_372_036_854_775_807))
const samples = [Duration(12), adjusted]!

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
