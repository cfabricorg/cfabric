fn main() -> i32 {
    let c = '!';
    if let '!' | '#' | '$' = c { println!("yes"); } else { println!("no"); }
    let d = 'a';
    if let '!' | '#' | '$' = d { println!("bad"); } else { println!("nos"); }
    let x: Option<i32> = Some(3);
    if let Some(v) = x { println!("{}", v); }
    0
}
