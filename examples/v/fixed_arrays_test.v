const long_days = ['Monday', 'Tuesday', 'Wednesday']!
const month_days = [31, 28, 31]!
const hours_per_day = 2
const week_days = hours_per_day + 1
const grid_bytes = sizeof([week_days][hours_per_day]i16)
const nibble_widths = [u8(0), 1, 2, 2, 3, 3, 3, 3]!

@[markused]
struct Week {
	names [week_days]string
	hours [week_days][hours_per_day]int
}

fn total(days [week_days]int) int {
	mut count := 0
	for day in days {
		count += day
	}
	return count
}

fn test_fixed_array_literals() {
	assert long_days.len == 3 && long_days[1] == 'Tuesday'
	assert total(month_days) == 90
	assert total([1, 2, 3]!) == 6
	assert grid_bytes == 12 && grid_bytes == sizeof([6]i16)
	assert nibble_widths[7] == u8(3)
}

fn test_fixed_array_fields() {
	empty := Week{}
	assert empty.names.len == 3 && empty.names[0] == ''
	assert empty.hours[2].len == 2 && empty.hours[2][1] == 0
	week := Week{
		names: long_days
		hours: [[9, 17]!, [9, 17]!, [10, 16]!]!
	}
	assert week.names[2] == 'Wednesday' && week.hours[2][0] == 10
}
const fill_len = 16
const addr_ip6_any = [fill_len]u8{init: u8(0)}
const filled = [4]int{init: 7}
const defaulted = [3]int{}

fn test_fixed_array_constant_initializers() {
	assert addr_ip6_any.len == 16 && addr_ip6_any[15] == 0
	assert filled.len == 4 && filled[0] == 7 && filled[3] == 7
	assert defaulted.len == 3 && defaulted[2] == 0
}
