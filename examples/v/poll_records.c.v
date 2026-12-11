#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct C.pollfd {
	fd      int
	events  i16
	revents i16
}

struct C.winsize {
	ws_row    u16
	ws_col    u16
	ws_xpixel u16
	ws_ypixel u16
}

fn C.pipe(voidptr) int
fn C.write(int, &char, u64) i64
fn C.close(int) int
fn C.poll(voidptr, u32, int) int
fn C.ioctl(int, u64, ...voidptr) int
@[c_extern]
fn C.stat(&char, &C.stat) int

struct PollSet {
	entries [2]C.pollfd
}

struct Pipe {
	fds [2]i32
}

fn check_poll_records() {
	mut pipe := Pipe{}
	unsafe {
		assert C.pipe(&pipe) == 0
	}
	fd := pipe.fds[0]
	write_fd := pipe.fds[1]
	defer {
		C.close(fd)
		C.close(write_fd)
	}
	assert C.write(write_fd, c'x', u64(1)) == i64(1)

	entries := [C.pollfd{fd: -1}, C.pollfd{fd: fd, events: i16(C.POLLIN)}]
	assert entries[0].fd == -1 && entries[1].fd == fd
	mut set := PollSet{entries: [entries[0], entries[1]]!}
	unsafe {
		assert C.poll(&set, u32(2), 0) == 1
	}
	assert set.entries[0].revents == 0
	assert set.entries[1].revents & i16(C.POLLIN) != 0
}

fn check_window_size_record() {
	mut size := C.winsize{ws_row: 24, ws_col: 80}
    assert C.ioctl(-1, u64(C.TIOCGWINSZ), &size) == -1
    if C.errno != C.EBADF {
        panic('ioctl failed with an unexpected errno')
    }
	assert size.ws_row == 24 && size.ws_xpixel == 0
	size.ws_col = 120
	assert size.ws_col == 120
}

fn check_stat_record() {
	status := C.stat{}
	assert C.stat(c'.', &status) == 0
	assert u32(status.st_mode) & 0o170000 == 0o040000
	assert status.st_nlink > 0 && status.st_mtime > 0
}

fn main() {
	check_poll_records()
	check_window_size_record()
	check_stat_record()
}
