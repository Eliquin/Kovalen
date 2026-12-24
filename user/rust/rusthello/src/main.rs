//! rusthello - the first Rust program on Kovalen (docs/RUST.md).
//!
//! Rust's stock standard library for x86_64-unknown-linux-musl, linked
//! against Kovalen's own musl (tools/kovalen-cargo): this proves the start
//! (musl's crt1.o with the Kovalen mark, Rust's runtime set-up before
//! main: the standard descriptors checked with poll, SIGPIPE ignored, the
//! stack-overflow handler on its own signal stack), formatted output on
//! the console and the exit code. It is also what the start-up time of a
//! Rust program is measured with (src/proc/rust_test.c), so it does
//! nothing more. The kernel's test reads its output and its exit code.
use std::io::Write;
use std::process::ExitCode;

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().collect();
    let mut out = std::io::stdout().lock();
    // A write error (the console gone) is a failure, not a panic.
    if writeln!(out, "Hello from Rust on Kovalen!").is_err() {
        return ExitCode::FAILURE;
    }
    if args.len() > 1 && args[1] == "quiet" {
        return ExitCode::SUCCESS;
    }
    let ok = writeln!(out, "rusthello: {} argument(s), the first {:?}", args.len(), args.first())
        .and_then(|_| writeln!(out, "rusthello: all checks passed"))
        .and_then(|_| out.flush());
    if ok.is_err() {
        return ExitCode::FAILURE;
    }
    ExitCode::SUCCESS
}
