#include <dirent.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>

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
fn C.strlen(&u8) u64
fn C.close(int) int
fn C.lseek(int, i64, int) i64
fn C.poll(voidptr, u32, int) int
fn C.ioctl(int, u64, ...voidptr) int
fn C.open(&char, int, ...int) int
fn C.fcntl(int, int, ...int) int
fn C.opendir(&char) voidptr
fn C.readdir(voidptr) &C.dirent
fn C.closedir(voidptr) int
fn C.tcflush(int, int) int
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
	text := [u8(120)]!
	assert C.write(write_fd, &text[0], u64(1)) == i64(1)
	assert C.strlen(c'x') == u64(1)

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
	C.errno = 0
	assert C.errno == 0
	assert C.ioctl(-1, u64(C.TIOCGWINSZ), &size) == -1
	if C.errno != C.EBADF {
		panic('ioctl failed with an unexpected errno')
	}
	C.errno = 0
	assert C.errno == 0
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

fn check_descriptor_flags() {
	fd := C.open(c'/dev/null', C.O_RDONLY | C.O_CLOEXEC)
	assert fd >= 0
	defer { C.close(fd) }
	assert C.fcntl(fd, C.F_GETFD) & C.FD_CLOEXEC != 0
	assert C.fcntl(fd, C.F_SETFD, 0) == 0
	assert C.fcntl(fd, C.F_GETFD) & C.FD_CLOEXEC == 0
	assert C.lseek(fd, i64(0), C.SEEK_END) == 0
	assert C.lseek(fd, i64(0), C.SEEK_CUR) == 0
	assert C.lseek(fd, i64(0), C.SEEK_SET) == 0
	assert C.POLLNVAL != C.POLLHUP
	assert C.SIGKILL != C.SIGHUP && C.SIGKILL > 0
}

$if macos || linux {
	$if macos {
		const control_count = 20
		type TerminalFlag = u64

		struct TerminalState {
		mut:
			c_iflag TerminalFlag
			c_oflag TerminalFlag
			c_cflag TerminalFlag
			c_lflag TerminalFlag
			c_cc [control_count]u8
			c_ispeed TerminalFlag
			c_ospeed TerminalFlag
		}
	} $else {
		const control_count = 32
		type TerminalFlag = u32

		struct TerminalState {
		mut:
			c_iflag TerminalFlag
			c_oflag TerminalFlag
			c_cflag TerminalFlag
			c_lflag TerminalFlag
			c_line  u8
			c_cc [control_count]u8
			c_ispeed TerminalFlag
			c_ospeed TerminalFlag
		}
	}

	fn C.cfmakeraw(&C.termios)

	fn check_terminal_layout() {
		mut raw := TerminalState{c_lflag: TerminalFlag(C.ECHO)}
		unsafe { C.cfmakeraw(&C.termios(raw)) }
		assert raw.c_lflag == TerminalFlag(0)
		assert raw.c_cc[C.VMIN] == 1
	}
}

fn check_directory_entry() {
	directory := C.opendir(c'.')
	assert directory != unsafe { nil }
	defer { C.closedir(directory) }
	for {
		entry := C.readdir(directory)
		assert entry != unsafe { nil }
		if entry.d_name[0] == `.` && entry.d_name[1] == 0 {
			assert C.strlen(&entry.d_name[0]) == 1
			return
		}
	}
}

fn main() {
	check_poll_records()
	check_window_size_record()
	check_stat_record()
	check_descriptor_flags()
	check_directory_entry()
	assert C.tcflush(-1, C.TCIFLUSH) == -1
	$if macos || linux {
		check_terminal_layout()
	}
}
