const long_days = ['Monday', 'Tuesday', 'Wednesday']!
const month_days = [31, 28, 31]!
const grid_bytes = sizeof([3][2]i16)
const nibble_widths = [u8(0), 1, 2, 2, 3, 3, 3, 3]!

@[markused]
struct Week {
	names [3]string
	hours [3][2]int
}

fn total(days [3]int) int {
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
