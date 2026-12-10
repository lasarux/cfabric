struct ChartRange {
	minimum f64
	maximum f64
}

struct Plot {
	x int
	y int
}

struct Segment {
	start  f64
	end    f64
	colors int
}

struct Screen {
mut:
	drawn int
}

@[noinline]
fn (mut s Screen) segment(x1 int, v1 f64, x2 int, v2 f64, plot Plot, limits ChartRange, fg int, bg int) Segment {
	s.drawn++
	return Segment{
		start:  f64(x1 + plot.x) + v1 - limits.minimum
		end:    f64(x2 + plot.y) + v2 - limits.maximum
		colors: fg * 10 + bg
	}
}

fn test_wide_method() {
	mut screen := Screen{}
	segment := screen.segment(2, 0.5, 6, 9.5, Plot{3, 5}, ChartRange{-1.0, 10.0}, 4, 2)
	assert screen.drawn == 1
	assert segment.start == 6.5 && segment.end == 10.5 && segment.colors == 42
}
