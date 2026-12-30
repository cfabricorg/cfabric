pub fn take4(_x: [u8; 4]) {}

pub fn wrong_array(x: [u8; 2]) {
    take4(x);
}
