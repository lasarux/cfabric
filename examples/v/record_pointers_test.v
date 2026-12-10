@[has_globals]
module main

__global head &Link
__global active_link = ?&Link(none)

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

fn (link &Link) tail() &Link {
	return link.next
}

fn (link Link) terminal() bool {
	return link.next == unsafe { nil }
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

fn test_global_optional_pointer() {
	assert active_link == none
	mut link := Link{}
	reference := unsafe { &link }
	active_link = reference
	saved := active_link
	active_link = none
	assert (saved or { panic('missing link') }) == reference
	if current := saved {
		assert current.tail() == unsafe { nil }
		assert current.terminal()
		assert current.next == unsafe { nil }
	} else {
		assert false
	}
	assert active_link == none
}
