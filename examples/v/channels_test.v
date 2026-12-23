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
	assert batch[0].items == [9, 2]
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

fn double_job(n int) int {
	return n * 2
}

fn optional_job(n int) ?int {
	if n < 0 {
		return none
	}
	return n
}

fn checked_job(n int) !int {
	if n < 0 {
		return error_with_code('failed', -n)
	}
	return n
}

fn test_typed_worker_results() {
	mut workers := []thread int{}
	for i in 0 .. 4 {
		workers << if i == 0 { spawn double_job(5) } else { spawn double_job(i) }
	}
	assert workers.wait() == [10, 2, 4, 6]
	present := [spawn optional_job(3), spawn optional_job(4)]
	assert present.wait()? == [3, 4]
	missing := [spawn optional_job(-1), spawn optional_job(2)]
	assert missing.wait() == none
	failed := [spawn checked_job(-3), spawn checked_job(-7)]
	failed.wait() or {
		assert err.code() == 3
		return
	}
	assert false
}

struct SharedCounter {
mut:
	value int
}

fn (shared counter SharedCounter) increment(shared values []int) {
	for _ in 0 .. 100 {
		lock counter; rlock values {
			counter.value += values[0]
		}
		values[1]++
	}
}

fn counter_snapshot(shared counter SharedCounter) int {
	rlock counter {
		return counter.value
	}
}

fn test_ordered_shared_locks_and_automatic_updates() {
	shared counter := SharedCounter{}
	shared values := [2, 0]
	worker := spawn counter.increment(shared values)
	for _ in 0 .. 100 {
		lock values, counter {
			counter.value += values[0]
			values[1]++
		}
	}
	worker.wait()
	assert counter_snapshot(shared counter) == 400
	lock counter {
		counter.value++
	}
	total := rlock counter, values {
		counter.value + values[1]
	}
	assert total == 601
}

fn merge_shared(shared left SharedCounter, shared right SharedCounter) {
	lock left; rlock right {
		left.value += right.value
	}
}

fn test_shared_parameter_aliases() {
	shared number := SharedCounter{value: 3}
	merge_shared(shared number, shared number)
	assert counter_snapshot(shared number) == 6
}

struct SharedFields {
	counter shared SharedCounter
	items shared []int = [4]
}

fn test_shared_field_identity_and_defaults() {
	first := SharedFields{}
	second := first
	shared alias := second.counter
	lock alias {
		alias.value = 6
	}
	lock first.items, first.counter {
		first.items << first.counter.value
	}
	rlock second.items {
		assert second.items == [4, 6]
	}
	lock second.items {
		second.items = []int{}
	}
	rlock first.items {
		assert first.items == []
	}
}

fn test_channel_description() {
	c := chan int{cap: 2}
	assert c.str() == 'chan int{\n    cap: 2, closed: false\n}'
	c.close()
	assert '${c}' == 'chan int{\n    cap: 2, closed: true\n}'
}

fn test_select_timeout_and_ready_precedence() {
	empty := chan int{}
	mut seen := 0
	select {
		_ := <-empty { assert false }
		1000 { seen++ }
	}
	ready := chan int{cap: 1}
	ready <- 3
	select {
		n := <-ready { seen += n }
		0 { assert false }
	}
	assert seen == 4
}

fn test_array_send_shares_elements_but_copies_the_header() {
    queue := chan []int{cap: 2}
    mut row := [1, 2]
    assert queue.try_push(row) == .success
    select {
        queue <- row { }
        else { assert false }
    }
    row[1] = 9
    row << 3
    first := <-queue
    second := <-queue
    assert first == [1, 9]
    assert second == [1, 9]
}

fn test_array_capture_shares_elements() {
    values := [1, 2]
    modify := fn [values] () {
        mut view := unsafe { values[..] }
        view[0] = 9
    }
    modify()
    assert values == [9, 2]
}

type SharedMessage = int | string
type MessageAlias = SharedMessage

fn test_shared_sum_alias_interpolation() {
	shared message := MessageAlias(SharedMessage(42))
	rlock message {
		if message is int {
			assert '${message}' == 'MessageAlias(SharedMessage(42))'
			assert '${message:33}' == '  MessageAlias(SharedMessage(42))'
			assert message + 1 == 43
		} else {
			assert false
		}
	}
}
