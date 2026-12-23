const nanosecond = Duration(1)
const microsecond = Duration(1000 * nanosecond)
const adjusted = Duration(-2000 + i64(microsecond))
const infinite = Duration(i64(9_223_372_036_854_775_807))
const samples = [Duration(12), adjusted]!
const truth = int(true)
const falsity = f64(false)

type Duration = i64

fn nanoseconds(duration Duration) i64 {
	return i64(duration)
}

fn test_numeric_alias_constants() {
	assert nanoseconds(nanosecond) == i64(1)
	assert nanoseconds(microsecond) == i64(1000)
	assert nanoseconds(adjusted) == i64(-1000)
	assert nanoseconds(infinite) == i64(9_223_372_036_854_775_807)
	assert nanoseconds(samples[0]) == i64(12) && nanoseconds(samples[1]) == i64(-1000)
}

fn test_numeric_alias_operations() {
    mut duration := microsecond
    scale := i64(3)
    assert nanoseconds(scale * duration) == 3000
    assert duration > i64(1) && i64(1) < duration
    duration += scale
    assert nanoseconds(duration) == 1003
    assert -duration == i64(-1003)
    assert duration >> 1 == i64(501)
}

fn score(b bool) int {
	return int(b) + int(!b) * 2
}

fn test_boolean_numeric_casts() {
	assert truth == 1
	assert falsity == 0.0
	assert score(true) == 1 && score(false) == 2
	mut count := 0
	for byte in '[{},true,false]' {
		count += int(byte == `,`) + int(byte == `:`) + int((byte | 0x20) == `{`)
	}
	assert count == 4
	assert u8(count == 4) == u8(1)
	assert f64(count == 5) == 0.0
}

@[noinline]
fn bool_from_int(value i64) bool {
	return unsafe { bool(value) }
}

fn test_integer_casts_produce_canonical_booleans() {
	assert bool_from_int(10) == true && int(bool_from_int(10)) == 1
	assert bool_from_int(-2) == true && int(bool_from_int(-2)) == 1
	assert !bool_from_int(0) && int(bool_from_int(0)) == 0
	assert unsafe { bool(u64(1) << 63) } == true
}

fn crc_step(initial u32, polynomial u32, shift int) u32 {
	mut state := initial
	if state & u32(0x80000000) != 0 {
		state = (state << shift) ^ polynomial
	} else {
		state <<= shift
	}
	return state
}

fn test_unsigned_word_arithmetic() {
	assert crc_step(u32(0x80000000), u32(0x814141ab), 1) == u32(0x814141ab)
	assert crc_step(u32(0x01000000), u32(0x814141ab), 1) == u32(0x02000000)
	mut bits := ~u32(0)
	assert bits == u32(0xffffffff) && bits / u32(2) == u32(0x7fffffff)
	bits >>= 1
	assert bits == u32(0x7fffffff)
	bits += u8(1)
	assert bits == u32(0x80000000)
	assert bits ^ u8(1) == u32(0x80000001)
	assert bits + u32(0x80000000) == u32(0)
}
fn signed_clock_millis(seconds i64, microseconds i32) i64 {
	return i64(seconds * u64(1000) + microseconds / u64(1000))
}

fn check_mixed_integer_order(signed i64, unsigned u64) {
	assert signed < unsigned && signed <= unsigned
	assert unsigned > signed && unsigned >= signed
	assert signed != unsigned && unsigned != signed
	assert !(signed == unsigned) && !(unsigned == signed)
}

fn test_mixed_integer_comparisons() {
	check_mixed_integer_order(-1, u64(0xffffffffffffffff))
	check_mixed_integer_order(i64(0x7fffffffffffffff), u64(0x8000000000000000))
	exponent := u64(1074)
	assert exponent < 1023 + (64 - 11 - 1)
}

const narrow_increment = 1 + 2
const typed_increment = int(3)
const wrapped_byte = u8(255) + narrow_increment
const widened_byte = u8(255) + typed_increment

fn test_named_small_integer_operand_types() {
	byte := u8(255)
	assert byte + narrow_increment == 2
	assert typeof(byte + narrow_increment).name == 'u8'
	assert byte + typed_increment == 258
	assert typeof(byte + typed_increment).name == 'int'
	assert wrapped_byte == u8(2) && widened_byte == 258
}

fn lowest_set_bit(value u64) u64 {
	return value & -value
}

fn negate_byte(value u8) u8 {
	return -value
}

fn test_wrapping_unsigned_negation() {
	assert lowest_set_bit(u64(0xfedcba9876543210)) == u64(16)
	assert lowest_set_bit(u64(0x8000000000000000)) == u64(0x8000000000000000)
	assert lowest_set_bit(0) == 0
	assert negate_byte(5) == u8(251)
}

const shifted_i16 = i16(-5) >>> 1

@[noinline]
fn runtime_shift_count(value int) int {
	return value
}

fn test_integer_shift_bounds_and_types() {
	assert typeof(shifted_i16).name == 'u16' && shifted_i16 == u16(32765)
	assert typeof(i8(-5) >>> 1).name == 'u8'
	assert i8(-5) >>> 1 == u8(125)
	assert i16(-5) >>> 1 == u16(32765)
	assert i64(-5) >>> 1 == u64(9223372036854775805)
	assert u16(3) << runtime_shift_count(16) == u16(0)
	assert i64(-5) >> runtime_shift_count(64) == i64(0)
	assert u64(1) >>> runtime_shift_count(64) == u64(0)
	assert u64(1) << runtime_shift_count(-1) == u64(0)
	mut value := i16(-5)
	value >>>= runtime_shift_count(0)
	assert value == i16(-5)
	value >>>= runtime_shift_count(1)
	assert value == i16(32765)
	value >>= runtime_shift_count(16)
	assert value == i16(0)
}

fn test_mixed_integer_arithmetic() {
	assert signed_clock_millis(100, 200_000) == 100_200
	assert signed_clock_millis(-1, -2_000) == -1002
}

const lookup_numbers = [8, 21, 34]

fn lookup_address(index int) &int {
	return unsafe { &lookup_numbers[index] }
}

fn test_address_constant_elements() {
	assert lookup_numbers.len == 3 && samples.len == 2
	first := lookup_address(1)
	assert voidptr(first) == voidptr(lookup_address(1))
	assert unsafe { *first } == 21
	assert unsafe { *(&samples[0]) } == Duration(12)
}

fn test_scalar_pointer_arithmetic() {
	base := lookup_address(1)
	assert unsafe { *(base + 1) } == 34
	assert unsafe { *(base - 1) } == 8
	mut pointer := lookup_address(1)
	unsafe {
		pointer++
		assert *pointer == 34
		pointer -= 2
		assert *pointer == 8
	}
}
const sha256_words = [0x428a2f98, 0xb5c0fbcf, 0x112233]
const signed_table = [-1, -2147483649, 0]!

fn test_wide_integer_constant_arrays() {
	assert sha256_words[0] == i64(0x428a2f98)
	assert sha256_words[1] == i64(0xb5c0fbcf)
	assert u32(sha256_words[2]) == u32(0x112233)
	assert signed_table[0] == i64(-1)
	assert signed_table[1] == i64(-2147483649)
}

type Words = []string
type Pixel = [3]u8

const groups = [Words(['first', 'second']), Words(['third'])]!
const colors = [Pixel([u8(1), 2, 3]!), Pixel([u8(4), 5, 6]!)]
const last_component = colors[1][2]

fn test_constant_array_aliases() {
	assert groups[0][1] == 'second' && groups[1][0] == 'third'
	assert colors[0] == [u8(1), 2, 3]!
	assert last_component == 6
}

struct Clock {
	tick int
}

const main = Clock{tick: 7}
const tick = 42
const ticks = [main.tick, tick]!

fn test_current_module_constants() {
	assert main.tick == 42
	assert ticks == [42, 42]!
	main := Clock{tick: 11}
	assert main.tick == 11
}

fn to_word(value int) u32 {
	return value
}

fn from_word(value u32) int {
	return value
}

fn test_integer_word_conversions() {
	assert to_word(-1) == u32(0xffffffff)
	assert from_word(to_word(-1)) == 4294967295
	mut words := map[int]u32{}
	for i in 0 .. 3 {
		words[i] = i
	}
	assert words[2] == u32(2)
}
