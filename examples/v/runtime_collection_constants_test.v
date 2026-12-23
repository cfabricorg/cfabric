@[has_globals]
module runtime_collection_constants_test

__global loads int

struct Manifest {
mut:
	version      string
	dependencies []string
	unknown      map[string][]string
}

struct AppInfo {
	version string
}

const extra_fields = {'tag': ['desktop']}

fn decode_manifest(valid bool) !Manifest {
	loads++
	if !valid {
		return error('invalid manifest')
	}
	return Manifest{version: '1.2.3', dependencies: ['toolkit'], unknown: extra_fields}
}

const manifest = decode_manifest(true) or { Manifest{} }
const invalid_manifest = decode_manifest(false) or { Manifest{dependencies: ['fallback']} }
const version = manifest.version
const dependencies = manifest.dependencies
const info = AppInfo{version: version}
const bundled_info = {'default': info, 'legacy': AppInfo{version: '1.0'}}

fn test_runtime_collection_constants() {
	assert loads == 2
	assert info.version == '1.2.3'
	assert bundled_info['default'].version == '1.2.3'
	assert bundled_info['legacy'].version == '1.0'
	assert dependencies.len == 1 && dependencies[0] == 'toolkit'
	assert manifest.unknown['tag'][0] == 'desktop'
	assert invalid_manifest.dependencies[0] == 'fallback'

	mut changed := manifest
	changed.dependencies[0] = 'changed'
	assert changed.dependencies[0] == 'changed'
	assert manifest.dependencies[0] == 'toolkit'

	mut alternate := dependencies
	alternate[0] = 'alternate'
	assert alternate[0] == 'alternate' && dependencies[0] == 'toolkit'
	assert loads == 2
}

fn borrow_manifest(value &Manifest) &Manifest {
	return value
}

fn manifest_reference() &Manifest {
	return borrow_manifest(manifest)
}

fn test_borrow_runtime_collection_constant() {
	first := manifest_reference()
	second := manifest_reference()
	assert voidptr(first) == voidptr(second)
	assert first.dependencies[0] == 'toolkit' && second.unknown['tag'][0] == 'desktop'
	assert loads == 2
}

const steps = [
	fn (x int) int { return x + 1 },
	fn (x int) int { return x * 2 },
]

const operations = {
	'answer': fn () int { return 42 }
}

fn test_constant_callbacks() {
	assert steps[1](steps[0](20)) == 42
	callback := operations['answer'] or { panic('missing callback') }
	assert callback() == 42
}

fn answer[T]() T {
	return T(42)
}

fn make_step() fn (int) int {
	return fn (x int) int { return x + 1 }
}

fn (info AppInfo) name() string {
	return info.version
}

const answer = answer[int]()
const next = make_step()(41)
const name = AppInfo{version: '2'}.name()

fn test_constant_call_chains() {
	assert answer == 42 && answer[int]() == 42
	assert next == 42
	assert name == '2'
}

fn twice(x int) int {
	return x * 2
}

const double_value = twice
const generated = make_step()
const actions = [twice, double_value]

fn test_named_callback_constants() {
	assert double_value(21) == 42
	assert generated(41) == 42
	assert actions[0](1) == 2 && actions[1](2) == 4
}

const double_seed = 2 * (seed + 1) - 2
const tagged_version = version + '-dev'
const seed = get_seed()

fn get_seed() int {
	return 21
}

fn test_constant_dependencies() {
	assert double_seed == 42
	assert tagged_version == '1.2.3-dev'
}

const selected = $if false {
	missing_function()
} $else $if true {
	get_seed()
} $else {
	0
}

fn test_selected_runtime_constant() {
	assert selected == 21
}

fn maybe_seed() ?int {
	return 7
}

fn read_seed() !int {
	return 6
}

enum Mode {
	off
	on
}

const seed_product = [6, 7].map(it * 2)
const unwrapped = maybe_seed()?
const checked = read_seed()!
const mode = Mode.from(1)!

fn test_constant_propagation() {
	assert checked * unwrapped == 42
	assert seed_product == [12, 14]
	assert mode == .on
}

const message = c'Text'
const message_ref = &message
const offset = u32(17)

fn test_scalar_constant_addresses() {
	assert *message == c'Test'
	assert c'Text' == **message_ref
	assert &message == message_ref
	assert &offset == &offset
	assert *(&offset) == 17
}

const wrapped_info = (&AppInfo{version: 'wrapped'})

fn test_grouped_constant_reference() {
	assert wrapped_info.version == 'wrapped'
}

struct DefaultEntry {
	number int = 17
}

__global defaults DefaultEntry

const numbers = [[defaults.number]!]!
const records = [info, AppInfo{version: 'other'}]!
const pointers = [&offset]!

fn test_constant_array_dependencies() {
	assert numbers[0][0] == 17
	assert records[0].version == version && records[1].version == 'other'
	assert pointers[0] == &offset
}

interface HasNumber {
	number int
}

const mixed_numbers = [DefaultEntry{number: get_seed()}, DefaultEntry{number: 7}]!
const boxed_numbers = [HasNumber(DefaultEntry{number: 42})]

fn test_constant_calls_in_arrays() {
	assert mixed_numbers[0].number == 21
	assert mixed_numbers[1].number == 7
	assert boxed_numbers[0].number == 42
}

const selected_seed = (maybe_seed() or { 0 }).str()
const mode_names = {
	Mode.off.str(): 0
	Mode.on.str():  1
}

fn test_constant_method_receivers() {
	assert selected_seed == '7'
	assert mode_names.keys() == ['off', 'on']
}

fn read_offset(value &&u32) u32 {
	return **value
}

struct OffsetReader {
	read fn (&&u32) u32 @[required]
}

const offset_ptr = &offset

fn test_constant_pointer_arguments() {
	reader := OffsetReader{read_offset}
	assert read_offset(offset_ptr) == 17
	assert reader.read(offset_ptr) == 17
	assert offset_ptr == &offset
}
