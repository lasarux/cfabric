@[has_globals]
module main

__global head &Link

struct Link {
mut:
	next &Link = unsafe { nil }
}

struct LinkOf[T] {
	value T
	next  &LinkOf[T] = unsafe { nil }
}

fn forward(link &Link) &Link {
	return link
}

fn make_link[T](value T) LinkOf[T] {
	return LinkOf[T]{ value: value }
}

fn test_record_pointer_types() {
	assert head == unsafe { nil }
	assert forward(head) == unsafe { nil }
	assert Link{}.next == unsafe { nil }
	generic := make_link[int](7)
	assert generic.value == 7 && generic.next == unsafe { nil }
}
