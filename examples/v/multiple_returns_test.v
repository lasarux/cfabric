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

fn select_span(large bool) (i64, int) {
	return if large { 4_294_967_296, 2 } else { i64(1), 5 }
}

fn test_tuple_branch_values() {
	start, length := select_span(true)
	assert start == i64(4_294_967_296) && length == 2
	small, small_len := select_span(false)
	assert small == i64(1) && small_len == 5

	flag := false
	value, label := if flag { 4, 'four' } else { 5, 'five' }
	assert value == 5 && label == 'five'
	code, description := match value {
		5 { 200, 'ok' }
		else { 404, 'missing' }
	}
	assert code == 200 && description == 'ok'
}
