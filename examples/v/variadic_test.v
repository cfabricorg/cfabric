fn join_parts(base string, parts ...string) string {
	mut result := base
	for part in parts {
		if part != '' {
			result = result + '/' + part
		}
	}
	return result
}

fn join_below_root(parts ...string) string {
	return join_parts('root', ...parts)
}

fn saved_values(values ...int) []int {
	return values
}

type Joiner = fn (string, ...string) string

fn run_joiner(join Joiner, parts []string) string {
	return join('root', ...parts)
}

interface Counter {
	count(items ...int) int
}

struct Tally {}

fn (tally &Tally) count(items ...int) int {
	mut total := 0
	for value in items {
		total += value
	}
	return total
}

fn test_variadic_functions() {
	assert join_parts('root') == 'root'
	assert join_below_root('usr', '', 'bin') == 'root/usr/bin'
	parts := ['lib', 'v']
	assert join_parts('root', ...parts) == 'root/lib/v'
	assert run_joiner(join_parts, parts) == 'root/lib/v'
	assert run_joiner(fn (base string, tail ...string) string {
		return join_parts(base, ...tail)
	}, parts) == 'root/lib/v'

	values := saved_values(2, 4, 8)
	assert values.len == 3 && values[2] == 8
	assert saved_values().len == 0
}

fn test_variadic_methods() {
	tally := Tally{}
	ref := unsafe { &tally }
	counter := Counter(ref)
	assert tally.count(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12) == 78
	assert counter.count() == 0
	assert counter.count(...[20, 22]) == 42
}

fn pair_sum(offset int, left int, right int) int {
	return offset + left + right
}

fn next_pair(mut calls []int) []int {
	calls << 1
	return [10, 30]
}

fn test_spread_fixed_arguments() {
	mut calls := []int{}
	assert pair_sum(2, ...next_pair(mut calls)) == 42
	assert calls.len == 1
	pair := [10, 30]
	f := pair_sum
	assert f(2, ...pair) == 42
}
