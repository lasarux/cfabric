@[has_globals]
module main

__global retained voidptr

fn first_callback() {
	unsafe {
		print((&u8(retained)).vstring_with_len(5))
	}
}

fn second_callback() {
	print('second ')
}

fn main() {
	text := 'first'.clone()
	retained = voidptr(text.str)
	at_exit(first_callback) or { panic(err.msg()) }
	at_exit(second_callback) or { panic(err.msg()) }
	at_exit(second_callback) or { panic(err.msg()) }
	print('main ')
	if arguments().len > 1 {
		exit(7)
	}
}
