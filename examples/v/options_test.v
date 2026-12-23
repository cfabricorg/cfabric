fn check_status(code int) ? {
	if code < 0 {
		return none
	}
	if code == 0 {
		return
	}
}

fn forward_status(code int) ? {
	return check_status(code)
}

fn checked_code(code int) ?int {
	check_status(code)?
	return code
}

fn test_void_option() ? {
	mut failures := []int{}
	for code in [-1, 0, 1] {
		forward_status(code) or { failures << code }
	}
	assert failures == [-1]
	assert checked_code(-1) == none
	assert checked_code(3)? == 3
	assert (checked_code(4)? as int) == 4
	assert (checked_code(-1) or { 7 } as int) == 7
	assert if _ := check_status(0) { true } else { false }
}

struct WalkEntry {
	err ?IError
}

struct CloseState {
mut:
	failure IError = none @[json: '-']
}

const error_code_not_set = int(-1)

@[params]
struct SystemError {
	code int = error_code_not_set
}

fn system_code(failure SystemError) int {
	return failure.code
}

const separator = `é`

@[params]
struct LineOptions {
	delim u8 = `\n`
	separator u8 = separator
}

fn delimiter(options LineOptions) u8 {
	return options.delim
}

fn test_multiline_named_options() {
	actual := delimiter(
		delim: u8(42)
		separator: u8(0)
	)
	assert actual == 42
}

fn checked(value int) ?int {
	if value < 0 {
		return none
	}
	return value
}

fn next(value int) ?int {
	present := checked(value)?
	return present + 1
}

fn test_optional_error_field() {
	assert WalkEntry{}.err == none
	entry := WalkEntry{ err: error('directory unavailable') }
	assert entry.err != none
	failure := entry.err or { panic('missing error') }
	assert failure.msg() == 'directory unavailable'
}

fn test_absent_error() {
	mut state := CloseState{}
	assert state.failure == none && state.failure.msg() == '' && state.failure.code() == 0
	state.failure = error('closed')
	assert state.failure != none && state.failure.msg() == 'closed'
	state.failure = none
	assert none == state.failure
}

fn test_option_propagation() {
	assert (next(41) or { 0 }) == 42
	assert (next(-1) or { 7 }) == 7
	assert (checked(0) or { 7 }) == 0
}

fn test_discarded_option_fallback() {
	checked(-1) or {}
	checked(-1) or { 42 }
	checked(7) or { assert false }
}

fn test_explicit_option_values() {
	missing := ?bool(none)
	present := ?bool(false)
	assert missing == none && present != none
	assert !(present or { true })
	assert (?i64(9223372036854775807) or { i64(0) }) == max_i64
}

fn test_named_field_default() {
	assert system_code() == -1
	assert system_code(code: 0) == 0
}

fn test_rune_field_defaults() {
	assert delimiter() == 10
	assert delimiter(delim: 0) == 0
	assert LineOptions{}.separator == 233
}

struct AvailableCode {
	value int
}

fn select_code(code &AvailableCode, enabled bool) ?&AvailableCode {
	return if enabled { code } else { none }
}

fn select_number(mode int) ?i64 {
	return (match mode {
		0 { none }
		1 { i64(4_294_967_296) }
		else { if mode > 1 { i64(42) } else { none } }
	})
}

fn test_optional_branch_values() {
	code := &AvailableCode{value: 42}
	assert (select_code(code, true) or { panic('missing code') }).value == 42
	assert select_code(code, false) == none
	assert select_number(0) == none
	assert (select_number(1) or { i64(0) }) == i64(4_294_967_296)
	assert (select_number(2) or { i64(0) }) == i64(42)
	assert select_number(-1) == none
}

fn lookup_text(data []string, index int) string {
	return data[index] or { 'missing' }
}

fn test_optional_collection_indices() {
	data := ['clock']
	assert lookup_text(data, 0) == 'clock'
	assert lookup_text(data, -1) == 'missing'
	assert lookup_text(data, 1) == 'missing'
	if value := data[1] {
		panic(value)
	}
	if value := data[0] {
		assert value == 'clock'
	} else {
		assert false
	}
	optional := [?int(none), ?int(5)]
	assert (optional[0] or { 9 }) == 9
	assert (optional[1] or { 9 }) == 5
	assert (optional[2] or { 9 }) == 9
	assert ('ab'[5] or { u8(0) }) == 0
}

fn test_optional_payload_comparison_and_iteration() {
	full := ?int(3)
	empty := ?int(none)
	assert full == 3 && 3 == full
	assert empty != 3 && 3 != empty
	mut words := ?[]string(['a', 'b'])
	mut seen := ''
	for word in words {
		seen += word
		words = none
	}
	assert seen == 'a'
}

type Code = string

fn maybe_code(ok bool) ?string {
	if !ok {
		return none
	}
	return 'ok'
}

fn code(ok bool) ?Code {
	return maybe_code(ok)
}

fn codes(ok bool) ![]string {
	if !ok {
		return error('missing')
	}
	return ['ok']
}

fn wrapped(ok bool) ![]Code {
	return codes(ok)
}

fn test_alias_payload_forwarding() {
	assert code(false) == none
	assert code(true)? == 'ok'
	assert wrapped(true)![0] == 'ok'
	wrapped(false) or {
		assert err.msg() == 'missing'
		return
	}
	assert false
}

type OptionalChoice = ?int | string

fn test_optional_variant_preserves_none() {
	choice := ?OptionalChoice(?int(none))
	assert choice != none
	assert choice? is ?int
}

struct Counted {
mut:
	value int
}

fn change_count(mut count ?Counted) {
	if mut current := count {
		current.value++
	}
}

fn replace_count(mut count ?Counted) {
	change_count(mut count)
	saved := count or { panic('missing') }
	assert saved.value == 8
	count = Counted{40}
	change_count(mut count)
	assert (count or { panic('lost') }).value == 41
	count = none
	assert count == none
}

fn test_plain_record_as_mutable_option() {
	mut plain := Counted{7}
	change := replace_count
	change(mut plain)
	assert plain.value == 8
	mut optional := ?Counted(Counted{7})
	change(mut optional)
	assert optional == none
}

fn edit_numbers(mut numbers ?[]int) {
	if numbers != none {
		numbers << 9
		numbers[0] = 2
	}
}

fn edit_labels(mut labels ?map[string]int) {
	if labels != none {
		labels['ok'] = 7
	}
}

fn test_collection_writes_after_none_check() {
	mut numbers := [1]
	edit_numbers(mut numbers)
	assert numbers == [2, 9]
	mut more := ?[]int([3])
	edit_numbers(mut more)
	assert more or { []int{} } == [2, 9]
	mut labels := map[string]int{}
	edit_labels(mut labels)
	assert labels['ok'] == 7
	mut optional := ?map[string]int(map[string]int{})
	edit_labels(mut optional)
	assert optional or { map[string]int{} } == {'ok': 7}
}

type CounterValue = int

fn edit_then_clear(mut count ?CounterValue) {
	if mut n := count {
		n++
	}
	count = none
	assert count == none
}

fn test_scalar_option_borrows() {
	mut plain := CounterValue(7)
	edit_then_clear(mut plain)
	assert plain == 8
	mut optional := ?CounterValue(CounterValue(7))
	edit_then_clear(mut optional)
	assert optional == none
}
