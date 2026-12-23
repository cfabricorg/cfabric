const long_days = ['Monday', 'Tuesday', 'Wednesday']!
const month_days = [31, 28, 31]!
const hours_per_day = 2
const week_days = hours_per_day + 1
const grid_bytes = sizeof([week_days][hours_per_day]i16)
const nibble_widths = [u8(0), 1, 2, 2, 3, 3, 3, 3]!

@[markused]
struct Week {
	names [week_days]string
	hours [week_days][hours_per_day]int
}

fn total(days [week_days]int) int {
	mut count := 0
	for day in days {
		count += day
	}
	return count
}

fn test_fixed_array_literals() {
	assert long_days.len == 3 && long_days[1] == 'Tuesday'
	assert total(month_days) == 90
	assert total([1, 2, 3]!) == 6
	assert grid_bytes == 12 && grid_bytes == sizeof([6]i16)
	assert nibble_widths[7] == u8(3)
	number := 1
	ptr := &number
	pointers := [2]&&int{init: &ptr}
	assert [2]&&int(pointers)[1] == &ptr
}

fn test_fixed_array_fields() {
	empty := Week{}
	assert empty.names.len == 3 && empty.names[0] == ''
	assert empty.hours[2].len == 2 && empty.hours[2][1] == 0
	week := Week{
		names: long_days
		hours: [[9, 17]!, [9, 17]!, [10, 16]!]!
	}
	assert week.names[2] == 'Wednesday' && week.hours[2][0] == 10
}
const fill_len = 16
const addr_ip6_any = [fill_len]u8{init: u8(0)}
const filled = [4]int{init: 7}
const defaulted = [3]int{}

fn test_fixed_array_constant_initializers() {
	assert addr_ip6_any.len == 16 && addr_ip6_any[15] == 0
	assert filled.len == 4 && filled[0] == 7 && filled[3] == 7
	assert defaulted.len == 3 && defaulted[2] == 0
}

const repeated_rows = [2][2]int{init: [4, 5]!}

fn test_fixed_array_rows_have_independent_storage() {
	mut empty := [2][2]int{}
	empty[0][1] = 7
	assert empty == [[0, 7]!, [0, 0]!]!

	mut initialized := repeated_rows
	initialized[1][0] = 9
	assert initialized == [[4, 5]!, [9, 5]!]!
	assert repeated_rows == [[4, 5]!, [4, 5]!]!
}

struct FixedAlternatives {
	first  [2]int
	second [2]int
}

fn test_fixed_array_assignment_copies_values() {
	rows := [FixedAlternatives{first: [1, 2]!}, FixedAlternatives{first: [3, 4]!}]
	mut last := [2]int{}
	for i, row in rows {
		assert last[0] == if i == 0 { 0 } else { 1 }
		last = row.first
	}
	mut copy := last
	copy[0] = 9
	assert last == [3, 4]!
	last, copy = copy, last
	assert last == [9, 4]! && copy == [3, 4]!
}

fn test_fixed_array_branches_copy_the_selected_value() {
	options := FixedAlternatives{first: [1, 2]!, second: [3, 4]!}
	for index in 0 .. 2 {
		mut from_if := if index == 0 { options.first } else { options.second }
		mut from_match := match index {
			0 { options.first }
			else { options.second }
		}
		assert from_if == from_match
		from_if[0] = 10
		from_match[1] = 20
		assert options.first == [1, 2]! && options.second == [3, 4]!
	}
}

fn test_explicit_and_inferred_dimensions() {
	matrix := [..][..]int[[1, 2], [3, 4]]
	row := [2]int[1, 2]
	assert matrix[0] == row
	assert sizeof(typeof(matrix)) == 4 * sizeof(int)
}

fn test_array_brackets_before_and() {
	values := []int{}
	flag := true
	assert values == [] && flag
	assert 7 !in [] && /* comment */ flag
	assert [1]! == [1]! && flag
	item := &Week{}
	refs := []&&Week{len: 1, init: &item}
	assert refs != [] && refs[0].hours[0][0] == 0
}

const squares = [5]int{init: index * index}
const offsets = [4]u8{init: u8(index) * 2}
const last_square = squares[4]

fn test_constant_index_initializer() {
	assert squares == [0, 1, 4, 9, 16]!
	assert offsets == [u8(0), 2, 4, 6]!
	assert last_square == 16
}
