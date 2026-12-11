fn pieces(found bool) (string, string, bool) {
	if found {
		return 'one', 'two', true
	}
	return 'one', '', false
}

fn forward_pieces(found bool) (string, string, bool) {
	return pieces(found)
}

fn find_span(found bool) ?(int, int) {
	if !found {
		return none
	}
	return 2, 4
}

fn count_args() !(int, []string) {
	return 2, ['desktop', 'help']
}

fn test_multiple_returns() {
	left, mut right, found := forward_pieces(true)
	assert left == 'one' && right == 'two' && found
	_, right, _ = pieces(false)
	assert right == ''
	start, end := find_span(true) or { panic('missing span') }
	assert start == 2 && end == 4
	assert find_span(false) == none
	count, args := count_args() or { panic(err.msg()) }
	assert count == args.len && args[1] == 'help'
}

fn test_tuple_if_guards() {
	if start, end := find_span(true) {
		assert start == 2 && end == 4
	} else {
		assert false
	}
	assert (if start, _ := find_span(false) { start } else { -1 }) == -1
	if count, args := count_args() {
		assert count == args.len && args[1] == 'help'
	} else {
		panic(err.msg())
	}
}

fn missing_args() !(int, []string) {
	return error('missing arguments')
}

fn test_tuple_fallback_values() {
	fallback := 9
	start, end := find_span(false) or { fallback, 12 }
	assert start == 9 && end == 12
	count, args := missing_args() or {
		first, second := 'desktop', err.msg()
		2, [first, second]
	}
	assert count == args.len && args[1] == 'missing arguments'
}
