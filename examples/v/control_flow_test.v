fn main() {
	assert false, 'a test run should use the test entry point'
}

$if x64 {
	fn target_bits() int {
		return 64
	}
} $else {
	fn target_bits() int {
		return 32
	}
}

fn test_comptime_branches() {
	bits := $if test && (arm64 || amd64) {
		target_bits()
	} $else $if x32 {
		32
	} $else {
		0
	}
	assert bits == 64
	$if posix {
		assert !($if windows { true } $else { false })
	} $else {
		assert $if windows { true } $else { false }
	}
}

fn test_if_and_match() {
	x := 4
	label := if x < 0 {
		'negative'
	} else if x == 0 {
		'zero'
	} else {
		match x {
			1, 2 { 'small' }
			3...5 { 'middle' }
			else { 'large' }
		}
	}
	assert label == 'middle'

	mut change := false
	_ = false && match true {
		true {
			change = true
			true
		}
		false { false }
	}
	assert !change
	assert classify(12) == 'number'
	assert classify(-12) == 'negative'
	assert checked_nonnegative(42) == 42
}

fn checked_nonnegative(value int) int {
	return if value < 0 {
		panic('expected a nonnegative value')
	} else {
		value
	}
}

struct CountIterator {
mut:
	next_value int
}

fn (mut iterator CountIterator) next() ?int {
	if iterator.next_value == 5 {
		return none
	}
	iterator.next_value++
	return iterator.next_value
}

fn test_iterator_loops() {
	source := CountIterator{}
	mut total := 0
	for i, value in source {
		assert i == value - 1
		if i == 1 {
			continue
		}
		if value == 4 {
			break
		}
		total += value
	}
	assert total == 4 && source.next_value == 0
	mut count := 0
	for _ in source {
		count++
	}
	assert count == 5
}

fn test_integer_range_types() {
	mut count := 0
	for image in u32(4_294_967_293) .. u32(4_294_967_295) {
		assert image > u32(4_294_967_292)
		count++
	}
	assert count == 2
	mut sum := 0
	for value in u8(1) .. 4 {
		sum += int(value)
	}
	assert sum == 6
	for _ in i64(0) .. -1 {
		assert false
	}
}

fn skipped_range_bound() int {
	panic('the upper bound should be skipped')
}

fn test_range_membership() {
	assert 1 in 1 .. 4
	assert 4 !in 1 .. 4
	assert 0 !in 1 .. skipped_range_bound()
	assert f32(1.5) in f32(1) .. f32(2)
	assert u32(4_294_967_293) in i64(4_294_967_292) .. u32(4_294_967_295)
}

fn test_for_initializer_with_unsafe_block() {
	mut count := 0
	for index := unsafe { 1 }; index < 3; index++ {
		count += index
	}
	assert count == 3
}

fn json_token(byte u8) int {
	return match byte {
		`"` { 1 }
		`-`, `0`...`9` { 2 }
		else { 0 }
	}
}

fn test_integer_match_patterns() {
	assert json_token('"0-9:'[0]) == 1
	assert json_token('"0-9:'[1]) == 2
	assert json_token('"0-9:'[2]) == 2
	assert json_token('"0-9:'[3]) == 2
	assert json_token('"0-9:'[4]) == 0

	zero := u8(0)
	assert match zero {
		256, `😀` { false }
		else { true }
	}
	assert match zero {
		`😀`...`😂` { false }
		else { true }
	}
	face := `😁`
	assert match face {
		`😀`...`😂` { true }
		else { false }
	}
	large := i64(2147483650)
	assert match large {
		i64(2147483648)...i64(2147483658) { true }
		else { false }
	}
	max := u64(0xffffffffffffffff)
	assert match max {
		-1 { false }
		else { true }
	}
}

fn classify(value int) string {
	label := if value < 0 {
		return 'negative'
	} else {
		'number'
	}
	return label
}

fn branch_hint_condition(mut calls []int, value bool) bool {
	calls[0]++
	return value
}

fn test_branch_hints() {
	mut calls := [0]
	assert _likely_(branch_hint_condition(mut calls, true))
	assert !_unlikely_(branch_hint_condition(mut calls, false))
	assert calls[0] == 2
}

fn test_loops() {
	mut sum := 0
	mut steps := 0
	outer: for a, b := 0, 4; a < 4; a++, b-- {
		for {
			steps++
			if a == 3 {
				break outer
			}
			sum += a + b
			continue outer
		}
	}
	assert steps == 4
	assert sum == 12

	mut ticks := 0
	for checked_nonnegative(ticks); ticks < 3; ticks++, checked_nonnegative(ticks) {
		continue
	}
	assert ticks == 3

	mut count := 0
	for count < 10 {
		count++
		if count % 2 == 0 {
			continue
		}
		sum++
	}
	assert sum == 17

	for i in -1 .. 2 {
		sum += i
	}
	for index, value in [2, -3, 5] {
		sum += index * value
	}
	for value in 'AB' {
		sum += int(value)
	}
	assert sum == 155
	assert 5 in [2, -3, 5]
	assert 9 !in [2, -3, 5]
}

fn test_simultaneous_assignment_and_goto() {
	mut a := 0
	mut b := 1
	for i := 0; i < 6; i++ {
		a, b = b, a + b
	}
	assert a == 8
	assert b == 13

	again:
	a++
	if a < 11 {
		unsafe {
			goto again
		}
	}
	unsafe {
		goto done
	}
	assert false
	return
	done:
	assert a == 11
}

fn test_defer() {
	mut trace := 0
	defer { assert trace == 2211 }
	for i in 0 .. 2 {
		defer { assert i < 2 }
		defer(fn) {
			assert i == 2
			trace = trace * 10 + 1
		}
		defer(fn) {
			trace = trace * 10 + 2
		}
		continue
	}
	assert trace == 0
	assert returned_before_cleanup() == 5
}

fn returned_before_cleanup() int {
	mut value := 5
	defer { assert value == 12 }
	for {
		defer { value += 2 }
		defer(fn) { value += 5 }
		return value
	}
}
