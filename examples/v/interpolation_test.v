fn label(name string, count int) string {
	return '${name}: ${count} items (100%)'
}

fn last_byte_error(text string, position int) !string {
	return error('position ${position}, found "${[
		text[text.len - 1],
	].bytestr()}"')
}

fn test_interpolated_strings() {
	first := label('draft', 2)
	second := label('final', 3)
	assert first == 'draft: 2 items (100%)'
	assert second == 'final: 3 items (100%)'
	assert 'nested ${'result ${true}'}' == 'nested result true'
	assert 'literal $name costs ${2}' == 'literal $name costs 2'
}

fn test_multiline_interpolated_error() {
	message := last_byte_error('12x', 2) or { err.msg() }
	assert message == 'position 2, found "x"'
	assert [u8(86), 33].bytestr() == 'V!'
}

fn test_string_append() {
	text := 'zero one'
	mut context := '...'
	context += text[..5]
	context += '${text[5..]}'
	context += '!'
	assert context == '...zero one!' && context.len == 12

	mut bytes := [u8(97), 0, 98, 0]!
	part := unsafe { tos(&bytes[0], 3) }
	mut joined := part
	joined += part
	assert joined.len == 6
	assert joined[1] == 0 && joined[2] == 98 && joined[4] == 0 && joined[5] == 98
	assert unsafe { joined.str[6] } == 0
	combined := '!' + joined
	assert combined.len == 7 && combined[5] == 0 && combined[6] == 98
}

enum TokenKind as int {
	whitespace
	keyword = 7
}

enum Severity {
	warning
	error
}

fn (severity Severity) str() string {
	return match severity {
		.warning { 'warning!' }
		.error { 'error!' }
	}
}

fn describe(kind TokenKind, severity Severity) string {
	return 'token ${kind}: ${severity}'
}

fn test_enum_interpolation() {
	assert describe(.keyword, .warning) == 'token keyword: warning!'
	assert describe(.whitespace, .error) == 'token whitespace: error!'
	unknown := -3
	assert describe(unsafe { TokenKind(unknown) }, .error) == 'token -3: error!'
}

struct ItemCount {
	count int
}

fn (item &ItemCount) str() string {
	return 'count=${item.count}'
}

fn test_record_interpolation() {
	item := ItemCount{count: 42}
	assert 'item ${item}' == 'item count=42'
	assert 'item ${&ItemCount{count: 10}}' == 'item &count=10'
	empty := unsafe { &ItemCount(nil) }
	assert 'item ${empty}' == 'item &nil'
}

fn test_string_interpolation_width() {
	name := 'café'
	assert '[${name:6s}][${name:-6}][${name:2}]' == '[  café][café  ][café]'
	assert '[${true:5}][${false:-6}]' == '[ true][false ]'
	assert '[${name:06}][${name:-06}]' == '[café][café00]'
}

fn test_numeric_interpolation_format() {
	hours, minutes, seconds := 7, 8, 9
	assert '${hours:02}:${minutes:02}:${seconds:02}' == '07:08:09'
	zero := 0
	assert '[${zero:.0}] [${hours:02.0}] [${hours:.3}]' == '[0] [07] [7]'
	negative := -4
	assert '[${negative:04}][${negative:-4}]' == '[-004][-4  ]'
	assert '[${negative:-06d}][${u64(25):-05}][${negative:-01}]' == '[-40000][25000][-4]'
	assert '[${negative:-06x}][${f64(2.5):-06.1f}]' == '[-4    ][2.5   ]'
	denominator := 8.0
	assert '${1.0 / denominator:.3f}' == '0.125'
}

fn check_hex_interpolation(color int, negative int, wide u64, lowest i64) {
	assert '#${color:06x}' == '#0012ab'
	assert '[${negative:x}][${negative:06x}][${negative:6x}][${negative:-6X}]' == '[-2a][-0002a][   -2a][-2A   ]'
	assert '${wide:X}' == 'FEDCBA9876543210'
	assert '${lowest:x}' == '-8000000000000000'
}

fn test_hex_interpolation() {
	check_hex_interpolation(0x12ab, -42, u64(0xfedcba9876543210), i64(-9223372036854775807) - 1)
	assert '${int(0):6x}' == '     0'
	assert '${u16(0xab):06x}' == '0000ab'
}

fn test_binary_and_character_interpolation() {
	negative := -5
	assert '[${negative:b}][${negative:08b}][${negative:8b}][${negative:-8b}]' == '[-101][-0000101][    -101][-101    ]'
	assert '${u64(0x8000000000000000):064b}' == '1000000000000000000000000000000000000000000000000000000000000000'
	assert '${int(0):04b}' == '0000'
	assert '${u8(65):c}${int(233):c}${`🌄`:c}' == 'Aé🌄'
	with_zero := 'x${int(0):c}y'
	assert with_zero.len == 3 && with_zero[0] == u8(120) && with_zero[1] == 0 && with_zero[2] == u8(121)
}

fn test_pointer_address_format() {
	item := &ItemCount{count: 9}
	assert '${item:p}' == '${voidptr(item)}'
}

type Formatter = fn (count int) string

struct FormattingCallbacks {
	callback Formatter
}

fn test_callback_signatures() {
	formatter := Formatter(fn (count int) string {
		return 'count=${count}'
	})
	assert formatter.str() == 'fn (int) string'
	assert '${FormattingCallbacks{callback: formatter}}' == 'FormattingCallbacks{\n    callback: fn (int) string\n}'
	assert '${?Formatter(formatter)}' == 'Option(fn (int) string)'
	assert '${FormattingCallbacks{}}' == 'FormattingCallbacks{\n    callback: fn (int) string\n}'
	assert formatter(7) == 'count=7'
}

@[heap]
struct DisplayNode {
	name string
mut:
	left &DisplayNode = unsafe { nil }
	right &DisplayNode = unsafe { nil }
}

fn test_recursive_display_tracks_ancestors_only() {
	mut root := &DisplayNode{name: 'root'}
	leaf := &DisplayNode{name: 'leaf'}
	root.left = leaf
	root.right = leaf
	text := root.str()
	assert text.count("name: 'leaf'") == 2
	assert !text.contains('<circular>')
	root.left = root
	assert root.str().contains('left: &<circular>')
}

type DisplayTree = []DisplayTree | int | map[string]DisplayTree

fn test_recursive_sum_display() {
	leaf := DisplayTree(7)
	items := DisplayTree([leaf, leaf])
	assert items.str() == 'DisplayTree([DisplayTree(7), DisplayTree(7)])'
	assert DisplayTree({'a': leaf}).str() == "DisplayTree({'a': DisplayTree(7)})"
}

fn test_interpolate_references() {
	name := 'John'
	assert '${[&name]}' == "[&'John']"
	empty := unsafe { []&int{len: 2} }
	assert '${empty}' == '[nil, nil]'
}

fn test_rune_and_u32_formatting() {
	r := `λ`
	n := u32(955)
	assert '${r} ${n} ${[r]} ${[n]}' == 'λ 955 [`λ`] [955]'
	assert '${r + 1} ${n + 1}' == 'μ 956'
	assert typeof(r).name == 'rune'
	assert typeof(n).name == 'u32'
}

fn test_method_calls_on_numeric_literals() {
	assert 42.str() == '42'
	assert -0xffff.str() == '-65535'
	assert -12.25.str() == '-12.25'
	assert 2.e-3.str() == '0.002'
}

fn test_runtime_format_sizes() {
	width := 6
	places := 2
	name := 'café'
	n := 42
	x := 3.1251
	assert '[${name:(width)}][${name:(-width)}]' == '[  café][café  ]'
	assert '${n:0(width)d} ${n:+(width)d}' == '000042    +42'
	assert '[${x:(width).(places)f}]' == '[  3.13]'
}

fn test_reference_number_format() {
	mut n := 42
	r := &n
	mut opt := ?int(n)
	assert '${r:p}' == '${voidptr(r)}'
	assert voidptr(r).str() == '0x${r}'
	assert '${r}' == '${voidptr(r)}'
	assert '${r:x} ${opt:05}' == '2a 00042'
}

fn option_text[T](val T) string {
	return '${&val}'
}

fn test_option_reference_format() {
	assert option_text(?int(42)) == '&Option(42)'
	assert option_text(?int(none)) == '&Option(&nil)'
}

fn mut_int_text(mut n &int) string {
	return '${n}'
}

fn test_mutable_parameter_format() {
	mut n := 17
	assert mut_int_text(mut &n) == '17'
	assert '${&n}' == '${voidptr(&n)}'
}

fn test_signed_padding() {
	x := 3.25
	assert '[${x:0-+8.2f}] [${42:+-06}]' == '[+3.25   ] [+42   ]'
	assert '${x:+} ${x:+g}' == '3.25 3.25'
	assert '${rune(65):0+5}' == '+0065'
	assert '${u64(18446744073709551615):+05}' == '+18446744073709551615'
	assert '${u128(99):+05} ${i128(-99):0+5}' == '+0099 -0099'
}

type LabelNumber = int

fn (n &LabelNumber) str() string {
	return 'label ${int(*n)}'
}

fn test_custom_reference_formats() {
	n := LabelNumber(7)
	assert n.str() == 'label 7'
	assert '${n}' == 'label 7'
	assert '${&n}' == '&label 7'
	assert (&n).str() == 'label 7'
	s := 'hi'
	b := true
	assert '${&s:s} ${&b:s}' == '&hi &true'
	m := {'key': 1}
	assert '${&m}' == '&${m}'
}

interface DisplayItem {}

fn test_interface_array_circular_display() {
	mut items := []DisplayItem{cap: 8}
	items << DisplayItem(3)
	other := [DisplayItem(5)]
	items << DisplayItem(other)
	items << DisplayItem(items)
	assert '${items}' == '[DisplayItem(3), DisplayItem([DisplayItem(5)]), <circular>]'
	siblings := [DisplayItem(other), DisplayItem(other)]
	assert '${siblings}' == '[DisplayItem([DisplayItem(5)]), DisplayItem([DisplayItem(5)])]'
}
