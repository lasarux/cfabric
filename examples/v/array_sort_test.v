struct MatchScore {
	name  string
	score f32
}

fn rank(mut scores []MatchScore) {
	scores.sort(a.score > b.score)
}

fn test_sort_stability() {
	mut scores := [MatchScore{'first', 50}, MatchScore{'top', 100}, MatchScore{'second', 50},
		MatchScore{'third', 50}, MatchScore{'last', 10}]
	rank(mut scores)
	assert scores[0].name == 'top'
	assert scores[1].name == 'first'
	assert scores[2].name == 'second'
	assert scores[3].name == 'third'
	assert scores[4].name == 'last'
}

fn test_sort_with_compare() {
	mut scores := [MatchScore{'second', 50}, MatchScore{'top', 100}, MatchScore{'third', 50}]
	scores.sort_with_compare(fn (a &MatchScore, b &MatchScore) int {
		return int(b.score - a.score)
	})
	assert scores[0].name == 'top'
	assert scores[1].name == 'second'
	assert scores[2].name == 'third'
}

fn test_default_sort() {
	mut names := ['z', '', 'á', 'a', 'hello']
	names.sort()
	assert names[0] == '' && names[1] == 'a' && names[4] == 'á'

	mut values := [5, -2, 1, 4, 3]
	values.sort(b < a)
	assert values[0] == 5 && values[1] == 4 && values[4] == -2
	values.sort()
	assert values[0] == -2 && values[1] == 1 && values[4] == 5

	mut empty := []int{}
	empty.sort()
	assert empty.len == 0
	mut one := [42]
	one.sort()
	assert one[0] == 42
}

fn divide(numerator f64, denominator f64) f64 {
	return numerator / denominator
}

fn test_sort_nan_last() {
	nan := divide(0, 0)
	mut values := [nan, 2.0, -3.0, nan, 1.0]
	values.sort()
	assert values[0] == -3.0 && values[1] == 1.0 && values[2] == 2.0
	assert values[3] != values[3] && values[4] != values[4]
}
