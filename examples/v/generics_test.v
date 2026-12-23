struct Pair[A, B] {
	first  A
	second B
}

struct Escaped[T] {
	@type T
}

fn (entry Escaped[T]) @union(other T) []T {
	return [entry.@type, other]
}

fn test_escaped_member_names() {
	item := Escaped[int]{@type: 3}
	assert item.@union(4) == [3, 4]
}

type Transform[T] = fn (T) T
type Batch[T] = []T
type Index[T] = map[string]T

fn apply_value[T](f Transform[T], x T) T {
	return f[T](x)
}

fn (f Transform[T]) twice(x T) T {
	return f(f(x))
}

fn always[T](value T) Transform[T] {
	return fn [value] [T] (_ T) T { return value }
}

fn passthrough[T]() Transform[T] {
	return fn [T] (x T) T { return x }
}

fn test_generic_aliases() {
	assert always('saved')('ignored') == 'saved'
	assert passthrough[int]()(42) == 42
	double := Transform[int](fn (x int) int { return x * 2 })
	assert double.twice(3) == 12
	assert apply_value[int](fn (x int) int { return x * 2 }, 9) == 18
	assert apply_value[string](fn (s string) string { return s + '!' }, 'hi') == 'hi!'
	batch := Batch[int]([2, 4, 6])
	assert batch[1] == 4
	mut index := Index[string]{}
	index['x'] = 'hi'
	assert index['x'] == 'hi'
}

fn score(label string, points int) Pair[string, int] {
	return Pair[string, int]{ first: label, second: points }
}

fn identity[T](value T) T {
	return value
}

fn second_of[A, B](pair Pair[B, A]) A {
	return pair.second
}

fn first_in[T](values Batch[T]) T {
	return values[0]
}

fn test_infer_specialized_arguments() {
	pair := Pair[string, int]{'points', 12}
	assert second_of(pair) == 12
	assert second_of(Pair[int, string]{12, 'points'}) == 'points'
	assert first_in(Batch[int]([42, 43])) == 42
	assert identity(Pair[int, bool]{1, true}).second
}

fn test_generic_function_value() {
	copy_number := identity[int]
	copy_label := identity[string]
	assert copy_number(42) == 42
	assert copy_label('ok') == 'ok'
	assert apply_value[int](identity[int], 3) == 3
}

fn (entry &Pair[A, B]) second_value() B {
	return entry.second
}

fn (entry Pair[A, B]) replace[C](value C) Pair[A, C] {
	return Pair[A, C]{ first: entry.first, second: identity[C](value) }
}

fn (entry Pair[A, B]) update[C](mut target C, replacement C) {
	target = replacement
}

struct Counter {
	value int
}

fn (counter Counter) count() int {
	return counter.value
}

fn test_inferred_generic_calls() {
	entry := score('inferred', 42)
	counter := Counter{value: 42}
	assert identity(entry.first) == 'inferred'
	assert identity(42) == 42
	assert identity(counter.count()) == 42
	assert identity(i64(42)) == i64(42)
	assert identity(score('call', 42)).first == 'call'
	assert entry.replace(entry.second).second_value() == 42
	mut target := score('before', 0)
	entry.update(mut target, score('after', 43))
	assert target.first == 'after' && target.second == 43
}

fn read_reference[T](value &T) T {
	return unsafe { *value }
}

fn test_inferred_generic_reference() {
	value := 42
	assert unsafe { read_reference(&value) } == 42
}

fn replace_value[T](mut value T, next T) {
	value = next
}

fn replace_through_pointer[T](value &T, next T) {
	unsafe { replace_value(mut *value, next) }
}

fn test_mutable_generic_scalar() {
	mut value := 'first'
	replace_value(mut value, 'second')
	assert value == 'second'
	replace_through_pointer(&value, 'third')
	assert value == 'third'
	mut number := 5
	replace_value(mut number, 42)
	assert number == 42
}

fn read_reflected_reference[T](mut value T) int {
	$for item in T.fields {
		$if item.typ is int {
			return read_reference(&value.$(item.name))
		}
	}
	return 0
}

fn retained_field(value int) &int {
	counter := Counter{value: value}
	return &counter.value
}

fn test_record_field_references() {
	mut value := Counter{value: 42}
	assert read_reflected_reference(mut value) == 42
	first := retained_field(7)
	second := retained_field(9)
	assert unsafe { *first } == 7
	assert unsafe { *second } == 9
}

fn test_generic_struct_instances() {
	entry := score('round one', 42)
	assert entry.first == 'round one'
	assert entry.second == 42

	flags := Pair[bool, i64]{true, i64(9_000_000_000)}
	assert flags.first
	assert flags.second == i64(9_000_000_000)
}

fn test_generic_calls_and_methods() {
	entry := score(identity[string]('round two'), identity[int](45))
	assert entry.second_value() == 45

	updated := entry.replace[i64](i64(12_000_000_000))
	assert updated.first == 'round two'
	assert updated.second_value() == i64(12_000_000_000)
}

type Whole = int | i64
type Number = Whole | f64

struct Measurement[T Number] {
	value T
}

fn double[T Number](value T) T {
	return value + value
}

fn (entry Pair[A, B]) replace_number[C Number](value C) Pair[A, C] {
	return entry.replace[C](value)
}

fn test_generic_sum_constraints() {
	assert double[int](3) == 6
	assert double[f64](1.25) == 2.5
	measurement := Measurement[i64]{value: i64(9_000_000_000)}
	assert double[i64](measurement.value) == i64(18_000_000_000)
	entry := score('round three', 7).replace_number[f64](2.5)
	assert entry.first == 'round three' && entry.second == 2.5
}

type Count = int

enum Mode {
	idle
}

interface Counted {
	count() int
}

struct OptionalCount {
	value ?int
}

fn classify[T](value T) string {
	$if T is $alias && T.unaliased_typ is int {
		return 'integer alias'
	} $else $if T.unaliased_typ is $enum && T !is int {
		return 'enum'
	} $else $if value is Counted {
		return 'counted'
	} $else $if T is $array_fixed {
		return 'fixed array'
	} $else $if T is $array_dynamic {
		return 'array'
	} $else $if T is $option {
		return 'option'
	} $else {
		return 'other'
	}
}

fn test_comptime_type_checks() {
	assert classify[Count](Count(1)) == 'integer alias'
	assert classify[Mode](Mode.idle) == 'enum'
	assert classify[Counter](Counter{value: 1}) == 'counted'
	assert classify[[2]int]([1, 2]!) == 'fixed array'
	assert classify[[]int]([1, 2]) == 'array'
	missing := OptionalCount{}
	assert classify(missing.value) == 'option'
	assert classify[int](1) == 'other'
}

fn test_shorthand_enum_membership() {
	mode := Mode.idle
	assert mode in [.idle]
	assert !(mode !in [.idle])
}

struct Row {
	Counter
	header string
	body string
}

fn describe_fields[T](value T) string {
	mut description := ''
	$for item in T.fields {
		$if item.is_embed {
			description += 'embed:' + item.name + ';'
		} $else $if item.typ is string {
			description += item.name + '=' + value.$(item.name) + ';'
		}
	}
	return description
}

fn test_comptime_field_loop() {
	assert describe_fields[Row](Row{header: 'A', body: 'B'}) == 'embed:Counter;header=A;body=B;'
	assert describe_fields(1) == ''
}

struct Metadata {
	title string @[json: 'display title'; required]
	count int
}

fn describe_attributes[T]() string {
	mut description := ''
	$for item in T.fields {
		$if item.is_shared || item.typ is $shared {
			panic('unexpected shared field')
		}
		for attr in item.attrs {
			description += item.name + '=' + attr + ';'
		}
	}
	return description
}

fn test_comptime_field_attributes() {
	assert describe_attributes[Metadata]() == "title=json: 'display title';title=required;"
}

struct Defaults {
	value int = 5
}

struct RequiredValue {
	name string @[required]
	count int = 42
}

fn default_literal[T]() T {
	return T{}
}

fn zero_value[T]() T {
	return $zero(T)
}

fn absent_value[T]() ?T {
	return ?T{}
}

fn present_default[T]() ?T {
	return $zero(T)
}

fn named_value[T](name string) T {
	return T{name: name}
}

fn with_count[T](base T, count int) T {
	return T{...base, count: count}
}

fn test_generic_struct_literals() {
	base := named_value[RequiredValue]('example')
	assert base.count == 42
	updated := with_count(base, 9)
	assert updated.name == base.name && updated.count == 9
	assert absent_value[Defaults]() == none
	present := present_default[RequiredValue]() or { panic('missing default') }
	assert present.name == '' && present.count == 42
}

fn cast_value[T](value T) T {
	return T(value)
}

fn indirections[T]() int {
	$if T.indirections == 0 {
		return 0
	} $else $if T.indirections > 1 {
		return 2
	} $else {
		return 1
	}
}

fn test_generic_default_values() {
	assert default_literal[Defaults]().value == 5
	assert default_literal[int]() == 0
	assert default_literal[[]int]().len == 0
	assert zero_value[RequiredValue]().name == ''
	assert zero_value[Defaults]().value == 5
	assert zero_value[string]() == ''
	assert cast_value[string]('text') == 'text'
	assert cast_value[bool](true)
	assert indirections[int]() == 0
	assert indirections[&int]() == 1
	assert indirections[&&int]() == 2
}

const top_level_function_name = @FN

fn generic_function_name[T]() string {
	return @FN
}

fn test_function_name_literal() {
	assert top_level_function_name == ''
	assert @FN == 'test_function_name_literal'
	assert generic_function_name[int]() == 'generic_function_name'
}

struct Dimensions {
mut:
	width int
	height int
	label string
}

fn set_dimension(mut dimensions Dimensions, name string, value int) {
	$for field in Dimensions.fields {
		$if field.typ is int {
			if name == field.name {
				dimensions.$(field.name) = value
			}
		}
	}
}

fn test_assign_reflected_field() {
	mut dimensions := Dimensions{width: 4, height: 2, label: 'frame'}
	set_dimension(mut dimensions, 'height', 42)
	set_dimension(mut dimensions, 'label', 0)
	assert dimensions.width == 4 && dimensions.height == 42 && dimensions.label == 'frame'
}

const window_border = 2
const window_label = 'dimensions'

fn lower_value[T](first T, second T) T {
	return if first < second { first } else { second }
}

fn test_infer_generic_expression_type() {
	dimensions := Dimensions{width: 7, height: 4, label: 'frame'}
	assert identity(dimensions.width - 1 + window_border) == 8
	assert identity((dimensions.width - window_border) * dimensions.height) == 20
	assert identity(10 + 0.5) == 10.5
	assert identity(u8(6) * 2) == u8(12)
	assert identity('V' + '!') == 'V!'
	assert lower_value(lower_value(dimensions.width - 1, dimensions.height),
		dimensions.width - window_border) == 4
	assert identity(identity(7)) == 7
	assert lower_value(identity(dimensions.width), identity(dimensions.height + 1)) == 5
	assert lower_value(dimensions.width / (19 / window_label.len), window_label.len - 1) == 7
	assert identity(dimensions.label.len) == 5
	assert identity('abc'.len) == 3
}

fn test_infer_generic_from_typed_argument_after_literal() {
	fraction := f64(2.5)
	assert lower_value(0, fraction) == 0.0
	assert lower_value(2, 1.5) == 1.5
	tiny := u8(8)
	assert lower_value(6, tiny) == u8(6)
	short_fraction := f32(1.5)
	assert lower_value(1.25, short_fraction) == f32(1.25)
}

fn test_infer_generic_from_map_subscript() {
	paths := {'files': ['notes.txt']}
	name := 'files'
	assert identity(paths[name]) == ['notes.txt']
}

fn first_item[T](values []T) T {
	return values[0]
}

fn pick_item[K, V](values map[K]V, key K) V {
	return values[key]
}

fn test_infer_generic_collection_parameter() {
	paths := {'files': ['notes.txt']}
	assert first_item(pick_item(paths, 'files')) == 'notes.txt'
	words := ['report.txt']
	assert first_item(words) == 'report.txt'
}

fn optional_payload[T](value ?T) T {
	return value or { T{} }
}

fn absent_payload[F](value F) int {
	return optional_payload(F(none))
}

fn test_infer_generic_option_payload() {
	value := ?int(7)
	assert optional_payload(value) == 7
	assert absent_payload(value) == 0
}

fn type_only() Dimensions {
	panic('typeof evaluated its operand')
	return Dimensions{}
}

fn type_description[T](value T) string {
	return '${T.name}'
}

fn test_typeof_name() {
	assert typeof(type_only()).name == 'Dimensions'
	assert typeof(2 + 5).name == 'int'
	assert typeof(Count(7)).name == 'Count'
	assert type_description(Count(7)) == 'Count'
	mut types := []string{}
	$for field in Dimensions.fields {
		types << typeof(field.typ).name
	}
	assert types == ['int', 'int', 'string']
}

fn match_type[T](value T) string {
	$match T.typ {
		int { return 'integer' }
		Count { return 'alias' }
		$else {}
	}
	return $match T.unaliased_typ {
		int, i64 { 'integer' }
		$float { 'float' }
		string { value }
		$else { 'other' }
	}
}

fn test_comptime_type_match() {
	assert match_type(Count(7)) == 'alias'
	assert match_type(7) == 'integer'
	assert match_type(i64(7)) == 'integer'
	assert match_type(1.5) == 'float'
	assert match_type('text') == 'text'
	assert match_type(true) == 'other'
	mut count := 0
	$for field in Dimensions.fields {
		$match field.typ {
			int { count += 1 }
			$else {}
		}
	}
	assert count == 2
}

fn classify_pointee[T]() string {
	$if T.pointee_type is $interface {
		return 'interface'
	} $else $if T.pointee_type.pointee_type is int {
		return 'pointer to int'
	}
	return $match T.pointee_type {
		int { 'int' }
		$else { 'other' }
	}
}

fn test_comptime_pointee_type() {
	assert classify_pointee[int]() == 'other'
	assert classify_pointee[&int]() == 'int'
	assert classify_pointee[&&int]() == 'pointer to int'
	assert classify_pointee[&Counted]() == 'interface'
}

fn is_struct_type[T]() bool {
	$if T is $struct {
		return true
	} $else {
		return false
	}
}

fn match_struct_type[T]() bool {
	return $match T.typ {
		$struct { true }
		$else { false }
	}
}

fn test_comptime_struct_type_group() {
	assert is_struct_type[Pair[int, string]]() && !is_struct_type[int]()
	assert match_struct_type[Pair[int, string]]() && !match_struct_type[int]()
}

fn inferred_first[T](values []T) T {
	return values[0]
}

fn inferred_middle[T](values [3]T) T {
	return values[1]
}

fn inferred_lookup[K, V](values map[K]V, key K) V {
	return values[key]
}

fn inferred_rows[T](row []T) [][]T {
	return [row]
}

fn inferred_optional[T](value T) ?T {
	return value
}

fn literal_type_only() int {
	panic('type inference evaluated a literal element')
	return 0
}

fn test_generic_literal_arguments() {
	assert inferred_first(['text']) == 'text'
	assert inferred_first([u8(4), 5]) == u8(4)
	assert inferred_first([1, 2][1..]) == 2
	assert inferred_middle([1.0, 2.5, 3.0]!) == 2.5
	assert inferred_lookup({'numbers': [1, 2, 3]!}, 'numbers') == [1, 2, 3]!
	assert inferred_lookup(map[string]int{}, 'missing') == 0
	assert inferred_first(inferred_rows([]string{len: 1, init: 'row'})) == ['row']
	assert typeof(inferred_first([literal_type_only()])).name == 'int'

	mut number := ?f64(none)
	number = inferred_optional(2)
	assert number? == 2.0
}

fn infer_callback_result[T](f fn (int) T) T {
	return f(7)
}

fn callback_plus_one(x int) int {
	return x + 1
}

fn test_infer_callback_return_type() {
	assert infer_callback_result(callback_plus_one) == 8
	assert infer_callback_result(fn (x int) string { return x.str() }) == '7'
}

type ReflectedItem = int | string

const reflected_numbers = [typeof[int]().idx, typeof[f64]().idx]

fn reflected_element_name[T]() string {
	return typeof(typeof[T]().element_type).name
}

fn describe_item(item ReflectedItem) string {
	assert item.type_idx() == typeof[int]().idx
	return item.type_name()
}

fn test_concrete_type_metadata() {
	assert typeof(42).idx == reflected_numbers[0]
	assert typeof[f64]().idx == reflected_numbers[1]
	assert reflected_element_name[[]string]() == 'string'
	assert describe_item(42) == 'int'
	assert $typeof[string]().name == 'string'
	assert $sizeof[int]() == sizeof(int)
}

fn anonymous_field(arg struct { value int }) int {
	return arg.value
}

fn test_anonymous_layout_and_inferred_empty_branches() {
	mut pair := struct {
		value: 11
	}
	pair.value++
	assert anonymous_field(pair) == 12
	assert anonymous_field(struct { value: 5 }) == 5
	u := union { item: 3 }
	assert unsafe { u.item } == 3
	values := if pair.value > 11 { [12] } else { [] }
	assert values == [12]
}

fn infer_map_element[T, U](items []T, transform fn (T) U) U {
	return transform(items[0])
}

fn infer_channel_element[T](input chan T) T {
	return <-input
}

fn read_scalar_reference[T](number &T) T {
	return *number
}

fn test_inference_through_lambda_and_channel() {
	assert infer_map_element(['abc'], |text| text.len) == 3
	assert infer_map_element([4], |n| n * n) == 16
	channel := chan int{cap: 1}
	channel <- 11
	number := infer_channel_element(channel)
	assert read_scalar_reference(number) == 11
}

fn check_elements[T](items &T) {
	unsafe {
		assert type_description(&items[0]) == '&int'
	}
}

fn test_infer_pointer_arguments() {
	items := [7, 9]!
	check_elements(&items)
	assert type_description(&&&int(unsafe { nil })) == '&&&int'
}

type D = int
type DisplayLabel = string

fn (text DisplayLabel) str() string {
	return 'label:' + string(text)
}

struct ShadowBox[D] {
	item D
}

fn (box ShadowBox[D]) get() D {
	return box.item
}

fn test_receiver_parameter_shadows_module_alias() {
	box := ShadowBox[DisplayLabel]{DisplayLabel('test')}
	value := box.get()
	assert typeof(value).name == 'DisplayLabel'
	assert value.str() == 'label:test'
	assert '${value}' == 'label:test'
}

struct MethodSource {
	base int
}

type FirstAlias = MethodSource
type SecondAlias = FirstAlias

fn (s MethodSource) scaled[T]() T {
	return T(s.base * 2)
}

fn (s FirstAlias) scaled[T]() T {
	return T(s.base * 3)
}

fn test_explicit_method_types_follow_alias_chain() {
	s := SecondAlias(FirstAlias(MethodSource{base: 5}))
	assert s.scaled[f64]() == 15.0
	scale := s.scaled[u16]
	assert scale() == 15
}

fn default_item[X]() X {
	return X{}
}

fn try_default[X](fail bool) !X {
	if fail {
		return error('missing')
	}
	return X{}
}

struct DefaultFactory[T] {}

fn (f DefaultFactory[T]) maybe_default[U]() ?U {
	return U{}
}

fn optional_default[A, B](key A, value B) ?B {
	_ = key
	_ = value
	factory := DefaultFactory[A]{}
	return factory.maybe_default()?
}

fn choose_default[A, B](key A, value B) B {
	return if key == 0 { default_item() } else { try_default(true) or { value } }
}

fn test_infer_generic_results_in_specialized_callers() {
	assert choose_default(0, 'test') == ''
	assert choose_default(0, 5) == 0
	assert choose_default(1, 'test') == 'test'
	assert optional_default(1, 'test')? == ''
	assert optional_default('key', 5)? == 0
}

interface ValueReader[T] {
	read() T
}

struct TaggedValue[K, V] {
	key K
	value V
}

fn (item TaggedValue[K, V]) read() V {
	return item.value
}

fn read_value[T](reader ValueReader[T]) T {
	return reader.read()
}

fn test_infer_interface_from_method_result() {
	assert read_value(TaggedValue[int, string]{1, 'one'}) == 'one'
	assert read_value(TaggedValue[string, u16]{'two', 2}) == 2
}
