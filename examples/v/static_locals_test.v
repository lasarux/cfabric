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

struct CacheEntry {
	increment int = 2
mut:
	visits int
}

struct Cache {
mut:
	entry CacheEntry
}

fn (mut cache Cache) visit() {
	cache.entry.visits += cache.entry.increment
}

@[unsafe]
fn visit_cache[T]() &Cache {
	mut static cache := Cache{entry: CacheEntry{visits: 1}}
	cache.visit()
	return &cache
}

fn test_static_struct_storage() {
	unsafe {
		first := visit_cache[int]()
		assert first.entry.visits == 3
		second := visit_cache[int]()
		assert first == second && second.entry.visits == 5
		other := visit_cache[string]()
		assert first != other && other.entry.visits == 3
	}
}
