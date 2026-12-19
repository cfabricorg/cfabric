//! Tiny optional dependency used by the renamed-dependency conversion case.

#[cfg(feature = "double")]
pub fn adjust(value: u32) -> u32 {
    (value % 100000) * 2 + 1
}

#[cfg(not(feature = "double"))]
pub fn adjust(value: u32) -> u32 {
    value % 100000 + 1
}
