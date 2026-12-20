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
