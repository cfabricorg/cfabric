const N: usize = 2;
static ARR: [i32; N] = [4, 5];
static SCALAR: i32 = 3;

fn main() -> i32 {
    let a = ARR[1];
    let c = ARR[0];
    let b = &SCALAR;
    if a == 5 && c == 4 && *b == 3 { 0 } else { 1 }
}
