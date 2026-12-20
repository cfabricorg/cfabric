struct RuneField {
mut:
	value ?rune
}

fn update_rune(field &?rune, value rune, clear bool) ! {
	if clear {
		unsafe { *field = none }
		return
	}
	unsafe { *field = value }
}

fn read_rune(field &?rune) ?rune {
	return *field
}

fn clear_rune(field &?rune) {
	unsafe { *(field) = none }
}

fn test_pointer_to_option() ! {
	mut field := RuneField{}
	reference := &(field.value)
	assert typeof(reference).name == '&?rune'
	assert read_rune(reference) == none
	update_rune(&field.value, `é`, false)!
	assert (field.value or { panic('missing rune') }) == `é`
	assert (read_rune(reference) or { panic('missing rune') }) == `é`

	update_rune(reference, `z`, true)!
	assert field.value == none
	update_rune(reference, `😀`, false)!
	assert (read_rune(reference) or { panic('missing rune') }) == `😀`
	clear_rune(reference)
	assert read_rune(reference) == none
}

struct OptionalRows {
mut:
	rows ?[][]int
}

fn replace_rows(field &?[][]int) {
	mut rows := [[1, 2]]
	rows << [3]
	unsafe { *field = rows }
	rows[0][0] = 9
}

fn test_store_array_through_option_pointer() {
	mut table := OptionalRows{}
	reference := &table.rows
	replace_rows(reference)
	assert (table.rows or { panic('missing rows') }) == [[1, 2], [3]]
	unsafe { *reference = none }
	assert table.rows == none
}

fn read_payload(value &rune) rune {
	return *value
}

fn test_address_of_option_payload() {
	field := RuneField{value: `é`}
	assert read_payload(&field.value?) == `é`
}

struct RuneFields {
mut:
	values []RuneField
	pointers []&RuneField
}

fn test_option_field_in_array_of_pointers() {
	mut fields := RuneFields{pointers: [&RuneField{}]}
	reference := &(fields.pointers)[0].value
	fields.pointers << &RuneField{}
	fields.pointers[0].value = `é`
	if letter := *reference {
		assert letter == `é`
	} else {
		assert false
	}
	fields.pointers[0].value = none
	assert *reference == none
}

fn test_option_field_in_immutable_array() {
	fields := RuneFields{values: [RuneField{value: `é`}]}
	reference := &fields.values[0].value
	assert ((*reference) or { `X` }) == `é`
}

fn borrowed_option() &?rune {
	values := [RuneField{value: `é`}]
	return &values[0].value
}

fn test_return_option_field_pointer() {
	reference := borrowed_option()
	assert (read_rune(reference) or { `X` }) == `é`
}

const preset_rune = RuneField{value: `é`}

fn new_rune() &RuneField {
	return &RuneField{value: `é`}
}

fn test_address_of_option_in_stable_storage() {
	assert (read_rune(&preset_rune.value) or { `X` }) == `é`
	assert (read_rune(&new_rune().value) or { `X` }) == `é`
	rune_field := new_rune()
	assert (read_rune(&(*rune_field).value) or { `X` }) == `é`
}

struct Counter {
mut:
	value int
}

struct OptionalCounter {
	counter ?&Counter
}

fn (mut counter Counter) increment() {
	counter.value++
}

fn increment_through_reference(counter &Counter) {
	counter.increment()
}

fn test_mutable_method_on_record_reference() {
	counter := &Counter{}
	container := OptionalCounter{ counter: counter }
	reference := container.counter or { panic('missing counter') }
	reference.increment()
	increment_through_reference(reference)
	assert counter.value == 2
}

fn checked_counter(container OptionalCounter) int {
	if container.counter == none { return -1 }
	return container.counter.value
}

fn test_option_member_after_early_return() {
	assert checked_counter(OptionalCounter{}) == -1
	assert checked_counter(OptionalCounter{counter: &Counter{value: 7}}) == 7
}

struct Count {
mut:
	n int
}

struct Holder {
mut:
	count ?&Count
}

fn add_to_count(mut h Holder) ? {
	h.count?.n += 3
}

fn test_assign_through_option_payload() {
	mut h := Holder{count: &Count{n: 2}}
	add_to_count(mut h)?
	assert h.count?.n == 5
	mut empty := Holder{}
	mut missing := false
	add_to_count(mut empty) or { missing = true }
	assert missing && empty.count == none
	mut m := ?map[string]int({'a': 4})
	m?['a'] += 2
	assert m?['a'] == 6
	mut a := ?[]int([3, 4])
	a?[1] = 9
	assert a? == [3, 9]
}

struct OptionalLink {
	next ?&OptionalLink
}

fn missing_pointer[T](value T) bool {
	$if T.indirections != 0 {
		return value == unsafe { nil }
	}
	return false
}

fn test_optional_pointer_presence() {
	absent := OptionalLink{}
	zero := OptionalLink{next: 0}
	assert missing_pointer(absent.next)
	assert !missing_pointer(zero.next)
	assert zero.next != none
	assert unsafe { nil } != zero.next
	assert typeof(zero.next).indirections == 1
}

fn has_error(e IError) bool {
	return e !is none
}

fn test_error_presence() {
	assert has_error(error('failed'))
}
