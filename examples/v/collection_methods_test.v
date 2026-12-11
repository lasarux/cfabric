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

fn test_array_search_methods() {
	values := ['first', 'second', 'first']
	assert values.contains('second') && !values.contains('missing')
	assert values.index('first') == 0 && values.last_index('first') == 2
	assert values.last_index('missing') == -1
	assert []int{}.last_index(1) == -1
	assert [7, 21].index(21) == 1
}

fn test_array_count() {
	values := [&Entry{score: 4}, &Entry{score: 7}, &Entry{score: 1}]
	minimum := 4
	assert values.count(it.score >= minimum) == 2
	assert [4, 7, 1].count(it == 2) == 0
	assert []int{}.count(it > 0) == 0
}

fn key_label(entry Entry) string {
	return 'key ${entry.score}'
}

fn test_array_map() {
	entries := [Entry{score: 4}, Entry{score: 9}]
	assert entries.map(it.score) == [4, 9]
	assert entries.map(key_label).join(', ') == 'key 4, key 9'
	assert []Entry{}.map(key_label).len == 0
	fixed := [1, 2]!.map(it + 3)
	assert fixed == [4, 5]!
	assert [1, 2].map([it, it * 2]) == [[1, 2], [2, 4]]
	assert [1, 2].map(Entry{score: it}).map(it.score) == [1, 2]
}

struct SeenValues {
mut:
	digits int
}

fn accepted_value(mut seen SeenValues, value int) bool {
	seen.digits = seen.digits * 10 + value
	return value == 1
}

fn test_array_quantifiers() {
	mut seen := SeenValues{}
	assert [1, 9].any(accepted_value(mut seen, it)) && seen.digits == 19
	seen.digits = 0
	assert ![2, 9].all(accepted_value(mut seen, it)) && seen.digits == 29
	assert [1, 1].all(it == 1)
	assert ![1, 1].any(it == 2)
	assert []int{}.all(it > 0) && ![]int{}.any(it > 0)
}

fn test_mutable_iteration_over_filtered_array() {
	values := [SeenValues{digits: 1}, SeenValues{digits: 2}, SeenValues{digits: 3}]
	mut total := 0
	for mut value in values.filter(it.digits > 1) {
		value.digits += 10
		total += value.digits
	}
	assert total == 25 && values[1].digits == 2 && values[2].digits == 3

	records := [&SeenValues{digits: 1}, &SeenValues{digits: 2}]
	for mut record in records.filter(it.digits == 2) {
		record.digits = 42
	}
	assert records[0].digits == 1 && records[1].digits == 42
}

fn test_mutable_iteration_over_cloned_collections() {
	values := [SeenValues{digits: 1}, SeenValues{digits: 2}]
	mut total := 0
	for mut value in values.clone() {
		value.digits += 10
		total += value.digits
	}
	assert total == 23 && values[0].digits == 1

	records := [&SeenValues{digits: 1}, &SeenValues{digits: 2}]
	for mut record in records.clone() {
		record.digits += 10
	}
	assert records[0].digits == 11 && records[1].digits == 12

	mut table := map[string]int{}
	table['first'] = 3
	for _, mut value in table.clone() {
		value += 4
		assert value == 7
	}
	assert table['first'] == 3
}

fn (entry &SeenValues) children() []&SeenValues {
	return [entry]
}

fn test_mutable_iteration_over_returned_references() {
	entry := &SeenValues{digits: 5}
	for mut child in entry.children() {
		child.digits += 2
	}
	assert entry.digits == 7
}
