struct Pair[A, B] {
	first  A
	second B
}

fn score(label string, points int) Pair[string, int] {
	return Pair[string, int]{first: label, second: points}
}

fn test_generic_struct_instances() {
	entry := score('round one', 42)
	assert entry.first == 'round one'
	assert entry.second == 42

	flags := Pair[bool, i64]{true, i64(9_000_000_000)}
	assert flags.first
	assert flags.second == i64(9_000_000_000)
}
