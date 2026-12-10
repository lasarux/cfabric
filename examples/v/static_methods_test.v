struct Counter {
	value int
}

fn Counter.new(value int) Counter {
	return Counter{value: value}
}

fn (c Counter) new() int {
	return c.value
}

fn (c Counter) in(minimum int, maximum int) bool {
	return c.value >= minimum && c.value <= maximum
}

fn Counter.as() Counter {
	return Counter.new(5)
}

fn Counter.init() int {
	return 42
}

const initial = Counter.new(7)
const preset = Counter.as()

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
	assert initial.in(4, 8)
	assert preset.value == 5 && preset.value in [3, 5, 7]
	assert Counter.init() == 42
	get_number := Counter.init
	assert get_number() == 42
	assert Box.new[int](4).value == 4
	assert Box.new[string]('ready').value == 'ready'
	assert int(Mode.idle) == 0
	assert Mode.idle() == 21
}
