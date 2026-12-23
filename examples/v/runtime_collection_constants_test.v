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
	answer := operations['answer'] or { panic('missing callback') }
	assert answer() == 42
}
