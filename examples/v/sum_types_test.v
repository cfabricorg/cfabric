struct Separator {
	integer string = ' '
	decimal string = '.'
}

@[markused]
type SeparatorOptions = string | Separator

enum SeparatorPreset {
	compact
	readable
}

type SeparatorModel = SeparatorPreset | Separator

type FieldValue[T] = T | string
type CountField = FieldValue[int]

fn count_by_reference(field &CountField) int {
	if field is int {
		return field as int
	}
	return -1
}

fn test_sum_reference_cast() {
	first := CountField(9)
	second := CountField('empty')
	assert count_by_reference(&first) == 9
	assert count_by_reference(&second) == -1
}

fn checked_count(field ?CountField) int {
	if field != none && field is int {
		return field
	}
	return -1
}

fn test_guarded_optional_sum() {
	assert checked_count(CountField(23)) == 23
	assert checked_count(CountField('empty')) == -1
	assert checked_count(none) == -1
}

fn wrap_field[T](value T) FieldValue[T] {
	return FieldValue[T](value)
}

fn choose_field(value int) FieldValue[int] {
	return if value > 0 { value } else { 'empty' }
}

fn test_generic_sum_variants() {
	count := CountField(wrap_field(7))
	assert count is int && count as int == 7
	label := FieldValue[int]('label')
	assert label is string && label as string == 'label'
	enabled := wrap_field(true)
	assert enabled is bool && enabled as bool
	assert choose_field(2) == FieldValue[int](2)
	assert choose_field(0) == FieldValue[int]('empty')
}

const compact_model = SeparatorModel(SeparatorPreset.compact)
const custom_model = SeparatorModel(Separator{integer: '_'})

struct Formatting {
	separator SeparatorOptions
}

fn normalize(options SeparatorOptions) Separator {
	return match options {
		string { Separator{ integer: options } }
		Separator { options }
	}
}

fn choose(custom bool) SeparatorOptions {
	if custom {
		return Separator{ integer: '.', decimal: ',' }
	}
	return ','
}

fn test_sum_type_variants() {
	assert normalize(',').integer == ','
	assert normalize(choose(true)).decimal == ','

	mut value := choose(false)
	before := value
	value = Separator{ integer: '_' }
	assert normalize(before).integer == ','
	assert normalize(value).integer == '_'

	box := Formatting{ separator: SeparatorOptions('-') }
	assert normalize(box.separator).integer == '-'
	assert normalize(Formatting{}.separator).integer == ''
}

fn describe_model(model SeparatorModel) string {
	return match model {
		SeparatorPreset {
			if model == .compact { 'compact' } else { 'readable' }
		}
		Separator { model.integer + model.decimal }
	}
}

fn test_sum_type_constants() {
	assert describe_model(compact_model) == 'compact'
	assert describe_model(custom_model) == '_.'
}

fn separator_text(value SeparatorOptions) string {
	if value !is Separator {
		return value as string
	} else {
		return value.decimal
	}
}

fn test_sum_type_guards() {
	grouping := choose(true)
	assert grouping is Separator && grouping.integer == '.'
	assert separator_text(grouping) == ','
	assert separator_text(choose(false)) == ','
	assert (grouping as Separator).decimal == ','
}

struct NarrowEntry {
	count int
	items []int
}

struct WideEntry {
	padding [3]i64
	count   int
mut:
	items []int
}

type Entry = NarrowEntry | WideEntry

struct ExtendedEntry {
	count int
	items []int
}

type EntryGroup = Entry | ExtendedEntry

fn test_sum_type_common_fields() {
	mut entry := Entry(WideEntry{count: 3, items: [7, 8]})
	before := entry
	entry.count++
	assert before.count == 3 && entry.count == 4
	assert typeof(entry.count).name == 'int'
	assert entry.items == [7, 8]

	entry = NarrowEntry{count: 9, items: [5]}
	assert entry.count == 9 && entry.items == [5]
	mut entries := [EntryGroup(entry), EntryGroup(ExtendedEntry{count: 12, items: [6]})]
	entries[0].count += 2
	entries[1].count = 21
	assert entries[0].count == 11 && entries[0].items == [5]
	assert entries[1].count == 21 && entries[1].items == [6]
}

fn test_match_mut_updates_payload() {
	mut value := CountField(4)
	match mut value {
		int { value += 3 }
		else {}
	}
	assert (value as int) == 7
}

struct Leaf {
	id int
}

struct Branch {
	child &Tree
}

type Tree = Branch | Leaf

fn make_tree(id int) &Tree {
	return &Tree(Branch{child: &Tree(Leaf{id})})
}

fn test_return_nested_sum_reference() {
	root := make_tree(42)
	if root is Branch {
		leaf := root.child
		if leaf is Leaf {
			assert leaf.id == 42
			return
		}
	}
	assert false
}

struct Preferences {
	name string
	size int
}

struct Panel {
	Preferences = Preferences{name: 'standard', size: 5}
}

struct Custom {
	name string
}

type Style = Custom | int

struct Window {
	style Style = Custom{name: 'plain'}
}

fn test_embedded_and_sum_field_defaults() {
	panel := Panel{name: 'changed'}
	assert panel.name == 'changed' && panel.size == 5
	assert Panel{}.name == 'standard'
	assert Panel{Preferences: Preferences{size: 3}}.name == ''
	window := Window{}
	assert (window.style as Custom).name == 'plain'
	assert Window{style: 3}.style as int == 3
}

struct PartGroup {
mut:
	children []Part
}

struct PartItem {
	id int
}

type Part = PartGroup | PartItem

fn test_indexed_variant_fields() {
	mut parts := [Part(PartGroup{})]
	parts[0].children << PartItem{7}
	assert parts[0].children[0].id == 7
	assert (parts[0] as PartGroup).children.len == 1
}

struct SizeValue {
	n int
}

type SizeAlias = SizeValue
type Sized = SizeValue | SizeAlias | string

fn test_alias_cast_preserves_distinct_variant_tags() {
	value := Sized(SizeAlias{n: 7})
	assert (value as SizeValue).n == 7
	assert value is SizeAlias
	assert value !is SizeValue
	original := Sized(SizeValue{n: 8})
	assert (original as SizeAlias).n == 8
	assert original !is SizeAlias
}

type DisplaySum = int | string

fn (v DisplaySum) str() string {
	return 'base'
}

type InheritedText = DisplaySum
type OwnText = DisplaySum

fn (v OwnText) str() string {
	return 'custom'
}

fn test_alias_sum_methods_after_type_check() {
	first := InheritedText(DisplaySum(42))
	if first is int {
		assert '${first}' == 'InheritedText(base)'
		assert first + 1 == 43
	} else {
		assert false
	}
	second := OwnText(DisplaySum('hello'))
	if second is string {
		assert '${second}' == 'custom'
	} else {
		assert false
	}
}

type GuardValue = int | string

fn change_if_enabled(mut choice GuardValue, enabled bool) {
	if enabled && (mut choice is int) {
		choice += 2
	}
	if (mut choice is string) && enabled {
		choice += '!'
	}
}

fn generic_name[T](item T) string {
	_ = item
	return typeof(T).name
}

fn test_conditional_mutable_sum() {
	mut choice := GuardValue(3)
	change_if_enabled(mut choice, false)
	assert choice == GuardValue(3)
	change_if_enabled(mut choice, true)
	assert choice == GuardValue(5)
	choice = 'active'
	change_if_enabled(mut choice, true)
	assert choice == GuardValue('active!')
	if (mut choice is int) || true {
		assert generic_name(choice) == 'GuardValue'
	}
}

struct NamedEntry[T] {
	value T
}

type AnyNamedEntry[T] = NamedEntry[T] | string

fn test_variant_name() {
	first := AnyNamedEntry[int](NamedEntry[int]{5})
	assert first.type_name() == 'NamedEntry[int]'
	second := AnyNamedEntry[u16](NamedEntry[u16]{7})
	assert second.type_name() == 'NamedEntry[u16]'
}

type ItemField[T] = T | string
type CollectionField = []int | map[string]int

fn test_composite_variant_names() {
	assert ItemField[int](5).type_name() == 'int'
	assert CollectionField([5]).type_name() == '[]int'
	assert CollectionField(map[string]int{}).type_name() == 'map[string]int'
}
