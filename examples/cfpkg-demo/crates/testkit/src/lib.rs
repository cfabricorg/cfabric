//! Shared reference checks for the demo tests.

pub fn crc32_ok(value: u32) -> bool {
    value == 0xCBF43926
}

pub fn adler32_ok(value: u32) -> bool {
    value == 0x091E01DE
}

pub fn fnv1a64_ok(value: u64) -> bool {
    value == 0x06D5573923C6CDFC
}
