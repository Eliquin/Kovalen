//! rusttests - what Rust's standard library needs from Kovalen's musl
//! (docs/RUST.md, Rust step 1).
//!
//! Rust's stock x86_64-unknown-linux-musl standard library is linked
//! against Kovalen's musl (tools/kovalen-rustc): every system call the
//! library makes goes through musl's translation layer
//! (user/musl/overlay/src/kovalen/). This program checks that the parts
//! of std real programs use work there, one part per run:
//!
//!   rusttests threads     spawn and join many, under stress; names, stack
//!                         sizes, scoped threads, park and unpark
//!   rusttests sync        Mutex, Condvar, RwLock, Barrier, channels,
//!                         OnceLock and LazyLock (all on futexes)
//!   rusttests tls         thread_local!: own values, alignment, a big
//!                         one, destructors at thread exit
//!   rusttests files       files and folders: create, write, read, append,
//!                         seek, truncate, rename, copy, read_dir,
//!                         metadata, remove, remove_dir_all, error kinds
//!   rusttests time        Instant (monotonic, across threads), sleep,
//!                         SystemTime, file times
//!   rusttests env ARGS..  arguments (as given), environment, the current
//!                         folder
//!   rusttests alloc       big and many small allocations, Vec growth,
//!                         alignment, try_reserve failing cleanly
//!   rusttests process     std::process::Command: output, stdin, exit
//!                         codes, kill, a missing program
//!   rusttests net         TCP and UDP over loopback, time-outs, refusals
//!   rusttests random      a HashMap (its keys come from getrandom)
//!   rusttests self        what std reads of the program itself (K587):
//!                         current_exe, thread names reaching the kernel
//!                         (the test reads them there while a thread
//!                         waits), a backtrace with the program's symbols
//!   rusttests exit N      std::process::exit(N)
//!   rusttests exitcode N  main returns ExitCode::from(N)
//!   rusttests mainerr     main returns Err: "Error: ..." and exit 1
//!   rusttests panic       a panic in main (panic=abort): message, SIGABRT
//!   rusttests panic-thread  a panic in another thread: the same
//!   rusttests overflow    a thread's stack overflows: std's message, SIGABRT
//!   rusttests bench       thread spawn+join and lock costs (printed)
//!   rusttests child ...   the other end of "process" (not a test)
//!
//! A test prints a "FAIL: what" line for every check that fails and ends
//! with "rusttests NAME: PASS (N checks)" and exit 0, or
//! "rusttests NAME: FAIL (k of N checks failed)" and exit 1. The kernel's
//! tests (src/proc/rust_test.c) run each in QEMU and read both.
//!
//! Every result is checked; nothing here unwraps a call that can fail
//! (a failure is a FAIL line, not a panic), except where the test is the
//! panic.

use std::cell::{Cell, RefCell};
use std::collections::{BTreeMap, HashMap, HashSet, VecDeque};
use std::env;
use std::fmt::Debug;
use std::fs::{self, File, OpenOptions};
use std::hint::black_box;
use std::io::{self, ErrorKind, Read, Seek, SeekFrom, Write};
use std::net::{Ipv4Addr, Shutdown, SocketAddr, TcpListener, TcpStream, ToSocketAddrs, UdpSocket};
use std::path::Path;
use std::process::{self, Command, ExitCode, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::mpsc;
use std::sync::{Arc, Barrier, Condvar, LazyLock, Mutex, OnceLock, RwLock};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

// ------------------------------------------------------------ checks --

/// The checks of one test: how many ran, how many failed.
struct Checks {
    name: &'static str,
    run: usize,
    failed: usize,
}

impl Checks {
    fn new(name: &'static str) -> Checks {
        Checks { name, run: 0, failed: 0 }
    }

    #[track_caller]
    fn check(&mut self, ok: bool, what: &str) {
        self.run += 1;
        if !ok {
            self.failed += 1;
            println!("FAIL: {} (line {})", what, std::panic::Location::caller().line());
        }
    }

    /// A call that must succeed: its value, or a FAIL line with the error.
    #[track_caller]
    fn ok<T, E: Debug>(&mut self, result: Result<T, E>, what: &str) -> Option<T> {
        self.run += 1;
        match result {
            Ok(value) => Some(value),
            Err(e) => {
                self.failed += 1;
                println!("FAIL: {}: {:?} (line {})", what, e,
                         std::panic::Location::caller().line());
                None
            }
        }
    }

    /// A call that must fail with `kind`.
    #[track_caller]
    fn fails_with<T: Debug>(&mut self, result: io::Result<T>, kind: ErrorKind, what: &str) {
        self.run += 1;
        let line = std::panic::Location::caller().line();
        match result {
            Err(e) if e.kind() == kind => {}
            Err(e) => {
                self.failed += 1;
                println!("FAIL: {}: wanted {:?}, got {:?} (line {})", what, kind, e, line);
            }
            Ok(v) => {
                self.failed += 1;
                println!("FAIL: {}: wanted {:?}, it succeeded: {:?} (line {})", what, kind, v, line);
            }
        }
    }

    fn finish(self) -> ExitCode {
        if self.failed == 0 {
            println!("rusttests {}: PASS ({} checks)", self.name, self.run);
            ExitCode::SUCCESS
        } else {
            println!("rusttests {}: FAIL ({} of {} checks failed)", self.name, self.failed, self.run);
            ExitCode::FAILURE
        }
    }
}

/// Recursion that really uses about 1 KiB of stack a level.
#[inline(never)]
fn recurse(depth: usize) -> usize {
    let frame = black_box([depth as u8; 1024]);
    if depth == 0 {
        frame[0] as usize
    } else {
        recurse(depth - 1) + frame[1023] as usize
    }
}

/// Wait (yielding) until `done` says so, at most `limit`; whether it did.
fn wait_until(limit: Duration, done: impl Fn() -> bool) -> bool {
    let start = Instant::now();
    while !done() {
        if start.elapsed() > limit {
            return false;
        }
        thread::yield_now();
    }
    true
}

// ----------------------------------------------------------- threads --

fn threads(c: &mut Checks) {
    // Many at once: 64 threads, each returning its own result.
    let handles: Vec<_> = (0..64u64)
        .map(|i| thread::spawn(move || (0..=i * 1000).sum::<u64>()))
        .collect();
    let mut sums_ok = true;
    for (i, h) in handles.into_iter().enumerate() {
        let n = i as u64 * 1000;
        match h.join() {
            Ok(sum) => sums_ok &= sum == n * (n + 1) / 2,
            Err(_) => sums_ok = false,
        }
    }
    c.check(sums_ok, "64 threads at once return their own sums");

    // Stress: 40 rounds of 16 threads hammering one counter.
    let counter = Arc::new(AtomicU64::new(0));
    let mut joined = true;
    for _ in 0..40 {
        let hs: Vec<_> = (0..16)
            .map(|_| {
                let counter = Arc::clone(&counter);
                thread::spawn(move || {
                    for _ in 0..2000 {
                        counter.fetch_add(1, Ordering::Relaxed);
                    }
                })
            })
            .collect();
        for h in hs {
            joined &= h.join().is_ok();
        }
    }
    c.check(joined, "640 threads in 40 rounds all join");
    c.check(counter.load(Ordering::SeqCst) == 40 * 16 * 2000, "the counter saw every increment");

    // 250 threads of std's default 2 MiB stack alive at the same time,
    // each held until all are there (Kovalen's cap is 256 threads per
    // program, PROCESS_MAX_THREADS), each using 64 KiB of its stack; then
    // the same again, eight rounds: 2,000 threads. musl's stacks are
    // promised page by page as they are touched (MEMORY_ON_TOUCH, K586):
    // promised whole, 81 of them filled the 256 MiB test machine.
    let alive = 250;
    let mut all_rounds = true;
    for round in 0..8 {
        let arrived = Arc::new(AtomicUsize::new(0));
        let go = Arc::new(AtomicBool::new(false));
        let mut hs = Vec::new();
        for i in 0..alive {
            let (arrived, go) = (Arc::clone(&arrived), Arc::clone(&go));
            match thread::Builder::new().spawn(move || {
                let used = recurse(60);
                arrived.fetch_add(1, Ordering::SeqCst);
                // Held until main says go (or 60 s, so a failure never hangs).
                wait_until(Duration::from_secs(60), || go.load(Ordering::SeqCst));
                black_box(used);
                i
            }) {
                Ok(h) => hs.push(h),
                Err(e) => {
                    c.check(false, &format!("round {}: thread {} of {} alive at once: {}", round, i, alive, e));
                    break;
                }
            }
        }
        let all_there = wait_until(Duration::from_secs(60), || arrived.load(Ordering::SeqCst) == hs.len());
        let started = hs.len();
        go.store(true, Ordering::SeqCst);
        let mut ids_ok = true;
        for (i, h) in hs.into_iter().enumerate() {
            ids_ok &= matches!(h.join(), Ok(v) if v == i);
        }
        if !(all_there && started == alive && ids_ok) {
            println!("rusttests threads: round {}: {} of {} started, all there {}, values {}", round, started, alive, all_there, ids_ok);
            all_rounds = false;
            break;
        }
    }
    c.check(all_rounds, "250 default-stack threads alive at once, 8 rounds (2,000 threads), each returns its own value");

    // Thread ids are unique, names are kept.
    let ids: Vec<_> = (0..16)
        .map(|_| thread::spawn(|| thread::current().id()))
        .filter_map(|h| h.join().ok())
        .collect();
    let unique: HashSet<_> = ids.iter().collect();
    c.check(ids.len() == 16 && unique.len() == 16, "16 threads have 16 different ids");
    c.check(!unique.contains(&thread::current().id()), "a thread's id is not main's");
    c.check(thread::current().name() == Some("main"), "the main thread is called main");
    let named = thread::Builder::new()
        .name("worker-7".into())
        .spawn(|| thread::current().name().map(str::to_owned));
    if let Some(h) = c.ok(named, "spawn a named thread") {
        c.check(matches!(h.join(), Ok(Some(ref n)) if n == "worker-7"), "a named thread knows its name");
    }

    // Stack sizes: a small one used within its size, a big one deep.
    let small = thread::Builder::new().stack_size(128 * 1024).spawn(|| recurse(40));
    if let Some(h) = c.ok(small, "spawn with a 128 KiB stack") {
        c.check(h.join().is_ok(), "40 KiB of recursion on a 128 KiB stack");
    }
    let big = thread::Builder::new().stack_size(16 << 20).spawn(|| recurse(8000));
    if let Some(h) = c.ok(big, "spawn with a 16 MiB stack") {
        c.check(h.join().is_ok(), "8 MiB of recursion on a 16 MiB stack");
    }
    // The default (2 MiB, Rust's own) holds 1.5 MiB of recursion: deep
    // into a stack promised page by page as it is touched (K586).
    c.check(thread::spawn(|| recurse(1500)).join().is_ok(), "1.5 MiB of recursion on the default stack");

    // Threads spawning threads.
    let nested = thread::spawn(|| {
        let inner: Vec<_> = (0..8).map(|i| thread::spawn(move || i * 2)).collect();
        inner.into_iter().filter_map(|h| h.join().ok()).sum::<i32>()
    });
    c.check(matches!(nested.join(), Ok(56)), "threads started by a thread");

    // Scoped threads borrow from the stack.
    let data: Vec<u64> = (1..=10_000).collect();
    let total = AtomicU64::new(0);
    thread::scope(|s| {
        for chunk in data.chunks(1000) {
            let total = &total;
            s.spawn(move || {
                total.fetch_add(chunk.iter().sum::<u64>(), Ordering::Relaxed);
            });
        }
    });
    c.check(total.load(Ordering::SeqCst) == 10_000 * 10_001 / 2, "scoped threads sum a borrowed Vec");

    // park / unpark, and park_timeout's wait.
    let flag = Arc::new(AtomicBool::new(false));
    let parked = {
        let flag = Arc::clone(&flag);
        thread::spawn(move || {
            let start = Instant::now();
            while !flag.load(Ordering::Acquire) {
                thread::park();
                if start.elapsed() > Duration::from_secs(10) {
                    return false;
                }
            }
            true
        })
    };
    thread::sleep(Duration::from_millis(20));
    flag.store(true, Ordering::Release);
    parked.thread().unpark();
    c.check(matches!(parked.join(), Ok(true)), "a parked thread wakes on unpark");
    let start = Instant::now();
    thread::park_timeout(Duration::from_millis(30));
    // park_timeout may return early (a token left by an earlier unpark of
    // main, or a spurious wake), never later than reasonable.
    c.check(start.elapsed() < Duration::from_secs(5), "park_timeout returns");

    // How many processors: std asks sched_getaffinity.
    match thread::available_parallelism() {
        Ok(n) => {
            println!("rusttests threads: available_parallelism {}", n);
            c.check(n.get() >= 1 && n.get() <= 4096, "available_parallelism is sane");
        }
        Err(e) => c.check(false, &format!("available_parallelism: {}", e)),
    }
}

// -------------------------------------------------------------- sync --

fn sync(c: &mut Checks) {
    // Mutex: 16 threads, 20,000 increments each.
    let m = Arc::new(Mutex::new(0u64));
    let hs: Vec<_> = (0..16)
        .map(|_| {
            let m = Arc::clone(&m);
            thread::spawn(move || {
                for _ in 0..20_000 {
                    match m.lock() {
                        Ok(mut g) => *g += 1,
                        Err(_) => return false,
                    }
                }
                true
            })
        })
        .collect();
    let all = hs.into_iter().all(|h| matches!(h.join(), Ok(true)));
    c.check(all, "16 threads lock a Mutex");
    c.check(m.lock().map(|g| *g).unwrap_or(0) == 16 * 20_000, "the Mutex counted every increment");
    c.check(m.try_lock().is_ok(), "try_lock on a free Mutex");
    {
        let _held = m.lock();
        let m2 = Arc::clone(&m);
        let busy = thread::spawn(move || m2.try_lock().is_err()).join();
        c.check(matches!(busy, Ok(true)), "try_lock on a held Mutex fails");
    }

    // Condvar: a bounded queue, 4 producers and 4 consumers.
    struct Queue {
        items: Mutex<(VecDeque<u64>, usize)>, // items, producers finished
        not_empty: Condvar,
        not_full: Condvar,
    }
    let q = Arc::new(Queue {
        items: Mutex::new((VecDeque::new(), 0)),
        not_empty: Condvar::new(),
        not_full: Condvar::new(),
    });
    const PER: u64 = 5000;
    let producers: Vec<_> = (0..4u64)
        .map(|p| {
            let q = Arc::clone(&q);
            thread::spawn(move || {
                for i in 0..PER {
                    let Ok(g) = q.items.lock() else { return };
                    let Ok(mut g) = q.not_full.wait_while(g, |s| s.0.len() >= 4) else { return };
                    g.0.push_back(p * PER + i);
                    q.not_empty.notify_one();
                }
                if let Ok(mut g) = q.items.lock() {
                    g.1 += 1;
                }
                q.not_empty.notify_all();
            })
        })
        .collect();
    let consumers: Vec<_> = (0..4)
        .map(|_| {
            let q = Arc::clone(&q);
            thread::spawn(move || {
                let mut sum = 0u64;
                let mut count = 0u64;
                loop {
                    let Ok(g) = q.items.lock() else { return (sum, count) };
                    let Ok(mut g) = q.not_empty.wait_while(g, |s| s.0.is_empty() && s.1 < 4) else {
                        return (sum, count);
                    };
                    match g.0.pop_front() {
                        Some(v) => {
                            sum += v;
                            count += 1;
                            q.not_full.notify_one();
                        }
                        None => return (sum, count),
                    }
                }
            })
        })
        .collect();
    let produced = producers.into_iter().all(|h| h.join().is_ok());
    let (mut sum, mut count) = (0u64, 0u64);
    for h in consumers {
        if let Ok((s, n)) = h.join() {
            sum += s;
            count += n;
        }
    }
    let n = 4 * PER;
    c.check(produced, "4 producers finish");
    c.check(count == n && sum == n * (n - 1) / 2, "4 consumers got every item once");

    // Condvar time-out: nobody notifies.
    let pair = Mutex::new(());
    if let Some(g) = c.ok(pair.lock(), "lock for wait_timeout") {
        let start = Instant::now();
        match Condvar::new().wait_timeout_while(g, Duration::from_millis(50), |_| true) {
            Ok((_, timeout)) => {
                let waited = start.elapsed();
                c.check(timeout.timed_out(), "wait_timeout_while times out");
                c.check(waited >= Duration::from_millis(50), "wait_timeout_while waits the whole 50 ms");
                c.check(waited < Duration::from_secs(5), "wait_timeout_while does not wait far longer");
            }
            Err(_) => c.check(false, "wait_timeout_while"),
        }
    }

    // RwLock: readers really share it (4 inside at once), and a writer
    // keeps its invariant (a + b == 1000) against 6 readers.
    let rw = Arc::new(RwLock::new((1000i64, 0i64)));
    let inside = Arc::new(AtomicUsize::new(0));
    let sharers: Vec<_> = (0..4)
        .map(|_| {
            let rw = Arc::clone(&rw);
            let inside = Arc::clone(&inside);
            thread::spawn(move || {
                let Ok(_g) = rw.read() else { return false };
                inside.fetch_add(1, Ordering::SeqCst);
                wait_until(Duration::from_secs(10), || inside.load(Ordering::SeqCst) >= 4)
            })
        })
        .collect();
    let shared = sharers.into_iter().all(|h| matches!(h.join(), Ok(true)));
    c.check(shared, "4 readers hold a RwLock at the same time");
    let stop = Arc::new(AtomicBool::new(false));
    let readers: Vec<_> = (0..6)
        .map(|_| {
            let rw = Arc::clone(&rw);
            let stop = Arc::clone(&stop);
            thread::spawn(move || {
                let mut reads = 0u64;
                while !stop.load(Ordering::Relaxed) {
                    let Ok(g) = rw.read() else { return None };
                    if g.0 + g.1 != 1000 {
                        return None;
                    }
                    reads += 1;
                }
                Some(reads)
            })
        })
        .collect();
    let writers: Vec<_> = (0..2)
        .map(|w| {
            let rw = Arc::clone(&rw);
            thread::spawn(move || {
                for i in 0..20_000i64 {
                    let Ok(mut g) = rw.write() else { return false };
                    let moved = (i + w) % 7;
                    g.0 -= moved;
                    black_box(&mut *g);
                    g.1 += moved;
                }
                true
            })
        })
        .collect();
    let wrote = writers.into_iter().all(|h| matches!(h.join(), Ok(true)));
    stop.store(true, Ordering::Relaxed);
    let consistent = readers.into_iter().all(|h| matches!(h.join(), Ok(Some(_))));
    c.check(wrote, "2 writers finish");
    c.check(consistent, "6 readers never see a half-written pair");

    // Barrier: 8 threads, 200 rounds, one leader each round.
    let barrier = Arc::new(Barrier::new(8));
    let leaders = Arc::new(AtomicUsize::new(0));
    let hs: Vec<_> = (0..8)
        .map(|_| {
            let barrier = Arc::clone(&barrier);
            let leaders = Arc::clone(&leaders);
            thread::spawn(move || {
                for _ in 0..200 {
                    if barrier.wait().is_leader() {
                        leaders.fetch_add(1, Ordering::SeqCst);
                    }
                }
            })
        })
        .collect();
    let all = hs.into_iter().all(|h| h.join().is_ok());
    c.check(all && leaders.load(Ordering::SeqCst) == 200, "a Barrier has one leader a round");

    // Channels: 8 producers into one, a rendezvous channel, time-outs and
    // disconnection.
    let (tx, rx) = mpsc::channel::<u64>();
    for p in 0..8u64 {
        let tx = tx.clone();
        thread::spawn(move || {
            for i in 0..5000 {
                if tx.send(p * 5000 + i).is_err() {
                    return;
                }
            }
        });
    }
    drop(tx);
    let (mut got, mut total) = (0u64, 0u64);
    for v in rx.iter() {
        got += 1;
        total += v;
    }
    c.check(got == 40_000 && total == 40_000 * 39_999 / 2, "8 senders, one receiver, every value");
    let (stx, srx) = mpsc::sync_channel::<u32>(0);
    let sender = thread::spawn(move || (0..100).all(|i| stx.send(i).is_ok()));
    let received: Vec<u32> = srx.iter().take(100).collect();
    c.check(matches!(sender.join(), Ok(true)), "a rendezvous channel's sender");
    c.check(received == (0..100).collect::<Vec<_>>(), "a rendezvous channel keeps the order");
    let (ttx, trx) = mpsc::channel::<u32>();
    let start = Instant::now();
    c.check(trx.recv_timeout(Duration::from_millis(30)) == Err(mpsc::RecvTimeoutError::Timeout),
            "recv_timeout on an empty channel times out");
    c.check(start.elapsed() >= Duration::from_millis(30), "recv_timeout waits its 30 ms");
    drop(ttx);
    c.check(trx.recv() == Err(mpsc::RecvError), "recv after every sender is gone");

    // OnceLock and LazyLock: initialised once, whoever races.
    static ONCE: OnceLock<u64> = OnceLock::new();
    static INITS: AtomicUsize = AtomicUsize::new(0);
    static LAZY: LazyLock<Vec<u32>> = LazyLock::new(|| {
        INITS.fetch_add(1, Ordering::SeqCst);
        (0..1000).collect()
    });
    let hs: Vec<_> = (0..16u64)
        .map(|i| {
            thread::spawn(move || {
                let v = *ONCE.get_or_init(|| {
                    INITS.fetch_add(1, Ordering::SeqCst);
                    thread::sleep(Duration::from_millis(5));
                    100 + i
                });
                (v, LAZY.len())
            })
        })
        .collect();
    let results: Vec<_> = hs.into_iter().filter_map(|h| h.join().ok()).collect();
    let first = results.first().map(|r| r.0);
    c.check(results.len() == 16 && results.iter().all(|r| Some(r.0) == first && r.1 == 1000),
            "16 threads see one OnceLock value and one LazyLock");
    c.check(INITS.load(Ordering::SeqCst) == 2, "OnceLock and LazyLock each initialised once");
}

// --------------------------------------------------------------- tls --

static TLS_DROPS: AtomicUsize = AtomicUsize::new(0);

struct DropCounter(usize);

impl Drop for DropCounter {
    fn drop(&mut self) {
        TLS_DROPS.fetch_add(self.0, Ordering::SeqCst);
    }
}

#[repr(align(64))]
struct Aligned64([u8; 64]);
#[repr(align(4096))]
struct Aligned4096([u8; 32]);

thread_local! {
    static COUNTER: Cell<u64> = const { Cell::new(7) };
    static NAME: RefCell<String> = RefCell::new(String::from("unset"));
    static BIG: RefCell<[u8; 65536]> = const { RefCell::new([0; 65536]) };
    static ALIGN64: Aligned64 = const { Aligned64([1; 64]) };
    static ALIGN4096: Aligned4096 = const { Aligned4096([2; 32]) };
    static DROPPER: RefCell<Option<DropCounter>> = const { RefCell::new(None) };
}

/// What one thread sees of its thread-locals after setting them to `i`.
fn tls_round(i: usize, barrier: &Barrier) -> Result<(), String> {
    if COUNTER.get() != 7 {
        return Err(format!("thread {}: COUNTER starts at {}, not 7", i, COUNTER.get()));
    }
    if NAME.with_borrow(|n| n != "unset") {
        return Err(format!("thread {}: NAME does not start unset", i));
    }
    COUNTER.set(i as u64 * 10);
    NAME.with_borrow_mut(|n| *n = format!("thread {}", i));
    BIG.with_borrow_mut(|b| b.fill(i as u8));
    DROPPER.with_borrow_mut(|d| *d = Some(DropCounter(1)));
    barrier.wait(); // every thread has written its own values
    thread::sleep(Duration::from_millis(5));
    if COUNTER.get() != i as u64 * 10 {
        return Err(format!("thread {}: COUNTER is {}", i, COUNTER.get()));
    }
    if NAME.with_borrow(|n| *n != format!("thread {}", i)) {
        return Err(format!("thread {}: NAME changed", i));
    }
    if !BIG.with_borrow(|b| b.iter().all(|&x| x == i as u8)) {
        return Err(format!("thread {}: its 64 KiB thread-local changed", i));
    }
    let a64 = ALIGN64.with(|a| (a as *const Aligned64 as usize, a.0[63]));
    let a4k = ALIGN4096.with(|a| (a as *const Aligned4096 as usize, a.0[31]));
    if a64.0 % 64 != 0 || a64.1 != 1 {
        return Err(format!("thread {}: ALIGN64 at {:#x} holds {}", i, a64.0, a64.1));
    }
    if a4k.0 % 4096 != 0 || a4k.1 != 2 {
        return Err(format!("thread {}: ALIGN4096 at {:#x} holds {}", i, a4k.0, a4k.1));
    }
    Ok(())
}

fn tls(c: &mut Checks) {
    c.check(COUNTER.get() == 7, "main's COUNTER starts at its initial value");
    COUNTER.set(1234);
    let threads = 16;
    let barrier = Arc::new(Barrier::new(threads));
    let hs: Vec<_> = (0..threads)
        .map(|i| {
            let barrier = Arc::clone(&barrier);
            thread::spawn(move || tls_round(i + 1, &barrier))
        })
        .collect();
    for (i, h) in hs.into_iter().enumerate() {
        match h.join() {
            Ok(Ok(())) => c.check(true, ""),
            Ok(Err(e)) => c.check(false, &e),
            Err(_) => c.check(false, &format!("thread {} ended badly", i + 1)),
        }
    }
    c.check(COUNTER.get() == 1234, "main's COUNTER is its own");
    c.check(ALIGN4096.with(|a| a as *const Aligned4096 as usize % 4096 == 0),
            "main's page-aligned thread-local is aligned");
    // Every thread's destructor ran when it ended (std registers them with
    // musl's pthread keys: musl has no __cxa_thread_atexit_impl).
    c.check(TLS_DROPS.load(Ordering::SeqCst) == threads, "thread-local destructors ran at thread exit");
    // And again with threads that end while others still run.
    TLS_DROPS.store(0, Ordering::SeqCst);
    for _ in 0..10 {
        let hs: Vec<_> = (0..8)
            .map(|_| thread::spawn(|| DROPPER.with_borrow_mut(|d| *d = Some(DropCounter(1)))))
            .collect();
        for h in hs {
            let _ = h.join();
        }
    }
    c.check(TLS_DROPS.load(Ordering::SeqCst) == 80, "80 more destructors in 10 rounds");
}

// ------------------------------------------------------------- files --

fn files(c: &mut Checks) {
    let base = env::temp_dir().join(format!("rusttests-{}", process::id()));
    let _ = fs::remove_dir_all(&base); // a leftover of an earlier, killed run
    if c.ok(fs::create_dir_all(base.join("a/b/c")), "create_dir_all a/b/c").is_none() {
        return;
    }
    c.fails_with(fs::create_dir(base.join("a")), ErrorKind::AlreadyExists, "create_dir of an existing folder");

    // Write, read back, append, seek, truncate.
    let f1 = base.join("one.txt");
    c.ok(fs::write(&f1, b"hello, Kovalen\n"), "write one.txt");
    c.check(fs::read_to_string(&f1).ok().as_deref() == Some("hello, Kovalen\n"), "read one.txt back");
    if let Some(mut f) = c.ok(OpenOptions::new().append(true).open(&f1), "open one.txt to append") {
        c.ok(f.write_all(b"second line\n"), "append");
        c.ok(f.sync_all(), "sync_all");
    }
    c.check(fs::read_to_string(&f1).ok().as_deref() == Some("hello, Kovalen\nsecond line\n"),
            "append went to the end");
    if let Some(mut f) = c.ok(OpenOptions::new().read(true).write(true).open(&f1), "open read+write") {
        let mut word = [0u8; 7];
        c.check(f.seek(SeekFrom::Start(7)).ok() == Some(7), "seek to 7");
        c.check(f.read_exact(&mut word).is_ok() && &word == b"Kovalen", "read at 7");
        c.check(f.seek(SeekFrom::End(-5)).ok() == Some(22), "seek from the end");
        c.check(f.seek(SeekFrom::Current(1)).ok() == Some(23), "seek from here");
        c.ok(f.set_len(5), "set_len 5");
        c.check(f.metadata().map(|m| m.len()).ok() == Some(5), "the file is 5 bytes after set_len");
        c.ok(f.set_len(10_000), "set_len 10,000 (grow)");
    }
    match fs::read(&f1) {
        Ok(data) => c.check(data.len() == 10_000 && &data[..5] == b"hello" && data[5..].iter().all(|&b| b == 0),
                            "a grown file reads as zeros"),
        Err(e) => c.check(false, &format!("read the grown file: {}", e)),
    }

    // A big file, written in pieces and read back whole.
    let big = base.join("a/b/big.bin");
    let pattern: Vec<u8> = (0..(3 << 20)).map(|i: u32| (i.wrapping_mul(2654435761) >> 24) as u8).collect();
    if let Some(mut f) = c.ok(File::create(&big), "create big.bin") {
        let all = pattern.chunks(65536 + 17).all(|ch| f.write_all(ch).is_ok());
        c.check(all, "write 3 MiB in uneven pieces");
    }
    c.check(fs::read(&big).ok().as_deref() == Some(&pattern[..]), "3 MiB read back the same");

    // Metadata.
    match fs::metadata(&big) {
        Ok(m) => {
            c.check(m.is_file() && !m.is_dir() && m.len() == pattern.len() as u64, "metadata of a file");
            c.check(m.modified().is_ok(), "a file has a modified time");
        }
        Err(e) => c.check(false, &format!("metadata big.bin: {}", e)),
    }
    c.check(fs::metadata(base.join("a/b")).map(|m| m.is_dir()).unwrap_or(false), "metadata of a folder");
    c.check(fs::symlink_metadata(&f1).map(|m| m.file_type().is_file()).unwrap_or(false), "symlink_metadata");
    c.check(base.join("a/b/c").exists() && !base.join("nothing").exists(), "Path::exists");

    // Copy (std tries copy_file_range, then falls back to read and write).
    let copied = base.join("copy.bin");
    c.check(fs::copy(&big, &copied).ok() == Some(pattern.len() as u64), "fs::copy says how much");
    c.check(fs::read(&copied).ok().as_deref() == Some(&pattern[..]), "the copy is the same");

    // Rename: plain, into a folder, and over an existing file.
    let f2 = base.join("two.txt");
    c.ok(fs::rename(&f1, &f2), "rename one.txt to two.txt");
    c.check(!f1.exists() && f2.exists(), "the old name is gone");
    let moved = base.join("a/b/c/two.txt");
    c.ok(fs::rename(&f2, &moved), "rename into a folder");
    c.ok(fs::write(&f1, b"replace me"), "write a file to replace");
    c.ok(fs::rename(&moved, &f1), "rename over an existing file");
    c.check(fs::metadata(&f1).map(|m| m.len()).ok() == Some(10_000), "rename replaced the file");

    // read_dir: the names, each once.
    for name in ["x1", "x2", "x3"] {
        c.ok(fs::write(base.join("a").join(name), name), "write a file to list");
    }
    match fs::read_dir(base.join("a")) {
        Ok(entries) => {
            let mut names: Vec<String> = Vec::new();
            let mut kinds_ok = true;
            for e in entries {
                match e {
                    Ok(e) => {
                        let name = e.file_name().to_string_lossy().into_owned();
                        let is_dir = e.file_type().map(|t| t.is_dir()).unwrap_or(false);
                        kinds_ok &= is_dir == (name == "b");
                        names.push(name);
                    }
                    Err(err) => c.check(false, &format!("read_dir entry: {}", err)),
                }
            }
            names.sort();
            c.check(names == ["b", "x1", "x2", "x3"], &format!("read_dir lists b x1 x2 x3, got {:?}", names));
            c.check(kinds_ok, "read_dir's file types");
        }
        Err(e) => c.check(false, &format!("read_dir: {}", e)),
    }

    // A path relative to the current folder, canonicalize.
    match fs::canonicalize(base.join("a/b/../x1")) {
        Ok(p) => c.check(p == base.join("a/x1"), &format!("canonicalize gives {:?}", p)),
        Err(e) => c.check(false, &format!("canonicalize: {}", e)),
    }

    // Errors carry the right kind.
    c.fails_with(File::open(base.join("missing")), ErrorKind::NotFound, "open a missing file");
    c.fails_with(OpenOptions::new().write(true).create_new(true).open(&f1),
                 ErrorKind::AlreadyExists, "create_new over an existing file");
    c.check(fs::remove_dir(base.join("a")).is_err(), "remove_dir of a folder that is not empty fails");
    c.fails_with(fs::remove_file(base.join("missing")), ErrorKind::NotFound, "remove a missing file");
    c.check(File::open(base.join("a")).and_then(|mut f| f.read(&mut [0u8; 4])).is_err(),
            "reading a folder as a file fails");

    // Remove: a file, an empty folder, then the whole tree.
    c.ok(fs::remove_file(&copied), "remove_file");
    c.check(!copied.exists(), "the removed file is gone");
    c.ok(fs::create_dir(base.join("empty")), "create_dir empty");
    c.ok(fs::remove_dir(base.join("empty")), "remove_dir empty");
    c.ok(fs::remove_dir_all(&base), "remove_dir_all of the whole tree");
    c.check(!base.exists(), "the tree is gone");
}

// -------------------------------------------------------------- time --

fn time(c: &mut Checks) {
    // Instant never goes back, in one thread and in eight.
    let mut last = Instant::now();
    let mut monotonic = true;
    for _ in 0..100_000 {
        let now = Instant::now();
        monotonic &= now >= last;
        last = now;
    }
    c.check(monotonic, "100,000 Instants never go back");
    let hs: Vec<_> = (0..8)
        .map(|_| {
            thread::spawn(|| {
                let mut last = Instant::now();
                for _ in 0..20_000 {
                    let now = Instant::now();
                    if now < last {
                        return false;
                    }
                    last = now;
                }
                true
            })
        })
        .collect();
    c.check(hs.into_iter().all(|h| matches!(h.join(), Ok(true))), "Instant is monotonic in 8 threads");

    // A shared clock: an Instant taken in one thread, compared in another.
    let before = Instant::now();
    let after = thread::spawn(Instant::now).join();
    c.check(matches!(after, Ok(a) if a >= before), "Instants agree across threads");

    // sleep sleeps at least as long, and not far longer.
    for ms in [1u64, 20, 100] {
        let start = Instant::now();
        thread::sleep(Duration::from_millis(ms));
        let slept = start.elapsed();
        c.check(slept >= Duration::from_millis(ms), &format!("sleep({} ms) took {:?}", ms, slept));
        c.check(slept < Duration::from_millis(ms + 2000), &format!("sleep({} ms) took {:?}", ms, slept));
    }
    // Instant and SystemTime move together over a sleep. Kovalen
    // re-anchors the wall clock to the real-time clock's second each
    // minute; since K589 a re-anchor moves it by the timer's drift (about
    // a millisecond a minute in QEMU), not by a late look's half second.
    // A setting of the clock may still step it, so it must agree in one of
    // three tries, and every disagreement is shown.
    let mut agreed = false;
    for _ in 0..3 {
        let (i0, s0) = (Instant::now(), SystemTime::now());
        thread::sleep(Duration::from_millis(200));
        let (di, ds) = (i0.elapsed(), SystemTime::now().duration_since(s0));
        match ds {
            Ok(ds) => {
                let gap = if ds > di { ds - di } else { di - ds };
                if gap < Duration::from_millis(100) {
                    agreed = true;
                    break;
                }
                println!("rusttests time: over a sleep, Instant {:?} and SystemTime {:?} (a step?)", di, ds);
            }
            Err(e) => println!("rusttests time: SystemTime went back {:?} (a step?)", e.duration()),
        }
    }
    c.check(agreed, "Instant and SystemTime agree over a sleep (in one of three tries)");

    // The wall clock is set (after 2024) and before 2200.
    match SystemTime::now().duration_since(UNIX_EPOCH) {
        Ok(d) => {
            println!("rusttests time: the wall clock says {} s after 1970", d.as_secs());
            c.check(d.as_secs() > 1_704_067_200 && d.as_secs() < 7_258_118_400, "SystemTime is a real date");
        }
        Err(_) => c.check(false, "SystemTime is before 1970"),
    }

    // A new file's modified time is the wall clock's.
    let path = env::temp_dir().join(format!("rusttests-time-{}", process::id()));
    let t0 = SystemTime::now();
    if c.ok(fs::write(&path, b"time"), "write a file for its time").is_some() {
        match fs::metadata(&path).and_then(|m| m.modified()) {
            Ok(m) => {
                let off = match m.duration_since(t0) {
                    Ok(d) => d,
                    Err(e) => e.duration(),
                };
                c.check(off < Duration::from_secs(5), &format!("a new file's time is {:?} from now", off));
            }
            Err(e) => c.check(false, &format!("modified: {}", e)),
        }
        c.ok(fs::remove_file(&path), "remove the time file");
    }
}

// --------------------------------------------------------------- env --

fn environment(c: &mut Checks, given: &[String]) {
    // The kernel's test passes: env alpha "two words" ünï
    let args: Vec<String> = env::args().collect();
    c.check(args.len() == 2 + given.len(), &format!("{} arguments", args.len()));
    c.check(given == ["alpha", "two words", "ünï"], &format!("the arguments as given: {:?}", given));
    c.check(env::args_os().count() == args.len(), "args_os has the same count");

    c.check(env::var("PATH").is_ok(), "PATH is set");
    c.check(env::var("RUSTTESTS_NOT_SET") == Err(env::VarError::NotPresent), "an unset variable");
    env::set_var("RUSTTESTS_X", "one=two");
    c.check(env::var("RUSTTESTS_X").as_deref() == Ok("one=two"), "set_var then var");
    c.check(env::vars().any(|(k, v)| k == "RUSTTESTS_X" && v == "one=two"), "vars lists it");
    env::set_var("RUSTTESTS_X", "three");
    c.check(env::var("RUSTTESTS_X").as_deref() == Ok("three"), "set_var again replaces");
    env::remove_var("RUSTTESTS_X");
    c.check(env::var("RUSTTESTS_X").is_err(), "remove_var");
    // A variable set here is seen by another thread.
    env::set_var("RUSTTESTS_Y", "y");
    c.check(matches!(thread::spawn(|| env::var("RUSTTESTS_Y")).join(), Ok(Ok(ref v)) if v == "y"),
            "a thread sees the environment");

    // The current folder.
    let start = env::current_dir();
    c.check(matches!(start, Ok(ref p) if p.is_absolute()), "current_dir is absolute");
    let tmp = env::temp_dir();
    c.check(tmp == Path::new("/tmp") || env::var_os("TMPDIR").is_some(), "temp_dir is /tmp");
    if c.ok(env::set_current_dir(&tmp), "set_current_dir /tmp").is_some() {
        c.check(env::current_dir().ok().as_deref() == Some(tmp.as_path()), "current_dir follows");
        let name = format!("rusttests-rel-{}", process::id());
        c.ok(fs::write(&name, b"relative"), "write by a relative name");
        c.check(fs::read(tmp.join(&name)).ok().as_deref() == Some(&b"relative"[..]),
                "a relative name is in the current folder");
        let _ = fs::remove_file(&name);
        if let Ok(p) = start {
            c.ok(env::set_current_dir(&p), "back to the first folder");
        }
    }
    c.fails_with(env::set_current_dir("/no/such/folder"), ErrorKind::NotFound, "set_current_dir to nowhere");
    // current_exe: checked by `rusttests self` (K587).
    println!("rusttests env: std::env::consts::OS is {:?} (the linux-musl target's)", env::consts::OS);
}

// -------------------------------------------------------------- self --

// musl's own functions (Kovalen's versions: user/musl/overlay/src/thread/),
// which std does not expose. Signatures as in <pthread.h> / <sys/prctl.h>.
extern "C" {
    fn pthread_self() -> usize;
    fn pthread_setname_np(thread: usize, name: *const std::ffi::c_char) -> i32;
    fn pthread_getname_np(thread: usize, name: *mut std::ffi::c_char, len: usize) -> i32;
    fn prctl(op: i32, a: usize, b: usize, c: usize, d: usize) -> i32;
}
const PR_SET_NAME: i32 = 15;
const PR_GET_NAME: i32 = 16;
const ERANGE: i32 = 34;
const ESRCH: i32 = 3;
/// The kernel's test looks for the named threads while this file exists,
/// and writes GO when it has.
const SELF_READY: &str = "/tmp/rusttests-self.ready";
const SELF_GO: &str = "/tmp/rusttests-self.go";

/// A thread's name as the kernel keeps it (pthread_getname_np).
fn name_of(thread: usize) -> Result<String, i32> {
    let mut buffer = [0 as std::ffi::c_char; 64];
    // SAFETY: the buffer holds 64 bytes and the call writes at most that
    // many, '\0' included.
    let r = unsafe { pthread_getname_np(thread, buffer.as_mut_ptr(), buffer.len()) };
    if r != 0 {
        return Err(r);
    }
    // SAFETY: on success the buffer holds a '\0'-terminated name.
    Ok(unsafe { std::ffi::CStr::from_ptr(buffer.as_ptr()) }.to_string_lossy().into_owned())
}

fn set_name_of(thread: usize, name: &[u8]) -> i32 {
    let Ok(name) = std::ffi::CString::new(name) else { return -1 };
    // SAFETY: a '\0'-terminated name; `thread` is a live thread of ours.
    unsafe { pthread_setname_np(thread, name.as_ptr()) }
}

#[inline(never)]
fn backtrace_here() -> String {
    std::backtrace::Backtrace::force_capture().to_string()
}

fn myself(c: &mut Checks) {
    // current_exe: /proc/self/exe answered by Kovalen's musl with the path
    // the kernel gave the program at its start (AT_EXECFN).
    match env::current_exe() {
        Ok(p) => {
            println!("rusttests self: current_exe is {:?}", p);
            c.check(p.is_absolute() && p.file_name().is_some_and(|n| n == "rusttests"),
                    "current_exe names this program's file");
            let head = fs::read(&p).ok().map(|b| b.get(..4).map(<[u8]>::to_vec));
            c.check(head == Some(Some(b"\x7fELF".to_vec())), "current_exe's file is a program");
        }
        Err(e) => c.check(false, &format!("current_exe: {}", e)),
    }
    // Another link in /proc is still not there.
    c.check(fs::read_link("/proc/self/cwd").is_err(), "the rest of /proc is not there");

    // std names a thread from inside it (prctl(PR_SET_NAME), cut to 15).
    let (named_tx, named_rx) = mpsc::channel::<Result<String, i32>>();
    let hold = Arc::new((Mutex::new(false), Condvar::new()));
    let hold2 = Arc::clone(&hold);
    let worker = thread::Builder::new().name("rt-worker-7".into()).spawn(move || {
        // SAFETY: pthread_self has no preconditions.
        let _ = named_tx.send(name_of(unsafe { pthread_self() }));
        let (lock, cond) = &*hold2;
        let mut go = lock.lock().unwrap_or_else(|e| e.into_inner());
        while !*go {
            go = cond.wait(go).unwrap_or_else(|e| e.into_inner());
        }
    });
    let worker = match worker {
        Ok(w) => w,
        Err(e) => {
            c.check(false, &format!("spawn a named thread: {}", e));
            return;
        }
    };
    let seen = named_rx.recv_timeout(Duration::from_secs(10));
    c.check(matches!(seen, Ok(Ok(ref n)) if n == "rt-worker-7"),
            &format!("a std thread's name reached the kernel: {:?}", seen));
    // Named from the outside (another thread of ours), by its pthread_t.
    use std::os::unix::thread::JoinHandleExt;
    let other = worker.as_pthread_t() as usize;
    c.check(set_name_of(other, b"rt-renamed") == 0, "name another thread of the program");
    c.check(name_of(other).as_deref() == Ok("rt-renamed"), "and read it back");
    // Too long (31 bytes is Kovalen's most): refused, not cut.
    c.check(set_name_of(other, &[b'n'; 32]) == ERANGE, "a 32-byte name is ERANGE");
    c.check(set_name_of(other, &[b'n'; 31]) == 0, "a 31-byte name is fine");
    c.check(name_of(other).map(|n| n.len()) == Ok(31), "and kept whole");
    // Controls are shown as '?' (the kernel's rule for text people read).
    c.check(set_name_of(other, b"rt-\x1b[31mred") == 0, "a name with an escape");
    c.check(name_of(other).as_deref() == Ok("rt-?[31mred"), "the escape kept as '?'");
    c.check(set_name_of(other, b"rt-renamed") == 0, "the name again for the kernel's test");
    // A small buffer: ERANGE, as on Linux.
    let mut small = [0 as std::ffi::c_char; 8];
    // SAFETY: the call is told the buffer's size and refuses before writing.
    c.check(unsafe { pthread_getname_np(other, small.as_mut_ptr(), small.len()) } == ERANGE,
            "a buffer under 16 bytes is ERANGE");
    // prctl on the main thread: cut to 15, as Linux does.
    let long = std::ffi::CString::new("rt-main-thread-long-name").unwrap_or_default();
    // SAFETY: a '\0'-terminated name; PR_SET_NAME reads at most 16 bytes.
    c.check(unsafe { prctl(PR_SET_NAME, long.as_ptr() as usize, 0, 0, 0) } == 0, "prctl(PR_SET_NAME)");
    let mut back = [0u8; 16];
    // SAFETY: PR_GET_NAME writes 16 bytes.
    c.check(unsafe { prctl(PR_GET_NAME, back.as_mut_ptr() as usize, 0, 0, 0) } == 0, "prctl(PR_GET_NAME)");
    c.check(&back[..] == b"rt-main-thread-\0", "PR_SET_NAME cut to 15 bytes, as Linux");

    // Now the kernel's test reads the names in its own lists.
    if c.ok(fs::write(SELF_READY, b"ready"), "say the names are set").is_some() {
        let start = Instant::now();
        while !Path::new(SELF_GO).exists() && start.elapsed() < Duration::from_secs(20) {
            thread::sleep(Duration::from_millis(20));
        }
        c.check(Path::new(SELF_GO).exists(), "the kernel's test looked at the names");
        let _ = fs::remove_file(SELF_READY);
        let _ = fs::remove_file(SELF_GO);
    }
    {
        let (lock, cond) = &*hold;
        *lock.lock().unwrap_or_else(|e| e.into_inner()) = true;
        cond.notify_all();
    }
    c.check(worker.join().is_ok(), "the named thread ended");
    // An ended thread can't be named (its pthread_t is gone: not tried);
    // a thread of another program can't be reached through a pthread_t at
    // all - the kernel's own test tries ids of other programs (ESRCH).
    let _ = ESRCH;

    // A backtrace: std finds the program's file (current_exe) and reads
    // its symbol table (the shipped program keeps it: strip --strip-debug;
    // without debug information only functions that were not inlined are
    // named, so the one asked for is marked #[inline(never)]).
    let trace = backtrace_here();
    let named = trace.contains("rusttests::backtrace_here");
    if !named {
        println!("rusttests self: the backtrace was:\n{}", trace);
    }
    c.check(named, "a backtrace names this program's functions");
}

// ------------------------------------------------------------- alloc --

fn alloc(c: &mut Checks) {
    // Vec growth to 32 MiB, one push at a time (realloc keeps the data).
    let mut v: Vec<u64> = Vec::new();
    let mut reallocs = 0;
    let mut cap = v.capacity();
    for i in 0..(4u64 << 20) {
        v.push(i);
        if v.capacity() != cap {
            cap = v.capacity();
            reallocs += 1;
        }
    }
    c.check(v.iter().enumerate().all(|(i, &x)| x == i as u64), "a Vec grown to 32 MiB keeps its values");
    c.check(reallocs > 10, "the Vec grew in steps");
    drop(v);

    // One big zeroed block (calloc: fresh mappings are zero).
    let zeros = vec![0u8; 48 << 20];
    c.check(zeros.iter().step_by(4093).all(|&b| b == 0), "48 MiB of zeros");
    drop(zeros);

    // Many small ones, freed out of order.
    let mut boxes: Vec<Box<[u64; 3]>> = (0..200_000u64).map(|i| Box::new([i, i + 1, i + 2])).collect();
    let mut i = 0;
    boxes.retain(|_| {
        i += 1;
        i % 3 != 0
    });
    let ok = boxes.iter().all(|b| b[1] == b[0] + 1 && b[2] == b[0] + 2);
    c.check(ok && boxes.len() == 133_334, "200,000 small boxes, a third freed");
    drop(boxes);

    // Maps, strings.
    let map: HashMap<u32, u32> = (0..100_000).map(|i| (i, i * 2)).collect();
    c.check(map.len() == 100_000 && map.get(&77_777) == Some(&155_554), "a HashMap of 100,000");
    let tree: BTreeMap<u32, String> = (0..50_000).map(|i| (i, i.to_string())).collect();
    c.check(tree.get(&49_999).map(String::as_str) == Some("49999"), "a BTreeMap of 50,000 strings");
    let mut s = String::new();
    for i in 0..100_000 {
        s.push_str(&i.to_string());
    }
    c.check(s.len() == 488_890, "a string built from 100,000 pieces");

    // Alignment: std::alloc with alignments up to a page and beyond.
    for (size, align) in [(1usize, 64usize), (100, 128), (5000, 4096), (3 * 4096, 4096), (64, 1 << 16)] {
        let Ok(layout) = std::alloc::Layout::from_size_align(size, align) else {
            c.check(false, "Layout");
            continue;
        };
        unsafe {
            let p = std::alloc::alloc(layout);
            c.check(!p.is_null() && p as usize % align == 0, &format!("alloc {} bytes aligned to {}", size, align));
            if !p.is_null() {
                p.write_bytes(0xa5, size);
                std::alloc::dealloc(p, layout);
            }
        }
    }

    // Asking for too much fails cleanly instead of ending the program.
    let mut huge: Vec<u8> = Vec::new();
    c.check(huge.try_reserve(1 << 40).is_err(), "try_reserve of 1 TiB fails cleanly");
    c.check(huge.try_reserve(usize::MAX / 2).is_err(), "try_reserve of half the address space fails");
    c.check(huge.try_reserve(4096).is_ok(), "and a small try_reserve after it works");

    // Allocation from 8 threads at once.
    let hs: Vec<_> = (0..8u64)
        .map(|t| {
            thread::spawn(move || {
                let mut keep: Vec<Vec<u64>> = Vec::new();
                for i in 0..20_000u64 {
                    keep.push(vec![t ^ i; (i % 61) as usize + 1]);
                    if i % 4 == 0 {
                        keep.swap_remove((i as usize * 7) % keep.len());
                    }
                }
                keep.iter().all(|v| v.iter().all(|&x| x == v[0]))
            })
        })
        .collect();
    c.check(hs.into_iter().all(|h| matches!(h.join(), Ok(true))), "8 threads allocate at once");
}

// ----------------------------------------------------------- process --

fn child(args: &[String]) -> ExitCode {
    match args.first().map(String::as_str) {
        // Prints its greeting (from the environment) on stdout, a word on
        // stderr, and exits with the code it was given.
        Some("greet") => {
            let greeting = env::var("RUSTTESTS_GREETING").unwrap_or_default();
            println!("greeting={}", greeting);
            eprintln!("child stderr");
            let code = args.get(1).and_then(|c| c.parse::<u8>().ok()).unwrap_or(0);
            ExitCode::from(code)
        }
        // Reads stdin to its end and says what it read.
        Some("cat") => {
            let mut s = String::new();
            match io::stdin().read_to_string(&mut s) {
                Ok(_) => {
                    println!("got {}", s.trim_end());
                    ExitCode::SUCCESS
                }
                Err(_) => ExitCode::from(2),
            }
        }
        // Waits to be killed (at most 60 s).
        Some("wait") => {
            thread::sleep(Duration::from_secs(60));
            ExitCode::from(3)
        }
        _ => ExitCode::from(100),
    }
}

fn processes(c: &mut Checks, me: &str) {
    // output(): stdout, stderr, the environment, the exit code.
    let out = Command::new(me)
        .args(["child", "greet", "7"])
        .env("RUSTTESTS_GREETING", "from the parent")
        .output();
    if let Some(out) = c.ok(out, "Command::output") {
        c.check(out.status.code() == Some(7), &format!("the child's exit code: {:?}", out.status));
        c.check(String::from_utf8_lossy(&out.stdout) == "greeting=from the parent\n",
                &format!("the child's stdout: {:?}", String::from_utf8_lossy(&out.stdout)));
        c.check(String::from_utf8_lossy(&out.stderr) == "child stderr\n", "the child's stderr");
    }
    // status() with the output inherited, exit 0.
    let status = Command::new(me).args(["child", "greet", "0"]).stdout(Stdio::null()).stderr(Stdio::null()).status();
    c.check(matches!(status, Ok(s) if s.success()), "Command::status of a child that exits 0");

    // stdin through a pipe.
    let spawned = Command::new(me)
        .args(["child", "cat"])
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .spawn();
    if let Some(mut child) = c.ok(spawned, "spawn with piped stdin") {
        if let Some(mut stdin) = child.stdin.take() {
            c.ok(stdin.write_all(b"ping\n"), "write to the child's stdin");
        } // dropped: the child sees the end
        if let Some(out) = c.ok(child.wait_with_output(), "wait_with_output") {
            c.check(out.status.success() && out.stdout == b"got ping\n",
                    &format!("the child read its stdin: {:?}", String::from_utf8_lossy(&out.stdout)));
        }
    }

    // kill: the child ends by a signal.
    if let Some(mut child) = c.ok(Command::new(me).args(["child", "wait"]).spawn(), "spawn a child to kill") {
        c.check(matches!(child.try_wait(), Ok(None)), "try_wait on a running child");
        c.ok(child.kill(), "kill the child");
        match child.wait() {
            Ok(s) => {
                use std::os::unix::process::ExitStatusExt;
                c.check(!s.success() && s.signal() == Some(9), &format!("the killed child's status: {:?}", s));
            }
            Err(e) => c.check(false, &format!("wait for the killed child: {}", e)),
        }
    }

    // A program that is not there.
    c.fails_with(Command::new("no-such-program-here").spawn(), ErrorKind::NotFound, "spawn a missing program");
    c.check(process::id() > 0, "process::id");
}

// --------------------------------------------------------------- net --

fn net(c: &mut Checks) {
    // TCP: a server thread upper-cases what each client sends.
    let Some(listener) = c.ok(TcpListener::bind((Ipv4Addr::LOCALHOST, 0)), "bind a TCP listener") else {
        return;
    };
    let Some(addr) = c.ok(listener.local_addr(), "the listener's address") else { return };
    c.check(addr.port() != 0 && addr.ip() == Ipv4Addr::LOCALHOST, "the listener has a port on 127.0.0.1");
    let clients = 10;
    let server = thread::spawn(move || -> Result<usize, String> {
        let mut served = 0;
        for _ in 0..clients {
            let (mut s, peer) = listener.accept().map_err(|e| format!("accept: {}", e))?;
            if !peer.ip().is_loopback() {
                return Err(format!("peer {}", peer));
            }
            let mut buf = Vec::new();
            s.read_to_end(&mut buf).map_err(|e| format!("server read: {}", e))?;
            s.write_all(&buf.to_ascii_uppercase()).map_err(|e| format!("server write: {}", e))?;
            served += 1;
        }
        Ok(served)
    });
    for i in 0..clients {
        let msg = format!("hello number {} {}", i, "x".repeat(i * 3000));
        let result = (|| -> io::Result<Vec<u8>> {
            let mut s = TcpStream::connect(addr)?;
            s.set_nodelay(true)?;
            if !s.nodelay()? {
                return Err(io::Error::other("nodelay not kept"));
            }
            s.write_all(msg.as_bytes())?;
            s.shutdown(Shutdown::Write)?;
            let mut back = Vec::new();
            s.read_to_end(&mut back)?;
            Ok(back)
        })();
        match result {
            Ok(back) => c.check(back == msg.to_ascii_uppercase().as_bytes(), &format!("TCP client {} echoed", i)),
            Err(e) => c.check(false, &format!("TCP client {}: {}", i, e)),
        }
    }
    match server.join() {
        Ok(Ok(n)) => c.check(n == clients, "the server served every client"),
        Ok(Err(e)) => c.check(false, &e),
        Err(_) => c.check(false, "the server thread ended badly"),
    }

    // A read time-out: no data comes.
    if let Some(l) = c.ok(TcpListener::bind("127.0.0.1:0"), "bind for the time-out") {
        if let Some(a) = c.ok(l.local_addr(), "its address") {
            if let Some(s) = c.ok(TcpStream::connect(a), "connect for the time-out") {
                let _keep = l.accept();
                c.ok(s.set_read_timeout(Some(Duration::from_millis(100))), "set_read_timeout");
                let start = Instant::now();
                let r = (&s).read(&mut [0u8; 16]);
                let waited = start.elapsed();
                c.check(matches!(r, Err(ref e) if e.kind() == ErrorKind::WouldBlock || e.kind() == ErrorKind::TimedOut),
                        &format!("a read with nothing to read times out: {:?}", r));
                c.check(waited >= Duration::from_millis(90) && waited < Duration::from_secs(5),
                        &format!("the time-out took {:?}", waited));
            }
        }
    }

    // Connecting where nobody listens is refused.
    let closed = TcpListener::bind("127.0.0.1:0").and_then(|l| l.local_addr());
    if let Some(a) = c.ok(closed, "a port to close") {
        // The listener is dropped: nobody listens there now.
        c.fails_with(TcpStream::connect_timeout(&a, Duration::from_secs(5)), ErrorKind::ConnectionRefused,
                     "connect to a closed port");
    }

    // UDP: two sockets, both ways, and a connected one.
    let pair = UdpSocket::bind("127.0.0.1:0").and_then(|a| UdpSocket::bind("127.0.0.1:0").map(|b| (a, b)));
    if let Some((a, b)) = c.ok(pair, "bind two UDP sockets") {
        let (Ok(aa), Ok(ba)) = (a.local_addr(), b.local_addr()) else {
            c.check(false, "UDP local addresses");
            return;
        };
        c.ok(b.set_read_timeout(Some(Duration::from_secs(5))), "UDP read time-out");
        c.ok(a.set_read_timeout(Some(Duration::from_secs(5))), "UDP read time-out");
        c.check(a.send_to(b"datagram", ba).ok() == Some(8), "send_to");
        let mut buf = [0u8; 64];
        match b.recv_from(&mut buf) {
            Ok((n, from)) => c.check(&buf[..n] == b"datagram" && from == aa, "recv_from: the data and who sent it"),
            Err(e) => c.check(false, &format!("recv_from: {}", e)),
        }
        if c.ok(b.connect(aa), "connect a UDP socket").is_some() {
            c.check(b.send(b"back").ok() == Some(4), "send on a connected UDP socket");
            match a.recv_from(&mut buf) {
                Ok((n, from)) => c.check(&buf[..n] == b"back" && from == ba, "the answer"),
                Err(e) => c.check(false, &format!("recv_from the answer: {}", e)),
            }
        }
    }

    // Numeric addresses resolve without a name service.
    match "127.0.0.1:8080".to_socket_addrs() {
        Ok(mut it) => c.check(it.next() == Some(SocketAddr::from(([127, 0, 0, 1], 8080))), "a numeric address"),
        Err(e) => c.check(false, &format!("to_socket_addrs of a number: {}", e)),
    }
    // localhost: musl's resolver. Reported, either way a clean answer.
    match "localhost:80".to_socket_addrs() {
        Ok(it) => println!("rusttests net: localhost is {:?}", it.collect::<Vec<_>>()),
        Err(e) => println!("rusttests net: localhost does not resolve: {}", e),
    }
}

// ------------------------------------------------------------ random --

fn random(c: &mut Checks) {
    // A HashMap's keys come from getrandom(GRND_INSECURE) (K584).
    println!("rusttests random: making a HashMap");
    let map: HashMap<&str, u32> = [("one", 1), ("two", 2)].into_iter().collect();
    c.check(map.get("two") == Some(&2), "a HashMap works");
    // The keys themselves: a fixed value's hash under this run's first
    // keys. Two RandomStates of one run differ only by a counter, so the
    // kernel test compares this line across two runs instead: random keys
    // make it differ (src/proc/rust_test.c).
    use std::hash::BuildHasher;
    let keys = std::collections::hash_map::RandomState::new();
    println!("rusttests random: a fixed value hashes to {:016x}", keys.hash_one(0x5eed_u64));
}

// ------------------------------------------------------------- bench --

fn bench(c: &mut Checks) {
    let rounds = 500;
    let start = Instant::now();
    let mut ok = true;
    for i in 0..rounds {
        ok &= matches!(thread::spawn(move || i).join(), Ok(v) if v == i);
    }
    let per = start.elapsed() / rounds;
    c.check(ok, "every bench thread joined");
    println!("rusttests bench: thread spawn+join {} us each ({} rounds)", per.as_micros(), rounds);

    let m = Mutex::new(0u64);
    let n = 1_000_000;
    let start = Instant::now();
    for _ in 0..n {
        if let Ok(mut g) = m.lock() {
            *g += 1;
        }
    }
    let ns = start.elapsed().as_nanos() / n as u128;
    c.check(m.lock().map(|g| *g).unwrap_or(0) == n, "the bench mutex counted");
    println!("rusttests bench: uncontended Mutex lock+unlock {} ns", ns);

    let (tx, rx) = mpsc::channel::<u32>();
    let start = Instant::now();
    let echo = thread::spawn(move || rx.iter().take(100_000).count());
    for i in 0..100_000 {
        let _ = tx.send(i);
    }
    let got = echo.join();
    c.check(matches!(got, Ok(100_000)), "the bench channel delivered");
    println!("rusttests bench: channel send+recv {} ns each", start.elapsed().as_nanos() / 100_000);
}

// -------------------------------------------------------------- main --

fn usage() -> Result<ExitCode, String> {
    Err("usage: rusttests threads|sync|tls|files|time|env ARGS|alloc|process|net|random|self|\
         exit N|exitcode N|mainerr|panic|panic-thread|overflow|bench"
        .into())
}

fn main() -> Result<ExitCode, String> {
    let args: Vec<String> = env::args().collect();
    let me = args.first().cloned().unwrap_or_else(|| "rusttests".into());
    let Some(what) = args.get(1) else { return usage() };
    let rest = &args[2..];
    let mut c = Checks::new(match what.as_str() {
        "threads" => "threads",
        "sync" => "sync",
        "tls" => "tls",
        "files" => "files",
        "time" => "time",
        "env" => "env",
        "alloc" => "alloc",
        "process" => "process",
        "net" => "net",
        "random" => "random",
        "self" => "self",
        "bench" => "bench",
        "child" => return Ok(child(rest)),
        "exit" => {
            let code = rest.first().and_then(|n| n.parse::<i32>().ok()).ok_or("exit wants a number")?;
            println!("rusttests exit: exiting with {}", code);
            process::exit(code);
        }
        "exitcode" => {
            let code = rest.first().and_then(|n| n.parse::<u8>().ok()).ok_or("exitcode wants 0-255")?;
            println!("rusttests exitcode: main returns {}", code);
            return Ok(ExitCode::from(code));
        }
        "mainerr" => return Err("a deliberate error from main".into()),
        "panic" => panic!("rusttests: a deliberate panic"),
        "panic-thread" => {
            let h = thread::Builder::new()
                .name("doomed".into())
                .spawn(|| panic!("rusttests: a deliberate panic in a thread"));
            let _ = h.map(|h| h.join());
            // With panic=abort the program ended in the thread already.
            println!("rusttests panic-thread: FAIL (the program went on after the panic)");
            return Ok(ExitCode::FAILURE);
        }
        "overflow" => {
            let h = thread::Builder::new()
                .name("deep".into())
                .stack_size(256 * 1024)
                .spawn(|| recurse(usize::MAX / 2));
            let _ = h.map(|h| h.join());
            println!("rusttests overflow: FAIL (the program went on after the overflow)");
            return Ok(ExitCode::FAILURE);
        }
        _ => return usage(),
    });
    match what.as_str() {
        "threads" => threads(&mut c),
        "sync" => sync(&mut c),
        "tls" => tls(&mut c),
        "files" => files(&mut c),
        "time" => time(&mut c),
        "env" => environment(&mut c, rest),
        "alloc" => alloc(&mut c),
        "process" => processes(&mut c, &me),
        "net" => net(&mut c),
        "random" => random(&mut c),
        "self" => myself(&mut c),
        "bench" => bench(&mut c),
        _ => unreachable!("every name above has a test"),
    }
    Ok(c.finish())
}
