fn take_ref(t: &mut String) -> String { core::mem::take(t) }

fn main() -> i32 {
    let mut text = String::from("abc");
    let mut bytes = core::mem::take(&mut text).into_bytes();
    bytes[0] = b'x';
    let mut text2 = String::from("y");
    let _ = take_ref(&mut text2);
    0
}
