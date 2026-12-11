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

struct Batch {
	items []int
}

fn queue_batch(queue chan []Batch, finished chan bool) {
	mut items := [1, 2]
	queue <- [Batch{items: items}]
	items[0] = 9
	finished <- true
}

fn test_spawn_channel() {
	queue := chan Tick{}
	spawn push(queue, 17)
	tick := <-queue
	assert tick.sequence == 17
	batches := chan []Batch{cap: 1}
	finished := chan bool{}
	spawn queue_batch(batches, finished)
	done := <-finished
	assert done
	batch := <-batches
	assert batch[0].items == [1, 2]
}

struct Job {
	name string
	done chan string
}

fn run_job(job Job, number int) {
	job.done <- '${job.name} ${number}'
}

fn test_spawn_struct_value() {
	done := chan string{}
	spawn run_job(Job{name: 'job', done: done}, 42)
	result := <-done
	assert result == 'job 42'
}

fn test_poll_channel() {
	queue := chan Tick{cap: 2}
	select {
		tick := <-queue { assert tick.sequence < 0 }
		else {}
	}
	push(queue, 17)
	select {
		tick := <-queue { assert tick.sequence == 17 }
		else { assert false }
	}
	push(queue, 42)
	queue.close()
	select {
		<-queue { assert false }
		else {}
	}
	last := <-queue
	assert last.sequence == 42
}

fn test_try_channel_methods() {
	queue := chan string{cap: 1}
	mut received := 'unchanged'
	assert queue.try_pop(mut received) == .not_ready && received == 'unchanged'
	assert queue.try_push('first') == .success
	assert queue.try_push('full') == .not_ready
	queue.close()
	assert queue.try_push('closed') == .closed
	assert queue.try_pop(mut received) == .success && received == 'first'
	assert queue.try_pop(mut received) == .closed && received == 'first'
}

fn test_select_send_and_receive() {
	stop := chan bool{cap: 1}
	work := chan int{cap: 1}
	stop <- true
	work <- 9
	select {
		flag := <-stop { assert flag }
		work <- 42 { assert false }
	}
	first := <-work
	assert first == 9
	select {
		flag := <-stop { assert !flag }
		work <- 42 {}
	}
	second := <-work
	assert second == 42
	work.close()
	select {
		work <- 43 { assert false }
	}
	select {
		value := <-work { assert value == 0 }
	}
}

fn test_select_waits_for_worker() {
	ready := chan Tick{cap: 1}
	other := chan Tick{cap: 1}
	spawn push(ready, 23)
	select {
		tick := <-ready { assert tick.sequence == 23 }
		<-other { assert false }
	}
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

fn channel_status(closed bool) ChanState {
	if closed {
		return .closed
	}
	return .not_ready
}

fn test_builtin_channel_status() {
	assert int(ChanState.success) == 0
	assert int(ChanState.not_ready) == 1
	assert int(ChanState.closed) == 2
	assert channel_status(false) == .not_ready
	state := channel_status(true)
	code := match state {
		.success { 0 }
		.not_ready { 1 }
		.closed { 2 }
	}
	assert code == 2
}
