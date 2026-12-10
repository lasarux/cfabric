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
}
