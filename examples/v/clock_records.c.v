#include <sys/time.h>
#include <time.h>

$if macos {
	#include <mach/mach_time.h>
}

struct C.timespec {
pub mut:
	tv_sec  i64
	tv_nsec i64
}

struct C.tm {
pub mut:
	tm_year i32
	tm_mon  i32
	tm_mday i32
	tm_wday i32
	tm_yday i32
}

$if macos {
	struct C.timeval {
		tv_sec  i64
		tv_usec int
	}
} $else {
	struct C.timeval {
		tv_sec  i64
		tv_usec i64
	}
}

fn C.clock_gettime(i32, &C.timespec) i32
fn C.timegm(&C.tm) i64
fn C.gettimeofday(&C.timeval, voidptr) int

fn read_clock(clock_id i32) C.timespec {
	stamp := C.timespec{}
	assert C.clock_gettime(clock_id, &stamp) == 0
	return stamp
}

fn empty_timespec() C.timespec {
	return C.timespec{tv_sec: -1}
}

const cached_stamp = empty_timespec()

fn leap_day() C.tm {
	return C.tm{tm_year: 124, tm_mon: 1, tm_mday: 29}
}

fn unix_date(date C.tm) i64 {
	mut stamp := date
	seconds := unsafe { C.timegm(&stamp) }
	assert stamp.tm_wday == 4 && stamp.tm_yday == 59
	return seconds
}

$if macos {
	@[typedef]
	struct C.mach_timebase_info_data_t {
		numer u32
		denom u32
	}

	fn C.mach_timebase_info(&C.mach_timebase_info_data_t) i32

	fn read_timebase() C.mach_timebase_info_data_t {
		base := C.mach_timebase_info_data_t{}
		assert C.mach_timebase_info(&base) == 0
		return base
	}
}

fn main() {
	wall := C.timeval{}
	assert C.gettimeofday(&wall, 0) == 0
	assert wall.tv_sec > 0
	assert wall.tv_usec >= 0 && wall.tv_usec < 1_000_000
	monotonic := read_clock(C.CLOCK_MONOTONIC)
	realtime := read_clock(C.CLOCK_REALTIME)
	assert monotonic.tv_sec >= i64(0)
	assert monotonic.tv_nsec >= i64(0) && monotonic.tv_nsec < i64(1_000_000_000)
	assert realtime.tv_sec > i64(0)
	assert realtime.tv_nsec >= i64(0) && realtime.tv_nsec < i64(1_000_000_000)
	assert cached_stamp.tv_sec == i64(-1)
	assert unsafe { C.clock_gettime(C.CLOCK_REALTIME, &cached_stamp) } == 0
	assert cached_stamp.tv_sec > i64(0)
	assert unix_date(leap_day()) == i64(1_709_164_800)
	$if macos {
		base := read_timebase()
		assert base.numer > u32(0) && base.denom > u32(0)
	}
}
