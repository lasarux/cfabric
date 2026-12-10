struct C.timespec {
pub mut:
	tv_sec  i64
	tv_nsec i64
}

fn C.clock_gettime(i32, &C.timespec) i32

fn read_clock(clock_id i32) C.timespec {
	mut stamp := C.timespec{}
	unsafe {
		assert C.clock_gettime(clock_id, &stamp) == 0
	}
	return stamp
}

fn main() {
	monotonic := read_clock(C.CLOCK_MONOTONIC)
	realtime := read_clock(C.CLOCK_REALTIME)
	assert monotonic.tv_sec >= i64(0)
	assert monotonic.tv_nsec >= i64(0) && monotonic.tv_nsec < i64(1_000_000_000)
	assert realtime.tv_sec > i64(0)
	assert realtime.tv_nsec >= i64(0) && realtime.tv_nsec < i64(1_000_000_000)
}
