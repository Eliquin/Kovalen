//! raw_syscall.rs - a program the check after the link must refuse
//! (tools/rust_check_program.sh, docs/RUST.md section 3.3): its main
//! executes a Linux system call itself (getpid, 39), around musl, which
//! Kovalen's kernel would read as its own call 39. Never put on an image.
fn main() {
    let r: i64;
    unsafe {
        std::arch::asm!("syscall", inlateout("rax") 39i64 => r,
                        lateout("rcx") _, lateout("r11") _);
    }
    println!("{}", r);
}
