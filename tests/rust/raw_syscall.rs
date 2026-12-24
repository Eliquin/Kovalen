//! raw_syscall.rs - a program the check after the link must refuse
//! (tools/rust_check_program.sh, docs/RUST.md section 3.3): its main
//! executes a Linux system call itself (getpid, 39), around musl, which
//! Kovalen's kernel would read as its own call 39; `via_int80` and
//! `via_sysenter` try the two older ways in (each a #GP on Kovalen). The
//! check must name all three. Never put on an image, never run.
#[inline(never)]
fn via_int80() -> i64 {
    let r: i64;
    unsafe {
        std::arch::asm!("int 0x80", inlateout("rax") 20i64 => r);
    }
    r
}

#[inline(never)]
fn via_sysenter() -> i64 {
    let r: i64;
    unsafe {
        std::arch::asm!("sysenter", inlateout("rax") 20i64 => r,
                        lateout("rcx") _, lateout("rdx") _);
    }
    r
}

fn main() {
    let r: i64;
    unsafe {
        std::arch::asm!("syscall", inlateout("rax") 39i64 => r,
                        lateout("rcx") _, lateout("r11") _);
    }
    println!("{}", r);
    if std::env::args().count() > 5 {
        println!("{} {}", via_int80(), via_sysenter());
    }
}
