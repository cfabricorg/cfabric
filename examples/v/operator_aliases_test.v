type Credits = int

fn (a Credits) + (b Credits) Credits {
	return Credits(int(a) + int(b) + 10)
}

type Pair = [2]int

fn (a Pair) * (b Pair) Pair {
	return Pair([a[0] * b[0], a[1] * b[1]]!)
}

struct Distance {
	value int
}

fn (a &Distance) + (b &Distance) Distance {
	return Distance{a.value + b.value}
}

fn test_operator_dispatch_before_alias_conversion() {
	mut amount := Credits(1)
	amount += Credits(2)
	assert int(amount) == 13
	assert int(amount + Credits(3)) == 26
	values := []int{len: amount}
	assert values.len == 13
	pair := Pair([2, 3]!)
	assert pair * pair == Pair([4, 9]!)
}

fn test_reference_operands_and_indexed_assignment() {
	a := &Distance{9}
	b := &Distance{4}
	assert (a + b).value == 13
	mut distances := [Distance{7}]
	distances[0] += Distance{3}
	assert distances[0].value == 10
}

type Label = string
type Enabled = bool

fn label(active Enabled) Label {
	if !active {
		return 'off'
	}
	return 'on'
}

fn test_scalar_aliases() {
	assert label(true) == 'on'
	assert label(false) == 'off'
}

const nested_power = 2 ** 3 ** 2
const negative_power = -2 ** 2
const inverted_power = ~2 ** 2

fn integer_power(base int, exponent int) int {
	return base ** exponent
}

fn real_power(base f64, exponent f64) f64 {
	return base ** exponent
}

fn (a Credits) ** (b Credits) Credits {
	return Credits(int(a) ** int(b) + 10)
}

fn test_power_operators() {
	assert nested_power == 512 && negative_power == -4 && inverted_power == -5
	assert 2 ** 3 ** 2 == 512 && -2 ** 2 == -4 && (-2) ** 2 == 4
	assert integer_power(2, 40) == 1099511627776
	assert integer_power(-2, 33) == -8589934592
	assert integer_power(0, 0) == 1 && integer_power(0, -2) == -1
	assert integer_power(-1, -3) == -1 && integer_power(2, -1) == 0
	assert real_power(9.0, 0.5) == 3.0
	mut numbers := [3]
	numbers[0] **= 3
	assert numbers[0] == 27
	mut amount := Credits(2)
	amount **= Credits(3)
	assert amount == Credits(18)
}

fn record_call(mut calls []bool, value bool) bool {
	calls << value
	return value
}

fn test_logical_assignment_evaluates_operands() {
	mut calls := []bool{}
	mut flag := true
	flag ||= record_call(mut calls, false)
	flag &&= record_call(mut calls, false)
	flag &&= record_call(mut calls, true)
	flag ||= record_call(mut calls, true)
	assert flag
	assert calls == [false, false, true, true]
}
