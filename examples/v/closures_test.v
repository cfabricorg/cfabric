fn make_counter(start int) fn (int) int {
	mut count := start
	return fn [mut count] (step int) int {
		count += step
		return count
	}
}

fn test_closure_state() {
	first := make_counter(10)
	second := make_counter(30)
	assert first(2) == 12 && first(4) == 16 && second(1) == 31

	mut value := 5
	next := fn [mut value] () int {
		value++
		return value
	}
	assert next() == 6 && value == 5
	value = 20
	assert next() == 7 && value == 20
}

fn make_row() fn (int) ![]int {
	mut row := [10]
	return fn [mut row] (value int) ![]int {
		row << value
		return row
	}
}

fn test_closure_result_storage() {
	extend := make_row()
	first := extend(20) or { panic(err.msg()) }
	second := extend(30) or { panic(err.msg()) }
	assert first == [10, 20]
	assert second == [10, 20, 30]
}

struct Row {
	items []int
}

fn read_row_field(row Row, index int) int {
	items := &row.items
	return unsafe { (*items)[index] }
}

fn test_addressed_parameter_with_trailing_argument() {
	assert read_row_field(Row{items: [10, 20]}, 1) == 20
}

@[heap]
struct SharedState {
mut:
    value int
}

fn (mut state SharedState) getter() fn () int {
    get := fn [mut state] () int { return state.value }
    state.value = 42
    return get
}

fn make_getter() fn () int {
    mut state := &SharedState{value: 7}
    return state.getter()
}

fn test_mutable_heap_receiver_capture() {
    get := make_getter()
    assert get() == 42
}
fn test_typeof_closure_signature() {
	make_adder := fn (base int) fn (int) (int, bool) {
		return fn [base] (value int) (int, bool) {
			return base + value, true
		}
	}
	assert typeof(make_adder).name == 'fn (int) fn (int) (int, bool)'
	assert '${make_adder}' == 'fn (int) fn (int) (int, bool)'
	add_three := make_adder(3)
	value, ok := add_three(4)
	assert value == 7 && ok
}

struct Gauge {
mut:
	level int
}

fn (g Gauge) read() int {
	return g.level
}

fn (g &Gauge) scale(by f64) f64 {
	return g.level * by
}

fn (mut g Gauge) add(delta int) {
	g.level += delta
}

fn (g Gauge) items[T](item T) []T {
	return []T{len: g.level, init: item}
}

fn (g Gauge) copy_to(mut dest Gauge) {
	dest.level = g.level
}

interface Reader {
	read() int
}

fn saved_read(r Reader) fn () int {
	return r.read
}

fn test_bound_method_receivers() {
	mut gauge := &Gauge{2}
	read := gauge.read
	scale := gauge.scale
	add := gauge.add
	items := gauge.items[int]
	assign := gauge.copy_to
	add(5)
	assert read() == 2
	unbound := Gauge.read
	assert unbound(*gauge) == 7
	assert gauge.level == 7
	assert scale(1.5) == 10.5
	assert items(3) == [3, 3]
	mut dest := Gauge{}
	assign(mut dest)
	assert dest.level == 2
	f := saved_read(gauge)
	assert f() == 7
}

fn test_scalar_method_values() {
	nums := [10, 20, 30]
	hex := nums.map(it.hex)
	assert hex[0]() == 'a' && hex[1]() == '14' && hex[2]() == '1e'
	n := i8(-7)
	show := n.str
	assert show() == '-7'
	x := f64(2.5)
	to_string := x.str
	assert to_string() == '2.5'
	name := 'abcd'
	upper := name.to_upper
	assert upper() == 'ABCD'
	text := 'a\x00b'
	at := text.index
	assert (at('b') or { -1 }) == 2
	runes := name.runes
	assert runes().len == 4
}

fn test_unbound_builtin_methods() {
	trim := string.trim_space
	split := string.split
	assert trim('  hello  ') == 'hello'
	assert split('one:two', ':') == ['one', 'two']
}

fn return_reference(value &int, nested &&int, items []&int) &int {
	return value
}

fn test_callback_reference_signature() {
	f := return_reference
	assert typeof(f).name == 'fn (int, &int, []&int) &int'
	assert '${f}' == 'fn (int, &int, []&int) &int'
}

fn test_wide_arithmetic_updates_captured_int() {
	mut total := 5
	add := fn [mut total] (step i64) i64 {
		total = total + step
		return total
	}
	assert add(8) == 13
	assert add(-4) == 9
	assert total == 5
	total = u64(0xffffffffffffffff)
	assert total == -1
}
