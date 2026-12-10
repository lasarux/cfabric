fn main() {
	mut total := 0
	rows: for row := 0; row < 5; row++ {
		for column in 0 .. 5 {
			if column == 3 {
				continue rows
			}
			total += row + column
		}
	}

	println(total)
	println(describe(total))
}

fn describe(value int) string {
	return match value {
		0 { 'empty' }
		1, 2 { 'small' }
		3...45 { 'within range' }
		else { 'large' }
	}
}
