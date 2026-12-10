@[has_globals]
module main

interface Context {}

struct ContextSlot {
	data ?Context
}

struct State {
	count int
}

__global shared_state &State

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
