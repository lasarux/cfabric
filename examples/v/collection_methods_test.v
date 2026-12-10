struct Entry {
	score int
}

const by_name = {'first': Entry{score: 7}}

fn (entries []Entry) score() int {
	return entries[0].score
}

fn (entries map[string]Entry) score() int {
	return entries['first'].score
}

fn (entries []Entry) pick[T](value T) T {
	assert entries.len > 0
	return value
}

fn (entries map[string]Entry) pick[T](value T) T {
	assert entries.len > 0
	return value
}

fn (mut entries []Entry) raise() {
	entries[0] = Entry{score: entries[0].score + 1}
}

fn test_collection_methods() {
	mut entries := [Entry{score: 4}]
	assert entries.score() == 4 && by_name.score() == 7
	assert entries.pick[string]('ready') == 'ready' && by_name.pick[int](9) == 9
	entries.raise()
	assert entries.score() == 5 && by_name.score() == 7
}
