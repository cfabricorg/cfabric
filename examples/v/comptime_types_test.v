const width = 16 * 2

type Word = $comptime(word(width))
type Half = $comptime(choose_word[u16](false))
type Large = $comptime(choose_word[u16](true))
type InferredWord = $comptime(element_type([u16(23)]))
type BoundWord = $comptime(bound_word[u32]())

struct Packet {
	data $comptime(word(width * 2))
}

struct Message {
	packet $comptime(packet_type())
}

fn widen(x $comptime(word(width))) $comptime(word(width * 2)) {
	return u64(x)
}

comptime fn word(bits int) type {
	wide := bits > 32
	if !wide && bits > 0 {
		return u32
	}
	return u64
}

pub comptime fn choose_word[T](wide bool) type {
	return if wide { word(64) } else { T }
}

@[comptime]
fn packet_type() type {
	return Packet
}

@[comptime]
fn element_type[T](values []T) type {
	return typeof(values[0])
}

@[comptime]
fn bound_word[T]() type {
	return typeof(T)
}

fn test_computed_types() {
	assert sizeof(Word) == 4
	assert sizeof(Half) == 2
	assert sizeof(Large) == 8
	assert sizeof(InferredWord) == 2
	assert sizeof(BoundWord) == 4
	message := Message{packet: Packet{data: widen(u32(42))}}
	assert message.packet.data == 42
	assert typeof(message.packet.data).name == 'u64'
}

@[comptime]
fn row_type[T](count int) type {
	mut row := $struct()
	for i in 0 .. count {
		row.add_field('col_${i}', T)
	}
	return row
}

@[comptime]
fn table_type(fields []string) type {
	mut table := $struct()
	for field in fields {
		table.add_field(field, row_type[u16](2))
	}
	return table
}

@[comptime]
fn collection_type[T]() type {
	return struct {
		values []T
	}
}

type Table = $comptime(table_type(['first', 'second']))
type Collection = $comptime(collection_type[string]())

fn first_value(collection $comptime(collection_type[string]())) string {
	return collection.values[0]
}

fn test_generated_struct_types() {
	table := Table{}
	assert table.first.col_0 == 0
	assert sizeof(table.second.col_1) == 2
	assert sizeof(Table) == 8
	collection := Collection{values: ['ok']}
	assert first_value(collection) == 'ok'
}

@[table: 'widgets']
struct Widget {
	name string @[json: 'title'; required]
}

fn test_attribute_scopes() {
	mut count := 0
	$for a in Widget.attributes {
		assert a.name == 'table' && a.arg == 'widgets'
		count++
	}
	$for field in Widget.fields {
		attrs := field.attributes
		assert attrs[0].name == 'json' && attrs[0].arg == 'title'
		assert attrs[0].kind == .string
		assert attrs[1].name == 'required' && !attrs[1].has_arg
		count += attrs.len
	}
	assert count == 3
}

fn classify_member[T](value T) bool {
	$if T in [?int, string] {
		return true
	}
	return false
}

fn test_comptime_type_membership() {
	assert classify_member(?int(1))
	assert classify_member('abc')
	assert !classify_member(1)
}

struct Router {}

@['GET']
fn (r Router) index() string {
	return 'index'
}

fn (r Router) count() int {
	return 42
}

fn wrap[T](value T) T {
	return value
}

fn routes[T](r T) []string {
	mut names := []string{}
	$for m in T.methods {
		$if m.return_type is string {
			if 'GET' in m.attrs {
				names << wrap(r.$method())
			}
		}
		$if m.name == 'count' {
			assert r.$method() == 42
		}
	}
	return names
}

fn test_reflected_method_calls() {
	assert routes(Router{}) == ['index']
}

struct Settings {
	limit int
}

fn test_reflect_local_fields() {
	settings := Settings{12}
	mut count := 0
	$for field in settings.fields {
		assert field.name == 'limit'
		assert settings.$(field.name) == 12
		count++
	}
	assert count == 1
}

comptime fn native_shift(value int) int {
	return int(value >>> 1)
}

comptime fn narrow_shift(value i32) i64 {
	return i64(value >>> 1)
}

fn test_comptime_shift_parameter_width() {
	assert $comptime(native_shift(-2147483648)) == native_shift(-2147483648)
	assert $comptime(narrow_shift(-2147483648)) == 1073741824
}

struct SignatureCheck {
mut:
	calls int
}

fn (mut check SignatureCheck) update() {
	check.calls++
}

fn (check SignatureCheck) count() int {
	return check.calls
}

fn test_method_type_does_not_include_receiver() {
	mut check := SignatureCheck{}
	$for method in SignatureCheck.methods {
		$if method.typ is fn() {
			check.$method()
		}
		$if method.typ !is fn() {
			assert method.name == 'count'
		}
	}
	assert check.count() == 1
}

type ReferenceNames = [2]string

struct ReferenceFields {
	names ReferenceNames
}

type ReferenceChoice = ReferenceFields | int

fn test_reference_content() {
	assert isreftype(ReferenceChoice)
	assert isreftype[?ReferenceNames]()
	assert !isreftype[?int]()
	fields := ReferenceFields{}
	assert isreftype(fields)
	assert isreftype[map[string]int]()
	assert isreftype[[]int]()
	assert !isreftype[[2]int]()
}
