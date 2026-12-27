// Optional integration test with Solana's ELF parser, verifier and interpreter.
use solana_sbpf::{
    ebpf,
    elf::Executable,
    memory_region::MemoryRegion,
    program::BuiltinProgram,
    test_utils::{run_program_with_input, TestContextObject},
    verifier::RequisiteVerifier,
    vm::{Config, ExecutionMode},
};

fn main() {
    for (index, path) in std::env::args().skip(1).enumerate() {
        let bytes = std::fs::read(path).unwrap();
        let loader = BuiltinProgram::<TestContextObject>::new_loader(Config {
            reject_broken_elfs: true,
            ..Config::default()
        });
        let exe = Executable::load(&bytes, std::sync::Arc::new(loader)).unwrap();
        exe.verify::<RequisiteVerifier>().unwrap();
        for n in [0u64, 1, 7, 10, 42] {
            let mut mem = n.to_le_bytes();
            let region = MemoryRegion::new(&raw mut mem[..], ebpf::MM_INPUT_START);
            let out = run_program_with_input(
                &exe, &mut TestContextObject::new(50000), region, &mut ExecutionMode::Interpreted,
            );
            let expected = match index {
                0 => u64::from(n != 0),
                1 => (0..n).sum::<u64>() + 0x1122334455667788,
                _ => unreachable!(),
            };
            assert_eq!(out.result.unwrap(), expected);
        }
    }
}
