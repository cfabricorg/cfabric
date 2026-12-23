@[has_globals]
module global_arrays_test

type DecodeFn = fn () int

struct Format {
	decode DecodeFn @[required]
	magic  []int
}

__global (
	registered_formats []Format
)

__global tags = []int{}

fn decode() int {
	return 42
}

fn register_format(magic int) {
	registered_formats << Format{decode: decode, magic: [magic]}
	tags << magic
}

fn test_dynamic_global_arrays() {
	assert registered_formats.len == 0 && tags.len == 0
	register_format(10)
	first := registered_formats[..1]
	for i in 11 .. 30 {
		register_format(i)
	}
	assert first.len == 1 && first[0].magic[0] == 10
	assert registered_formats.len == 20 && tags.len == 20
	for i, format in registered_formats {
		assert format.decode() == 42
		assert format.magic[0] == tags[i] && tags[i] == 10 + i
	}
}

__global fixed_items = [5, 9]!

fn test_typed_element_addresses() {
	p := &fixed_items[1]
	assert *p == 9
	values := [1, 2]!
	assert &values[0] != &values[1]
	assert *(&values[0]) == 1
}

struct GlobalCounter {
mut:
	value int
}

fn global_identity[T](initial T) T {
	return initial
}

__global (
	counter = global_identity[GlobalCounter](GlobalCounter{value: 4})
	ordered = global_identity([2, 1]).sorted()
)

fn test_global_call_initializers() {
	mut slot := unsafe { &counter }
	slot.value++
	assert counter.value == 5
	assert ordered == [1, 2]
}

struct OrderedDefaults {
mut:
	items []int = global_identity[[]int]([1, 3, 2]).sorted(a > b)
}

fn test_chained_field_default() {
	mut first := OrderedDefaults{}
	first.items[0] = 9
	second := OrderedDefaults{}
	assert second.items == [3, 2, 1]
}

struct GlobalStore {
mut:
	current GlobalCounter
	slots   [2]int
}

__global (
	store = GlobalStore{}
	current_ref = &store.current
	slot_ref = &store.slots[1]
)

fn test_global_subobject_addresses() {
	current_ref.value = 6
	assert store.current.value == 6
	store.slots[1] = 8
	assert unsafe { *slot_ref } == 8
}

__global (
	last_count !int
	last_text !string
)

fn maybe_count(valid bool) !int {
	if !valid {
		return error('missing')
	}
	return 17
}

fn test_result_storage() {
	assert last_count == none
	last_count = 2
	assert last_count or { 0 } == 2
	last_count = none
	assert last_count == none
	last_text = 'a\x00b'
	assert (last_text or { '' }).len == 3
	last_count = maybe_count(false)
	assert last_count or { 23 } == 23
	last_count = maybe_count(true)
	assert last_count or { 0 } == 17
}

__global ranks_ref = &map[string]int{'first': 1}

fn test_global_map_reference() {
	assert (*ranks_ref)['first'] == 1
}

struct CounterRoot {
	link &GlobalCounter
}

fn new_root() CounterRoot {
	return CounterRoot{link: &GlobalCounter{value: 42}}
}

const initial_root = new_root()

__global active_root = initial_root

struct CounterView {
	counter &GlobalCounter = active_root.link
}

fn test_field_default_reads_inferred_global() {
	assert CounterView{}.counter.value == 42
}

type Adjust = fn (int) int

fn increase(n int) int {
	return n + 1
}

fn decrease(n int) int {
	return n - 1
}

__global adjust = Adjust(increase)

fn test_global_callback() {
	slot := &adjust
	assert adjust(8) == 9
	adjust = decrease
	f := unsafe { *slot }
	assert f(8) == 9
	assert adjust(8) == 7
	mut local := Adjust(increase)
	address := voidptr(&local)
	link := &local
	local = decrease
	assert address == &local
	assert &local == address
	copied := unsafe { *link }
	assert copied(8) == 9
}
