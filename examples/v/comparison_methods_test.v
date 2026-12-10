struct Moment {
	group int
	tick  i64
}

fn (left Moment) == (right Moment) bool {
	return left.group == right.group && left.tick == right.tick
}

fn (left Moment) < (right Moment) bool {
	return left.group == right.group && left.tick < right.tick
}

struct Calls {
mut:
	sequence int
}

fn moment(mut calls Calls) Moment {
	calls.sequence++
	return Moment{tick: calls.sequence}
}

fn test_comparison_methods() {
	early := Moment{tick: 10}
	same := Moment{tick: 10}
	late := Moment{tick: 20}
	other := Moment{group: 1, tick: 20}

	assert early == same && early != late
	assert early < late && late > early
	assert early <= same && early >= same
	assert early <= late && late >= early
	assert !(late <= early) && !(early >= late)
	assert late != other && !(late < other) && !(late > other)
	assert late <= other && late >= other

	mut calls := Calls{}
	assert moment(mut calls) <= moment(mut calls)
	assert calls.sequence == 2

	early_ref := unsafe { &early }
	same_ref := unsafe { &same }
	assert early_ref == same_ref
}

struct Ticket {
	number int
}

struct TicketSlot {
	item &Ticket = unsafe { nil }
}

fn (left &Ticket) == (right &Ticket) bool {
	return left.number == right.number
}

fn (left &Ticket) < (right &Ticket) bool {
	return left.number < right.number
}

fn test_reference_comparison_methods() {
	first := Ticket{number: 1}
	duplicate := Ticket{number: 1}
	next := Ticket{number: 2}
	left := unsafe { &first }
	right := unsafe { &duplicate }
	later := unsafe { &next }

	assert left != voidptr(right)
	assert voidptr(left) != right
	assert left == right && first == right && left == duplicate
	assert left != later && left != unsafe { nil }
	missing := TicketSlot{}.item
	assert missing != left && left != missing && missing == missing
	assert left < later && later > right && left <= right && right >= left
	assert !(later <= left) && !(right >= later)
	assert first < next
}

struct Handle {
	kind int
}

fn (left &Handle) == (right &Handle) bool {
	return voidptr(left) == voidptr(right)
}

fn (left &Handle) same_as(right &Handle) bool {
	return left == right
}

fn same_handle(left ?&Handle, right ?&Handle) bool {
	first := left or { return right == none }
	second := right or { return false }
	return first == second
}

fn test_reference_identity() {
	mut first := Handle{kind: 7}
	second := Handle{kind: 7}
	left := unsafe { &first }
	right := unsafe { &second }
	assert first == first && left.same_as(left) && left != right
	assert same_handle(left, left) && !same_handle(left, right)
	assert same_handle(none, none) && !same_handle(left, none) && !same_handle(none, right)
}
