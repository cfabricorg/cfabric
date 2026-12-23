@[has_globals]
module record_pointers_test

__global head &Link
__global active_link = ?&Link(none)

struct Link {
mut:
	next &Link = unsafe { nil }
}

struct LinkOf[T] {
	value T
	next  &LinkOf[T] = unsafe { nil }
}

fn forward(link &Link) &Link {
	return link
}

fn (link &Link) tail() &Link {
	return link.next
}

fn (link Link) terminal() bool {
	return link.next == unsafe { nil }
}

fn make_link[T](value T) LinkOf[T] {
	return LinkOf[T]{ value: value }
}

fn test_record_pointer_types() {
	assert head == unsafe { nil }
	assert forward(head) == unsafe { nil }
	assert Link{}.next == unsafe { nil }
	generic := make_link[int](7)
	assert generic.value == 7 && generic.next == unsafe { nil }
	assert generic.next == nil && nil == generic.next
	node := &Link{}
	assert node != nil && nil != node
}

fn test_global_optional_pointer() {
	assert active_link == none
	mut link := Link{}
	reference := unsafe { &link }
	active_link = reference
	saved := active_link
	active_link = none
	assert (saved or { panic('missing link') }) == reference
	if current := saved {
		assert current.tail() == unsafe { nil }
		assert current.terminal()
		assert current.next == unsafe { nil }
	} else {
		assert false
	}
	assert active_link == none
}

@[heap]
struct ReferencedRows {
	rows [][]string
	name string = 'kept'
}

fn make_referenced_rows(word string) !&ReferencedRows {
	mut rows := [['first']]
	rows << [word]
	return &ReferencedRows{rows: rows}
}

fn test_record_reference_literal() {
	first := make_referenced_rows('one') or { panic(err.msg()) }
	second := make_referenced_rows('two') or { panic(err.msg()) }
	assert first != second && first.name == 'kept'
	assert first.rows == [['first'], ['one']]
	assert second.rows == [['first'], ['two']]
	generic := &LinkOf[int]{value: 7}
	assert generic.value == 7 && generic.next == unsafe { nil }
	assert (&LinkOf[int]{value: 8}).value == 8
}

struct LinkStore {
	links []LinkOf[int]
}

struct LinkView {
	source &LinkStore
}

fn test_address_through_record_reference_field() {
	view := &LinkView{ source: &LinkStore{ links: [make_link(10), make_link(20)] } }
	link := &view.source.links[1]
	assert link.value == 20
	assert &view.source.links[0] != link
}

struct WordPair {
mut:
	low  u64
	high u64
}

struct ReferenceDefaults {
	ptr &WordPair = &WordPair{low: 11}
}

fn test_record_reference_defaults_are_independent() {
	first := ReferenceDefaults{}
	second := ReferenceDefaults{}
	assert first.ptr.low == 11 && second.ptr.low == 11
	assert first.ptr == second.ptr
	assert voidptr(first.ptr) != voidptr(second.ptr)
}

fn equal_nodes[T](left T, right T) bool {
	return left == right
}

fn same_node[T](left &T, right &T) bool {
	return left == right
}

fn test_struct_pointer_equality() {
	a := &WordPair{low: 11}
	b := &WordPair{low: 11}
	c := &WordPair{low: 12}
	missing := unsafe { &WordPair(nil) }
	assert a == b && a != c
	assert equal_nodes(a, b) && !same_node(a, b) && same_node(a, a)
	assert a != missing && missing != a && missing == missing
	left := WordPair{}
	right := WordPair{}
	unsafe { assert &left != &right }
}

const words = [u64(0), u64(5), u64(9)]

fn test_record_reference_dereference() {
	index := u32(1)
	mut pair := unsafe { *(&WordPair(&words[index])) }
	assert pair.low == 5 && pair.high == 9
	pair.low = 11
	assert words[index] == 5

	reference := &WordPair{low: 2, high: 3}
	copied := *reference
	assert copied.low == 2 && copied.high == 3
}

struct Counter {
mut:
	value int
}

fn (mut counter Counter) add(amount int) {
	counter.value += amount
}

fn increment(mut counter Counter) {
	counter.add(1)
}

fn new_counter() &Counter {
	return &Counter{value: 41}
}

fn increment_and_read(mut counter Counter) int {
	increment(mut counter)
	return counter.value
}

fn test_mutable_record_factory_argument() {
	assert increment_and_read(mut new_counter()) == 42
}

fn test_mutable_reference_iteration_over_slice() {
	values := [&Counter{value: 1}, &Counter{value: 2}]
	for mut value in values[1..] {
		value.add(40)
		value = &Counter{value: 99}
		assert value.value == 99
	}
	assert values[0].value == 1 && values[1].value == 42
}

fn test_mutable_record_reference_method() {
	mut counter := &Counter{value: 1}
	alias := counter
	counter.add(4)
	assert alias.value == 5
	increment(mut counter)
	assert alias.value == 6
}

struct Holder {
mut:
	counter &Counter
}

fn test_mutable_record_reference_field() {
	mut holder := Holder{counter: &Counter{value: 1}}
	view := holder.counter
	increment(mut holder.counter)
	holder.counter.add(3)
	assert view.value == 5
	holder.counter.value = 42
	assert view.value == 42
}

struct Row {
	items []Counter
	label ?string
}

fn test_record_field_equality() {
	assert Counter{} == Counter{value: 0}
	assert Counter{value: 1} != Counter{}
	assert Row{} == Row{}
	assert Row{label: 'item'} != Row{}
	assert Row{label: 'item'} == Row{label: 'item'}
	assert Row{items: [Counter{value: 2}]} == Row{items: [Counter{value: 2}]}
	assert Row{items: [Counter{value: 2}]} != Row{items: [Counter{value: 9}]}
}

fn test_write_through_scalar_reference() {
	mut value := Counter{value: 1}
	reference := &value.value
	unsafe { *reference = 42 }
	assert value.value == 42
}

@[heap]
struct ParentRecord {
mut:
	count int
}

struct ChildRecord {
	parent &ParentRecord
}

fn (mut parent ParentRecord) child() ChildRecord {
	assert &parent == ChildRecord{parent: parent}.parent
	return ChildRecord{parent: parent}
}

fn build_child() ChildRecord {
	mut parent := ParentRecord{count: 2}
	child := parent.child()
	parent.count = 42
	return child
}

fn test_heap_receiver_reference() {
	child := build_child()
	assert child.parent.count == 42
}

@[heap]
struct CounterTable {
mut:
	values [2]Counter
}

fn (mut table CounterTable) update(index int) {
	mut counter := &table.values[index]
	counter.add(42)
}

fn test_array_field_element_reference() {
	mut table := &CounterTable{}
	table.update(1)
	assert table.values[0].value == 0 && table.values[1].value == 42
}

struct RowCounter {
	base int
}

fn (counter &RowCounter) count(row &Row) int {
	return counter.base + row.items.len
}

fn (counter &RowCounter) forward_count(row &Row) int {
	return counter.count(row)
}

fn (row &Row) item_count() int {
	return row.items.len
}

fn measure_row(extra int, row &Row) int {
	return extra + row.items.len
}

fn (counter &RowCounter) measure(row &Row, extra int) int {
	return counter.base + measure_row(extra, row) + row.item_count()
}

fn measure_through(counter &RowCounter, row &Row) int {
	return counter.measure(row, 3)
}

fn preserve_row(row &Row) &Row {
	return row
}

struct NamedRow {
	label string
}

fn upper_name(row &NamedRow) string {
	return row.label[1..].to_upper()
}

fn new_row_reference(value int) &Row {
	row := Row{items: [Counter{value: value}]}
	return preserve_row(row)
}

fn test_implicit_record_borrow() {
	counter := RowCounter{base: 10}
	row := Row{items: [Counter{value: 7}, Counter{value: 11}]}
	assert counter.count(row) == 12
	assert counter.forward_count(row) == 12
	assert counter.measure(&row, 3) == 17
	assert measure_through(&counter, &row) == 17
	named := NamedRow{label: '.txt'}
	assert upper_name(&named) == 'TXT'
	first := new_row_reference(21)
	second := new_row_reference(42)
	assert first.items[0].value == 21 && second.items[0].value == 42
}

struct CallbackRef {
	call &fn (int) int = unsafe { nil }
}

struct CallbackStorage {
	call fn (int) int
}

fn test_indirect_callback_field() {
	s := CallbackStorage{call: fn (x int) int { return x + 3 }}
	r := CallbackRef{call: &s.call}
	assert r.call(2) == 5
	assert sizeof(&&&int) == sizeof(voidptr)
}

struct Point {
	x int
}

fn test_struct_pointer_value_equality() {
	p := &Point{1}
	value := Point{1}
	absent := unsafe { &Point(nil) }
	assert p == value
	assert value == p
	assert Point{2} != p
	assert absent != value
	assert value != absent
}

struct WriteCounter {
mut:
	writes int
}

struct WriteView {
	counter &WriteCounter
}

fn (view WriteView) mark() string {
	unsafe { view.counter.writes++ }
	return 'marked'
}

fn test_unsafe_write_through_pointer_field() {
	mut counter := WriteCounter{}
	view := WriteView{&counter}
	assert true, view.mark()
	assert counter.writes == 0
	assert view.mark() == 'marked'
	assert counter.writes == 1
}

fn test_fixed_array_cast_to_pointer_table() {
	table := unsafe { &&char([c'first', c'second', nil]!) }
	assert unsafe { cstring_to_vstring(*table) } == 'first'
}

struct ClickCount {
mut:
	hits int
}

fn register_click[T](_ T, receiver voidptr) {
	mut current := unsafe { &ClickCount(receiver) }
	current.hits++
}

fn (mut c ClickCount) click() {
	register_click('clicked', c)
}

fn test_mutable_receiver_as_voidptr() {
	mut count := &ClickCount{}
	count.click()
	assert count.hits == 1
}

struct LinkSlot {
mut:
	next &LinkSlot = unsafe { nil }
}

fn save_link(mut item LinkSlot, slot &&LinkSlot) u64 {
	assert item != unsafe { nil }
	unsafe {
		*slot = (item)
	}
	return u64((item))
}

fn test_mutable_parameter_reference() {
	mut head := &LinkSlot{}
	mut tail := &LinkSlot{}
	assert save_link(mut tail, &head.next) == u64(tail)
	assert head.next == tail
}

__global sequence = 5

fn next_index(mut calls Counter) int {
	calls.value++
	return 1
}

fn test_postfix_values() {
	first := sequence++
	mut counter := Counter{}
	counter.value = sequence++
	assert first == 5 && counter.value == 6 && sequence == 7
	old := counter.value--
	assert old == 6 && counter.value == 5
	mut calls := Counter{}
	mut values := [10, 20]
	prev := values[next_index(mut calls)]++
	assert prev == 20 && values[1] == 21 && calls.value == 1
	mut ptr := unsafe { &values[0] }
	unsafe {
		start := ptr++
		assert *start == 10 && *ptr == 21
	}
}

struct PointerPair {
	left  int
	right int
}

fn test_pointer_offsets() {
	values := [PointerPair{1, 2}, PointerPair{3, 4}, PointerPair{5, 6}]
	unsafe {
		start := &values[0]
		mut p := 2 + start
		assert p.right == 6
		assert p - start == 2 && start - p == -2
		p--
		assert p.left == 3
		p -= 1
		assert p.right == 2
	}
}

fn write_nested_ref(value int, dst &&&int) {
	unsafe {
		***dst = value
	}
}

fn test_nested_reference_arguments() {
	mut n := 0
	write_nested_ref(17 + 3, n)
	assert n == 20
	ptr := &n
	write_nested_ref(41, ptr)
	assert n == 41
}

struct RefEntry {
	id int
}

interface EntryReader {
	read_id() int
}

fn (entry RefEntry) read_id() int {
	return entry.id
}

fn read_indirect(entry &&RefEntry) int {
	return (**entry).id
}

fn updated_entries(base RefEntry, i int) []&&&EntryReader {
	return [RefEntry{ ...base, id: i }]
}

fn test_nested_record_references() {
	base := RefEntry{ id: -1 }
	assert read_indirect(RefEntry{ ...base, id: 12 }) == 12
	mut entries := []&&&EntryReader{}
	for i in 0 .. 4 {
		entries << updated_entries(base, i)
	}
	for i, entry in entries {
		reader := ***entry
		assert reader.read_id() == i
	}
	assert base.id == -1
}

fn test_grouped_pointer_writes() {
	mut entries := [3, 10, 7]
	unsafe {
		mut cursor := &entries[0]
		(*cursor) = 4
		(*cursor) *= 2
		(*(cursor + 1)) -= 3
		mut outer := &cursor
		(*outer) = &entries[2]
		(*cursor) += 5
	}
	assert entries == [8, 7, 12]
}

type FlagBits = u64
fn (mut bits FlagBits) clear(mask int) {
	unsafe { (*bits) &= ~mask }
}
fn test_mutable_alias_bits() {
	mut bits := FlagBits(15)
	bits.clear(3)
	assert bits == FlagBits(12)
}

struct PointerItem {
	label string = 'new'
mut:
	count int
}

fn new_pointer_default[T]() T {
	return T{}
}

fn new_pointer_to[T]() &T {
	return &T{}
}

fn test_nested_pointer_defaults() {
	mut first := new_pointer_default[&&&PointerItem]()
	second := new_pointer_to[&PointerItem]()
	assert (***first).label == 'new'
	(***first).count = 9
	assert (***first).count == 9
	assert (**second).count == 0
	empty := new_pointer_default[&&int]()
	assert voidptr(empty) != unsafe { nil }
	assert voidptr(*empty) == unsafe { nil }
}
