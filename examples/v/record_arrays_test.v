struct Position {
	x f64
	y f64
}

struct Keyframe {
	time f64
	position Position
mut:
	valid bool
}

struct Track {
	frames []Keyframe
}

struct FixedTrack {
	frames [2]Keyframe
}

const keyframes = [
	Keyframe{time: 1, position: Position{2, 3}, valid: true},
	Keyframe{time: last_time},
]

const last_time = f64(5)

fn second_frame(frames []Keyframe) Keyframe {
	return frames[1]
}

fn frame_at(frames []Keyframe, index int) &Keyframe {
	return &frames[index]
}

fn invalidate(mut frame Keyframe) Keyframe {
	frame.valid = false
	return frame
}

fn test_record_array_elements() {
	mut first := Keyframe{time: 1, position: Position{2, 3}, valid: true}
	track := Track{frames: [first, invalidate(mut first), Keyframe{time: 5}]}
	assert !first.valid && track.frames[0].valid && !track.frames[1].valid
	assert second_frame(track.frames).position.y == 3
	borrowed := frame_at(track.frames, 1)
	assert borrowed.position.y == 3 && !borrowed.valid
	assert track.frames[1..][1].time == 5
	mut total := f64(0)
	for frame in track.frames {
		total += frame.time
	}
	assert total == 7
	assert Track{}.frames.len == 0
	assert FixedTrack{}.frames[1].position.x == 0
	fixed := [Keyframe{time: 2}, Keyframe{time: 7}]!
	assert fixed[1].time == 7
	assert keyframes[0].valid && keyframes[0].position.y == 3
	assert second_frame(keyframes).time == 5 && !keyframes[1].valid
}
fn test_address_in_nested_array() {
	mut rows := [[10, 20], [30, 40]]
	source := [60, 70]
	unsafe { vmemcpy(&rows[1][0], &source[0], source.len * int(sizeof(int))) }
	assert rows == [[10, 20], [60, 70]]
}
const initial_palette = [12, 34]

struct Palette {
mut:
	colors []int = initial_palette
}

fn test_array_field_from_named_default() {
	mut changed := Palette{}
	changed.colors[0] = 90
	assert Palette{}.colors == [12, 34]
	assert changed.colors == [90, 34]
}

struct Palettes {
mut:
	entries []Palette
}

fn test_append_to_indexed_array_field() {
	mut palettes := Palettes{entries: [Palette{}, Palette{}]}
	palettes.entries[1].colors << 56
	assert palettes.entries[0].colors == [12, 34]
	assert palettes.entries[1].colors == [12, 34, 56]
}
