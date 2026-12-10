struct Counter {
	value int
}

fn Counter.new(value int) Counter {
	return Counter{value: value}
}

fn (c Counter) new() int {
	return c.value
}

fn Counter.init() int {
	return 42
}

const initial = Counter.new(7)

struct Box[T] {
	value T
}

fn Box.new[T](value T) Box[T] {
	return Box[T]{value: value}
}

enum Mode {
	idle
}

fn Mode.idle() int {
	return 21
}

fn test_static_methods() {
	assert Counter.new(3).value == 3
	assert initial.new() == 7
	assert Counter.init() == 42
	get_number := Counter.init
	assert get_number() == 42
	assert Box.new[int](4).value == 4
	assert Box.new[string]('ready').value == 'ready'
	assert int(Mode.idle) == 0
	assert Mode.idle() == 21
}
