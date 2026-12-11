@[has_globals]
module main

interface Context {}

struct ContextSlot {
	data ?Context
}

struct State {
	mut:
	count int
}

interface Counter {
	read() int
mut:
	increase(by int) !
}

fn (state &State) read() int {
	return state.count
}

fn (mut state State) increase(by int) ! {
	if by < 0 {
		return error('negative increment')
	}
	state.count += by
}

__global shared_state &State
__global shared_counter &Counter

fn retain_context(context Context) ContextSlot {
	return ContextSlot{data: context}
}

fn test_empty_interface() {
	slot := retain_context(42)
	value := slot.data or { panic('missing context') }
	assert value is int && value !is string
	assert (value as int) == 42
	text := Context('text')
	assert text is string && (text as string) == 'text'
	ref := retain_context(shared_state).data or { panic('missing state') }
	assert ref is State && ref is &State
	assert (ref as &State) == shared_state
	assert ContextSlot{}.data == none
}

fn context_reference[T](context Context) ?&T {
	if context is T {
		return context
	}
	return none
}

fn test_interface_narrowing() {
	state := &State{count: 42}
	context := Context(state)
	assert context is State && context.count == 42
	assert (context_reference[State](context) or { panic('missing context') }) == state
	assert context_reference[State](Context(7)) == none
	count := Context(40)
	assert count is int && count + 2 == 42
}

fn test_interface_methods() {
	mut state := State{count: 2}
	ref := unsafe { &state }
	mut counter := Counter(ref)
	copied := counter
	assert counter.read() == 2
	counter.increase(40) or { panic(err.msg()) }
	assert copied.read() == 42 && state.count == 42
	counter.increase(-1) or { assert err.msg() == 'negative increment' }
	assert counter.read() == 42
}

struct Samples {
	values []int
}

fn (sample Samples) read() int {
	return sample.values[0]
}

fn load_samples() !Reader {
	return Samples{values: [42]}
}

fn test_value_interface() {
	mut state := State{count: 2}
	mut counter := Counter(state)
	state.count = 8
	counter.increase(40) or { panic(err.msg()) }
	assert counter.read() == 42 && state.count == 8

	sample := load_samples() or { panic(err.msg()) }
	assert sample is Samples && sample.read() == 42
	assert (sample as Samples).values[0] == 42
}

fn make_counter(state &State) &Counter {
	return &Counter(state)
}

fn test_interface_reference() {
	mut state := &State{count: 2}
	mut counter := make_counter(state)
	assert counter.read() == 2
	counter.increase(40) or { panic(err.msg()) }
	assert state.count == 42
	unsafe { C.free(counter) }
}

fn test_global_interface_reference() {
	state := &State{count: 2}
	shared_counter = make_counter(state)
	shared_counter.increase(40) or { panic(err.msg()) }
	assert shared_counter.read() == 42
	assert state.count == 42
	unsafe { C.free(shared_counter) }
	shared_counter = unsafe { nil }
}

interface Reader {
	read() int
}

struct Device {}

@[unsafe]
fn (device &Device) read() int {
	return 7
}

fn test_unsafe_interface_method() {
	device := &Device{}
	value := Reader(device)
	assert unsafe { value.read() } == 7
}
interface ByteSource {
mut:
	read(mut buffer []u8) !int
}

struct FilledByte {
	value u8
}

fn (source &FilledByte) read(mut buffer []u8) !int {
	buffer[0] = source.value
	return 1
}

fn (mut source ByteSource) read_twice(mut buffer []u8) !int {
	first := source.read(mut buffer)!
	second := source.read(mut buffer)!
	return first + second
}

fn read_source(mut source ByteSource, mut buffer []u8) !int {
	return source.read(mut buffer)
}

fn test_read_only_receiver_implements_mutable_interface() {
	mut source := ByteSource(&FilledByte{value: 42})
	mut buffer := [u8(0)]
	count := source.read(mut buffer) or { panic(err.msg()) }
	assert count == 1 && buffer[0] == 42
	twice := source.read_twice(mut buffer) or { panic(err.msg()) }
	assert twice == 2 && buffer[0] == 42
	mut concrete := &FilledByte{value: 17}
	direct := read_source(mut concrete, mut buffer) or { panic(err.msg()) }
	assert direct == 1 && buffer[0] == 17
}

interface CounterOutput {
mut:
	add(int)
}

struct CountWriter {
mut:
	total int
}

fn (mut writer CountWriter) add(value int) {
	writer.total += value
}

fn write_value(mut output CounterOutput, value int) {
	output.add(value)
}

fn write_through(mut output CounterOutput) {
	value := 42
	label := 'amount ${value}'
	assert label == 'amount 42'
	write_value(mut output, value)
}

fn test_mutable_value_as_short_interface_argument() {
	mut writer := CountWriter{}
	write_through(mut writer)
	assert writer.total == 42
}
