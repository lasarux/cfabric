struct Counter {
	value int
}

@[unsafe]
fn next[T]() u64 {
	mut static value := u64(5)
	value++
	pointer := &value
	return *pointer
}

@[unsafe]
fn remember() &Counter {
	mut static cached := &Counter(nil)
	if cached == nil {
		cached = &Counter{value: 42}
	}
	return cached
}

fn test_static_local_storage() {
	unsafe {
		assert next[int]() == 6
		assert next[int]() == 7
		assert next[string]() == 6
		first := remember()
		second := remember()
		assert voidptr(first) == voidptr(second)
		assert first.value == 42
	}
}
