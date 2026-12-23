@[has_globals]
module interfaces_test

interface Context {}

fn equal_contexts(left Context, right Context) bool {
	return left == right
}

struct BoxedText {
	text string
}

type ContextPointer = &Context

fn test_interface_reference_equality() {
	a := Context(BoxedText{'same'})
	b := Context(BoxedText{'same'})
	c := Context(BoxedText{'other'})
	pa := &a
	pb := &b
	assert pa == b && b == pa
	assert pa == pb && pa != c
	assert ContextPointer(&a) == ContextPointer(&b)
}

fn test_dynamic_interface_equality() {
	assert equal_contexts(BoxedText{'same'}, BoxedText{'same'})
	assert !equal_contexts(BoxedText{'same'}, BoxedText{'other'})
	assert !equal_contexts(BoxedText{'same'}, 'same')
	assert equal_contexts('same', 'sa' + 'me')
	assert !equal_contexts(0, false)
	assert equal_contexts(0.0, -0.0)
	values := [Context(BoxedText{'one'}), Context(BoxedText{'two'})]
	assert values.index(Context(BoxedText{'two'})) == 1
	assert Context(BoxedText{'other'}) !in values
}

interface Named {
	name string
}

@[heap]
interface Linked {
mut:
	name string
	next ?&Linked
}

@[heap]
struct Link implements Linked {
mut:
	name string
	next ?&Linked
}

fn connect(mut first Link, mut second Linked) {
	first.next = second
	second.next = first
}

fn test_heap_interface_links() {
	mut first := &Link{name: 'first'}
	mut second := &Link{name: 'second'}
	connect(mut first, mut second)
	first.name = 'changed'
	assert first.next?.name == 'second'
	assert second.next?.name == 'changed'
	next := first.next or { panic('missing link') }
	if next.next != none {
		assert next.next.name == 'changed'
	} else {
		assert false
	}
	second.next = none
	assert second.next == none
}

interface Measured {
	Named
	total() int
mut:
	samples [2]int
	count int
}

struct Meter implements Named, Measured {
	prefix bool
mut:
	count int
	name string
	samples [2]int
}

fn (meter &Meter) total() int {
	return meter.count + meter.samples[1]
}

fn test_interface_fields_share_the_receiver() {
	mut meter := &Meter{name: 'first', count: 2}
	mut view := Measured(meter)
	name := Named(view)
	meter.name = 'next'
	assert name.name == 'next'
	view.count += 3
	view.samples[1] = 4
	assert meter.count == 5 && meter.samples[1] == 4
	assert view.total() == 9
	copy := Measured(*meter)
	meter.count = 6
	assert copy.count == 5 && view.count == 6
	absent := unsafe { &Meter(nil) }
	assert Named(absent).name == ''
}

interface Source[T] {
	get() T
}

struct BoxedValue[T] implements Source[T] {
	value T
}

fn (box &BoxedValue[T]) get() T {
	return box.value
}

fn source_for[T](value T) Source[T] {
	return BoxedValue[T]{value}
}

fn test_generic_interface_dispatch() {
	numbers := source_for(42)
	labels := Source[string](BoxedValue[string]{'ready'})
	assert numbers.get() == 42
	assert labels.get() == 'ready'
	assert numbers is BoxedValue[int]
}

struct ContextSlot {
	data ?Context
}

struct State {
	mut:
	count int
}

interface Counter {
	read() int
mut:
	increase(by int) !
}

fn (state &State) read() int {
	return state.count
}

fn (mut state State) increase(by int) ! {
	if by < 0 {
		return error('negative increment')
	}
	state.count += by
}

__global shared_state &State
__global shared_counter &Counter

fn retain_context(context Context) ContextSlot {
	return ContextSlot{data: context}
}

fn choose_context(flag bool) Context {
	return match flag {
		true { 42 }
		false { 'empty' }
	}
}

fn test_empty_interface() {
	assert choose_context(true) is int
	assert choose_context(false) is string
	slot := retain_context(42)
	value := slot.data or { panic('missing context') }
	assert value is int && value !is string
	assert (value as int) == 42
	text := Context('text')
	assert text is string && (text as string) == 'text'
	ref := retain_context(shared_state).data or { panic('missing state') }
	assert ref is State && ref is &State
	assert (ref as &State) == shared_state
	assert ContextSlot{}.data == none
}

fn context_reference[T](context Context) ?&T {
	if context is T {
		return context
	}
	return none
}

fn test_interface_narrowing() {
	state := &State{count: 42}
	context := Context(state)
	assert context is State && context.count == 42
	assert (context_reference[State](context) or { panic('missing context') }) == state
	assert context_reference[State](Context(7)) == none
	count := Context(40)
	assert count is int && count + 2 == 42
}

fn test_interface_methods() {
	mut state := State{count: 2}
	ref := unsafe { &state }
	mut counter := Counter(ref)
	copied := counter
	assert counter.read() == 2
	counter.increase(40) or { panic(err.msg()) }
	assert copied.read() == 42 && state.count == 42
	counter.increase(-1) or { assert err.msg() == 'negative increment' }
	assert counter.read() == 42
}

struct Samples {
	values []int
}

fn (sample Samples) read() int {
	return sample.values[0]
}

fn load_samples() !Reader {
	return Samples{values: [42]}
}

fn test_value_interface() {
	mut state := State{count: 2}
	mut counter := Counter(state)
	state.count = 8
	counter.increase(40) or { panic(err.msg()) }
	assert counter.read() == 42 && state.count == 8

	sample := load_samples() or { panic(err.msg()) }
	assert sample is Samples && sample.read() == 42
	assert (sample as Samples).values[0] == 42
}

fn make_counter(state &State) &Counter {
	return &Counter(state)
}

fn test_interface_reference() {
	mut state := &State{count: 2}
	mut counter := make_counter(state)
	assert counter.read() == 2
	counter.increase(40) or { panic(err.msg()) }
	assert state.count == 42
	unsafe { C.free(counter) }
}

fn test_global_interface_reference() {
	state := &State{count: 2}
	shared_counter = make_counter(state)
	shared_counter.increase(40) or { panic(err.msg()) }
	assert shared_counter.read() == 42
	assert state.count == 42
	unsafe { C.free(shared_counter) }
	shared_counter = unsafe { nil }
}

interface Reader {
	read() int
}

struct Device {}

interface UnsafeReader {
	@[unsafe]
	read() int
}

@[unsafe]
fn (device &Device) read() int {
	return 7
}

fn test_unsafe_interface_method() {
	device := &Device{}
	value := UnsafeReader(device)
	assert unsafe { value.read() } == 7
}
interface ByteSource {
mut:
	read(mut buffer []u8) !int
}

struct FilledByte {
	value u8
}

fn (source &FilledByte) read(mut buffer []u8) !int {
	buffer[0] = source.value
	return 1
}

fn (mut source ByteSource) read_twice(mut buffer []u8) !int {
	first := source.read(mut buffer)!
	second := source.read(mut buffer)!
	return first + second
}

fn read_source(mut source ByteSource, mut buffer []u8) !int {
	return source.read(mut buffer)
}

fn test_read_only_receiver_implements_mutable_interface() {
	mut source := ByteSource(&FilledByte{value: 42})
	mut buffer := [u8(0)]
	count := source.read(mut buffer) or { panic(err.msg()) }
	assert count == 1 && buffer[0] == 42
	twice := source.read_twice(mut buffer) or { panic(err.msg()) }
	assert twice == 2 && buffer[0] == 42
	mut concrete := &FilledByte{value: 17}
	direct := read_source(mut concrete, mut buffer) or { panic(err.msg()) }
	assert direct == 1 && buffer[0] == 17
}

interface CounterOutput {
mut:
	add(int)
}

struct CountWriter {
mut:
	total int
}

fn (mut writer CountWriter) add(value int) {
	writer.total += value
}

fn write_value(mut output CounterOutput, value int) {
	output.add(value)
}

fn write_through(mut output CounterOutput) {
	value := 42
	label := 'amount ${value}'
	assert label == 'amount 42'
	write_value(mut output, value)
}

fn test_mutable_value_as_short_interface_argument() {
	mut writer := CountWriter{}
	write_through(mut writer)
	assert writer.total == 42
}

fn boxed_numbers() Context {
	return Context([1, 2, 3])
}

fn test_array_payload_outlives_function() {
	value := boxed_numbers()
	assert value is []int
	assert (value as []int) == [1, 2, 3]
}

const default_text_box = &BoxedText{'default'}

fn test_reference_constant() {
	assert default_text_box.text == 'default'
}

fn test_interface_array_string() {
	values := [Context('hello'), Context([1, 2]), Context(true)]
	assert values.str() == "[Context('hello'), Context([1, 2]), Context(true)]"
}

struct CounterSlot {
mut:
	value int
}

fn update_slot(mut slot &CounterSlot) {
	slot.value++
	slot = &CounterSlot{value: 20}
}

fn test_temporary_pointer_slot() {
	mut counter := CounterSlot{}
	update_slot(mut &counter)
	assert counter.value == 1
}

struct CounterPadding {
	padding i64
}

struct CounterHolder {
	CounterPadding
	CounterSlot
}

fn (mut c CounterSlot) increment() {
	c.value++
}

interface Incrementer {
mut:
	increment()
}

fn test_embedded_receiver_offset() {
	mut holder := CounterHolder{padding: 7}
	mut counter := Incrementer(&holder)
	counter.increment()
	assert holder.padding == 7
	assert holder.value == 1
}

interface SpreadValue {}

fn test_interface_array_spread() {
	items := ['one', 'two']
	mut values := []SpreadValue{}
	values << items
	values.insert(0, ...items)
	values << ...items
	assert values.len == 5
	assert values[0] == 'one'
	assert values[2] == items
	assert values[4] == 'two'
}

interface ArrayInfo {
	data voidptr
	len  int
}

fn test_array_interface_shares_data_with_a_separate_header() {
	mut numbers := []int{len: 1, cap: 3}
	info := ArrayInfo(numbers)
	assert info.data == numbers.data
	numbers[0] = 42
	numbers << 7
	assert info.len == 1
	assert unsafe { *(&int(info.data)) } == 42
}

struct InterfaceBatch {
	items []Context
}

fn test_mutable_iteration_over_interface_field() {
	mut batch := InterfaceBatch{[Context(4)]}
	mut count := 0
	for mut item in batch.items {
		assert (item as int) == 4
		count++
	}
	assert count == 1
}

interface Printable {
	str() string
}

enum Priority as u8 {
	normal
	high
}

fn (p &Priority) str() string {
	return 'priority ${u8(*p)}'
}

struct Ticket {
	priority &Priority
}

fn test_generated_interface_str() {
	priority := Priority.high
	ticket := Ticket{&priority}
	boxed := Printable(ticket)
	assert boxed.str() == 'Ticket{
    priority: priority 1
}'
}

interface RangeState {
	read() i64
mut:
	advance()
}

enum Distance as i64 {
	near = 1
	far = 0x100000002
}

fn (d Distance) read() i64 {
	return i64(d)
}

fn (mut d Distance) advance() {
	d = .far
}

fn test_enum_interface_storage() {
	mut state := RangeState(Distance.near)
	assert state.read() == 1
	state.advance()
	assert state.read() == 4294967298
	assert state as Distance == .far
}

type Marks = []int

struct Scores {
	rounds []Marks
}

fn test_boxed_array_alias_display() {
	scores := Scores{[Marks([2, 4])]}
	assert scores.str() == 'Scores{
    rounds: [Marks([2, 4])]
}'
	assert Printable(scores).str() == 'Scores{
    rounds: [[2, 4]]
}'
}

fn print_value(value Printable) string {
	return value.str()
}

fn test_generated_scalar_str() {
	assert print_value('value') == 'value'
	assert print_value(123) == '123'
	assert print_value(false) == 'false'
	assert print_value(f64(1.25)) == '1.25'
	assert print_value(Priority.high) == 'priority 1'
}

struct MutableSeries {
mut:
	pair [2]int
	data []int
}

fn change_series(mut series MutableSeries) {
	series.pair[1] = 9
}

fn test_write_through_smartcast_interface() {
	mut boxed := Context(MutableSeries{data: [1]})
	if mut boxed is MutableSeries {
		boxed.pair[0] = 4
		boxed.data << 2
	}
	if mut boxed is MutableSeries {
		assert boxed.pair[0] == 4 && boxed.data == [1, 2]
	} else {
		assert false
	}
	mut series := &MutableSeries{}
	mut linked := Context(series)
	if mut linked is &MutableSeries {
		change_series(mut linked)
		linked.pair[0] = 7
	}
	assert series.pair[0] == 7 && series.pair[1] == 9
}

type Reading = int

fn test_interface_alias_identity() {
	n := Context(Reading(3))
	assert n.type_name() == 'Reading'
	assert (n as int) == 3
	assert n is Reading && n is int
	for series in [Context([Reading(5)]), Context([5])] {
		assert series is []Reading && series is []int
		assert series !is [1]int
		match series {
			[]int { assert series[0] == 5 }
			else { assert false }
		}
	}
}

fn context_text_match(item Context) BoxedText {
	return match item {
		BoxedText { item }
		else { BoxedText{'missing'} }
	}
}

fn context_text_if(item Context) BoxedText {
	return if item is BoxedText { item } else { BoxedText{'missing'} }
}

fn test_interface_smartcast_yields_struct_in_value_branches() {
	for item in [Context(&BoxedText{'one'}), Context(BoxedText{'two'}), Context(0)] {
		want := if item is BoxedText { item.text } else { 'missing' }
		assert context_text_match(item).text == want
		assert context_text_if(item).text == want
	}
}

interface HasText {
	text string
	width() int
}

fn (box BoxedText) width() int {
	return box.text.len
}

fn context_width(item Context) int {
	return match item {
		HasText { item.width() }
		else { -1 }
	}
}

fn test_dynamic_interface_cast() {
	item := Context(&BoxedText{'word'})
	assert item is HasText
	assert context_width(item) == 4
	assert context_width(Context(42)) == -1
	other := Context('text')
	assert other !is HasText
	view := item as HasText
	assert view.text == 'word'
	assert view.width() == 4
}

fn context_text_pointer(item Context) &HasText {
	return item as &HasText
}

fn test_converted_interface_pointer_outlives_cast() {
	first := context_text_pointer(Context(BoxedText{'one'}))
	second := context_text_pointer(Context(BoxedText{'second'}))
	assert first.text == 'one'
	assert first.width() == 3
	assert second.width() == 6
}

type ItemText = BoxedText
type OtherText = ItemText
type CountFn = fn (int) int
type AliasCountFn = fn (int) int

interface TextFactory {
	make(text BoxedText) BoxedText
	counter() ?CountFn
}

struct FactoryImpl {}

fn (_ FactoryImpl) make(text ItemText) OtherText {
	return OtherText{text: text.text}
}

fn (_ FactoryImpl) counter() ?AliasCountFn {
	return fn (n int) int {
		return n + 1
	}
}

fn test_alias_interface_signatures() {
	factory := TextFactory(FactoryImpl{})
	assert factory.make(BoxedText{'hello'}).text == 'hello'
	count := factory.counter() or { panic('missing counter') }
	assert count(6) == 7
}

interface NextItem {
	next_pair() (NextItem, int)
	next_option() ?NextItem
	number() int
}

struct SequenceEntry {
	n int
}

fn (item SequenceEntry) next_pair() (NextItem, int) {
	return SequenceEntry{item.n + 1}, item.n
}

fn (item SequenceEntry) next_option() ?NextItem {
	return NextItem(SequenceEntry{item.n + 1})
}

fn (item SequenceEntry) number() int {
	return item.n
}

fn test_recursive_interface_result_layout() {
	first := NextItem(SequenceEntry{10})
	second, previous := first.next_pair()
	assert previous == 10
	assert second.number() == 11
	third := second.next_option() or { panic('missing next item') }
	assert third.number() == 12
}

fn checked_context_text(item Context) string {
	assert item is BoxedText
	return item.text
}

fn matched_context_text(item &Context) string {
	return match item {
		BoxedText { item.text }
		else { 'missing' }
	}
}

fn test_interface_assert_and_pointer_match() {
	item := Context(BoxedText{'word'})
	assert checked_context_text(item) == 'word'
	assert matched_context_text(&item) == 'word'
	other := Context('text')
	assert matched_context_text(&other) == 'missing'
}

struct NamedPoint {
	x int
}

fn (point &NamedPoint) str() string {
	return 'p${point.x}'
}

fn test_interface_str_preserves_boxed_pointer() {
	for i, item in [Context(&NamedPoint{1}), Context(NamedPoint{2})] {
		want := if i == 0 { '&p1' } else { 'p2' }
		if item is NamedPoint {
			assert item.str() == want
			assert (item as NamedPoint).str() == want
			assert (item as Printable).str() == '&p${item.x}'
		} else {
			assert false
		}
	}
	assert Printable(&NamedPoint{3}).str() == 'p3'
}

struct OptionalPrinter {
	printer Printable
}

fn test_unsafe_nil_interface_clears_the_header() {
	mut calls := 0
	holder := OptionalPrinter{
		printer: unsafe {
			calls++
			nil
		}
	}
	assert calls == 1
	assert holder.printer.type_idx() == 0
	bytes := unsafe { voidptr(&holder.printer).vbytes(int(sizeof(Printable))) }
	assert bytes.all(it == 0)
}

fn read_text_width(view &HasText) int {
	return view.width()
}

fn test_struct_value_as_interface_pointer_argument() {
	box := BoxedText{'local'}
	assert read_text_width(box) == 5
	assert read_text_width(BoxedText{'literal'}) == 7
}

type DisplayLabel = string

fn (label DisplayLabel) display() string {
	return label
}

interface LabelView {
	display() string
}

fn read_label(mut view LabelView) LabelView {
	return *view
}

fn test_scalar_alias_interface_receiver() {
	mut label := LabelView(DisplayLabel('hello'))
	assert read_label(mut label).display() == 'hello'
}

interface CountField {
mut:
	n int
}

interface CountSnapshot {
	n int
}

struct FieldCounter {
mut:
	n int
}

fn test_mutable_interface_field_borrows_local() {
	mut counter := FieldCounter{1}
	mut view := CountField(counter)
	snapshot := CountSnapshot(counter)
	counter.n = 2
	assert view.n == 2
	assert snapshot.n == 1
	view.n = 3
	assert counter.n == 3
}

fn (mut field CountField) increment() {
	field.n = field.n + 1
}

fn (field CountField) count_value() int {
	return field.n
}

interface LabeledCount {
	label string
	CountField
}

interface EmbeddedCount {
	LabeledCount
}

struct LabeledCounter {
	label string
mut:
	n int
}

fn test_embedded_interface_method_uses_parent_fields() {
	mut counter := LabeledCounter{label: 'count', n: 3}
	mut view := EmbeddedCount(counter)
	view.increment()
	assert view.count_value() == 4
	assert counter.n == 4
	assert view.label == 'count'
}

interface ValueSource[T] {
	value_of() T
}

interface ChildSource[T] {
	ValueSource
}

interface OuterSource[T] {
	ChildSource
}

struct NumberSource {}

fn (_ NumberSource) value_of() int {
	return 42
}

fn test_embedded_generic_interface_arguments() {
	source := OuterSource[int](NumberSource{})
	assert source.value_of() == 42
}

fn count_from_optional_view(view ?CountSnapshot) int {
	if view != none {
		counter := unsafe { &FieldCounter(view) }
		return counter.n
	}
	return -1
}

fn test_optional_interface_pointer_cast() {
	view := CountSnapshot(&FieldCounter{9})
	assert count_from_optional_view(view) == 9
	assert count_from_optional_view(none) == -1
}
