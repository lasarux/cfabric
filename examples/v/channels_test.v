struct Tick {
	sequence int
}

struct Ticker {
	ticks chan Tick
}

struct BufferedTicker {
	ticks chan Tick = chan Tick{cap: 2}
}

type TickChannel = chan Tick

fn ticker(capacity int) Ticker {
	return Ticker{ticks: chan Tick{cap: capacity}}
}

fn push(queue TickChannel, sequence int) {
	queue <- Tick{sequence: sequence}
}

fn test_buffered_channel() {
	t := ticker(2)
	assert t.ticks.cap == 2 && t.ticks.len == 0 && !t.ticks.closed
	push(t.ticks, 1)
	push(t.ticks, 2)
	first := <-t.ticks
	assert first.sequence == 1 && t.ticks.len == 1
	push(t.ticks, 3)
	t.ticks.close()
	assert t.ticks.closed && t.ticks.len == 2
	second := <-t.ticks or { panic('missing second tick') }
	third := <-t.ticks
	assert second.sequence == 2 && third.sequence == 3
	last := <-t.ticks or { Tick{sequence: -1} }
	assert last.sequence == -1 && t.ticks.len == 0
}

fn test_default_channel_and_close() {
	t := Ticker{}
	assert t.ticks.cap == 0 && !t.ticks.closed
	t.ticks.close()
	t.ticks.close()
	assert t.ticks.closed
	closed := <-t.ticks
	assert closed.sequence == 0
	assert BufferedTicker{}.ticks.cap == 2
}
