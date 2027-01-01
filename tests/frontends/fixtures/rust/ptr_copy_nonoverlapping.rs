unsafe fn read_u64_via_ptr(ptr: *const u8) -> usize {
    use core::ptr;
    let mut n: usize = 0;
    ptr::copy_nonoverlapping(ptr, &mut n as *mut usize as *mut u8, 8);
    n
}
fn main() -> i32 {
    let src: [u8; 8] = [1, 2, 3, 4, 5, 6, 7, 8];
    let n = unsafe { read_u64_via_ptr(src.as_ptr()) };
    println!("{}", n);
    let dst: [u8; 4] = [10, 20, 30, 40];
    let mut out: [u8; 4] = [0; 4];
    unsafe {
        std::ptr::copy_nonoverlapping(dst.as_ptr(), out.as_mut_ptr(), 4);
    }
    println!("{} {} {} {}", out[0], out[1], out[2], out[3]);
    let mut buf: [u8; 4] = [0; 4];
    unsafe {
        core::ptr::write_bytes(buf.as_mut_ptr(), 7, 3);
    }
    println!("{} {} {} {}", buf[0], buf[1], buf[2], buf[3]);
    0
}
