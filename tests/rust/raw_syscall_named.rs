//! raw_syscall_named.rs - a program the check after the link must refuse
//! even when it is given Kovalen's own libraries (tools/rust_check_program.sh's
//! third argument): its raw Linux system call (getpid, 39) sits in a
//! function that borrows the name of a static helper of the window
//! library (`await_answer` in user/wm/wm.c). The check allows such local
//! names only with the library function's own size, and only as local
//! functions; this one is neither. Never put on an image.
#[no_mangle]
#[inline(never)]
pub extern "C" fn await_answer() -> i64 {
    let r: i64;
    unsafe {
        std::arch::asm!("syscall", inlateout("rax") 39i64 => r,
                        lateout("rcx") _, lateout("r11") _);
    }
    r
}

fn main() {
    println!("{}", await_answer());
}
