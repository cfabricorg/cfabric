struct MatchScore {
	name  string
	score f32
}

fn rank(mut scores []MatchScore) {
	scores.sort(a.score > b.score)
}

fn test_sort_stability() {
	mut scores := [MatchScore{'first', 50}, MatchScore{'top', 100}, MatchScore{'second', 50},
		MatchScore{'third', 50}, MatchScore{'last', 10}]
	rank(mut scores)
	assert scores[0].name == 'top'
	assert scores[1].name == 'first'
	assert scores[2].name == 'second'
	assert scores[3].name == 'third'
	assert scores[4].name == 'last'
}

fn test_sort_with_compare() {
	mut scores := [MatchScore{'second', 50}, MatchScore{'top', 100}, MatchScore{'third', 50}]
	scores.sort_with_compare(fn (a &MatchScore, b &MatchScore) int {
		return int(b.score - a.score)
	})
	assert scores[0].name == 'top'
	assert scores[1].name == 'second'
	assert scores[2].name == 'third'
}

fn test_default_sort() {
	mut names := ['z', '', 'á', 'a', 'hello']
	names.sort()
	assert names[0] == '' && names[1] == 'a' && names[4] == 'á'

	mut values := [5, -2, 1, 4, 3]
	values.sort(b < a)
	assert values[0] == 5 && values[1] == 4 && values[4] == -2
	values.sort()
	assert values[0] == -2 && values[1] == 1 && values[4] == 5

	mut empty := []int{}
	empty.sort()
	assert empty.len == 0
	mut one := [42]
	one.sort()
	assert one[0] == 42
}

fn ascending_copy(values []int) []int {
	return values.sorted()
}

fn test_sorted_copies() {
	values := [3, 1, 2]
	assert ascending_copy(values) == [1, 2, 3]
	assert values.sorted(a > b) == [3, 2, 1]
	assert values == [3, 1, 2]

	fixed := [3, 1, 2]!
	assert typeof(fixed.sorted()).name == '[]int'
	mut ordered := fixed.sorted()
	ordered << 4
	assert ordered == [1, 2, 3, 4]
	assert fixed == [3, 1, 2]!

	empty := []int{}
	assert empty.sorted().len == 0
	assert [42].sorted() == [42]
}

fn test_sort_lambdas() {
	mut scores := [MatchScore{'first', 10}, MatchScore{'top', 20}, MatchScore{'second', 10}]
	first := scores.sorted(|first, second| first.score > second.score)
	assert first.map(it.name) == ['top', 'first', 'second']
	assert scores[0].name == 'first'
	scores.sort(|left, right| left.score > right.score)
	assert scores == first

	weights := [30, 10, 20]
	mut values := [0, 1, 2]
	assert values.sorted_with_compare(|left, right| weights[*(left)] - weights[*right]) == [1, 2, 0]
	assert values == [0, 1, 2]
	values.sort_with_compare(|left, right| if *left > *right { -2 } else { 2 })
	assert values == [2, 1, 0]

	ordered := values.sorted_with_compare(fn (left &int, right &int) int {
		return unsafe { *left - *right }
	})
	assert ordered == [0, 1, 2]
}

fn divide(numerator f64, denominator f64) f64 {
	return numerator / denominator
}

fn test_sort_nan_last() {
	nan := divide(0, 0)
	mut values := [nan, 2.0, -3.0, nan, 1.0]
	values.sort()
	assert values[0] == -3.0 && values[1] == 1.0 && values[2] == 2.0
	assert values[3] != values[3] && values[4] != values[4]
}

struct Rank {
	score int
mut:
	seen bool
}

fn test_sort_pointer_slots() {
	mut entries := [&Rank{score: 9}, &Rank{score: 2}]
	entries.sort_with_compare(fn (mut a &Rank, mut b &Rank) int {
		a.seen = true
		b.seen = true
		return a.score - b.score
	})
	assert entries[0].score == 2 && entries[1].score == 9
	assert entries[0].seen && entries[1].seen
}

fn test_nested_sort_bindings() {
	rows := [[7, 3], [8, 1], [9, 2]]
	ordered := rows.sorted(a.sorted(a < b)[0] < b.sorted(a < b)[0])
	assert ordered == [[8, 1], [9, 2], [7, 3]]
	assert rows == [[7, 3], [8, 1], [9, 2]]
}
