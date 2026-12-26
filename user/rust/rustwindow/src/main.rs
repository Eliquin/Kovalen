//! rustwindow - Kovalen's own test of the Rust window crate
//! (`kovalen-window`, docs/RUST.md section 8) and of the flat window
//! interface under it (`user/wm/wm_flat.c`, version 3; K611, K625).
//!
//! The kernel's test (src/proc/rust_kovalen_window_test.c) starts a
//! desktop, runs `rustwindow`, and is the person at the pointer and the
//! keyboard. In order:
//!
//!   1. the clipboard: text (UTF-8, a NUL refused, over the limit
//!      refused), files (cut and copied, a relative path refused, the text
//!      copy of them), a picture (a 2x1 BMP, bytes that aren't one
//!      refused), `has`, `sequence`, `clear` - with no window open;
//!   2. the person's choices: every field in its range, and the same as
//!      the older `scale_percent` / `dark`;
//!   3. the window limit: 32 small windows open, the 33rd refused with
//!      -EMFILE and a message that says why;
//!   4. drag and drop between its own two windows - a target filling the
//!      screen and a source at the first cascade place: the test presses
//!      in the source and drags; the source starts a drag of two paths
//!      (copy or move), the target answers "copy" to every ENTER and OVER;
//!      round 1 is dropped (the target gets both paths, the source hears
//!      "dropped, copied"), round 2 cancelled with Esc (the target hears
//!      LEAVE, the source "cancelled");
//!   5. the system file chooser: Open (the test presses Down, Enter: the
//!      first .txt, which comes as a std File that reads and can't write),
//!      Save (Enter on the suggested name: written, closed, committed -
//!      the file is there only then), Cancel (Esc: -ECANCELED).
//!
//! Steps 4 and 5 say "ready" through files in /tmp the test waits for.
//! Every check prints "FAIL: what" when it fails; the program ends with
//! "rustwindow: PASS (N checks)" and exit 0, or "rustwindow: FAIL (k of N
//! checks failed)" and exit 1. Nothing is unwrapped: a failure is a FAIL
//! line, never a panic.

use kovalen_window as kw;
use std::fs;
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::time::{Duration, Instant};

const DIR: &str = "/tmp/rustwindow-dir";
const DND_READY: &str = "/tmp/rustwindow.dnd-ready";
const ROUND: &str = "/tmp/rustwindow.round";
const STEP: &str = "/tmp/rustwindow.step";
/// How long a step waits for the test (or the desktop).
const PATIENCE: Duration = Duration::from_secs(30);

struct Checks {
    run: usize,
    failed: usize,
}

impl Checks {
    fn check(&mut self, ok: bool, what: &str) {
        self.run += 1;
        if !ok {
            self.failed += 1;
            println!("FAIL: {}", what);
        }
    }
}

fn say(path: &str) {
    if let Err(e) = fs::write(path, b"ready") {
        println!("FAIL: cannot write {}: {}", path, e);
    }
}

/// The next event within `limit`, None when the time passed (or the
/// desktop is gone: said once).
fn next_event(limit: Instant) -> Option<kw::Event> {
    loop {
        let now = Instant::now();
        if now >= limit {
            return None;
        }
        match kw::wait(Some(limit - now)) {
            Ok(kw::Wait::Event(e)) => return Some(e),
            Ok(kw::Wait::Timeout) => return None,
            Ok(kw::Wait::Woken) => continue,
            Err(e) => {
                println!("rustwindow: waiting failed: {}", e);
                return None;
            }
        }
    }
}

// ------------------------------------------------------------ clipboard --

/// A BMP file of 2 x 1 pixels (24 bits, rows padded to 4 bytes).
fn tiny_bmp() -> Vec<u8> {
    let mut b = Vec::new();
    let file_size: u32 = 14 + 40 + 8;
    b.extend_from_slice(b"BM");
    b.extend_from_slice(&file_size.to_le_bytes());
    b.extend_from_slice(&0u32.to_le_bytes());
    b.extend_from_slice(&54u32.to_le_bytes());
    b.extend_from_slice(&40u32.to_le_bytes());
    b.extend_from_slice(&2i32.to_le_bytes());
    b.extend_from_slice(&1i32.to_le_bytes());
    b.extend_from_slice(&1u16.to_le_bytes());
    b.extend_from_slice(&24u16.to_le_bytes());
    b.extend_from_slice(&0u32.to_le_bytes());
    b.extend_from_slice(&8u32.to_le_bytes());
    b.extend_from_slice(&2835i32.to_le_bytes());
    b.extend_from_slice(&2835i32.to_le_bytes());
    b.extend_from_slice(&0u32.to_le_bytes());
    b.extend_from_slice(&0u32.to_le_bytes());
    b.extend_from_slice(&[0, 0, 255, 255, 0, 0, 0, 0]);
    b
}

fn clipboard(c: &mut Checks) {
    use kw::clipboard as cb;
    let before = cb::sequence();
    let text = "Kovalen \u{00fc}ber \u{2603}";
    c.check(cb::set_text(text).is_ok(), "copy text");
    c.check(cb::sequence() != before, "the sequence moved");
    c.check(cb::text().ok().flatten().as_deref() == Some(text), "the same text back");
    c.check(cb::has(cb::Format::Text) && !cb::has(cb::Format::Files), "has: text, not files");
    let nul = cb::set_text("a\0b");
    c.check(matches!(nul, Err(ref e) if e.code() == -kw::EINVAL), &format!("a NUL is refused: {:?}", nul));
    c.check(cb::text().ok().flatten().as_deref() == Some(text), "a refused copy leaves the clipboard");
    let big = "x".repeat(cb::ITEM_MAX + 1);
    c.check(cb::set_text(&big).is_err(), "text over the limit is refused");
    let empty = cb::set_text("");
    println!("rustwindow clipboard: copying empty text: {:?}", empty.map_err(|e| e.to_string()));

    let a = Path::new("/tmp/rustwindow-a.txt");
    let b = Path::new("/tmp/rustwindow folder");
    c.check(cb::set_files(&[a, b], true).is_ok(), "copy two paths, cut");
    let files = cb::files();
    c.check(
        matches!(files, Ok(Some(ref f)) if f.cut && f.paths == [a.to_path_buf(), b.to_path_buf()]),
        &format!("the same files back, cut: {:?}", files),
    );
    c.check(
        cb::text().ok().flatten().as_deref() == Some("/tmp/rustwindow-a.txt\n/tmp/rustwindow folder"),
        "files are text too, one per line",
    );
    c.check(cb::set_files(&[a], false).is_ok(), "copy one path");
    c.check(matches!(cb::files(), Ok(Some(ref f)) if !f.cut && f.paths.len() == 1), "copied, not cut");
    c.check(cb::set_files(&[Path::new("tmp/relative")], false).is_err(), "a relative path is refused");
    c.check(cb::set_files(&[], false).is_err(), "no paths is refused");

    let bmp = tiny_bmp();
    c.check(cb::set_image(&bmp).is_ok(), "copy a picture");
    c.check(cb::image().ok().flatten().as_deref() == Some(&bmp[..]), "the same picture back");
    c.check(cb::has(cb::Format::Image) && !cb::has(cb::Format::Text), "has: the picture only");
    c.check(matches!(cb::text(), Ok(None)), "no text now");
    c.check(cb::set_image(b"not a picture").is_err(), "bytes that aren't a BMP are refused");

    let now = cb::sequence();
    c.check(!cb::clear(now.wrapping_sub(1)), "clear refuses an older clip");
    c.check(cb::has(cb::Format::Image), "and leaves it");
    c.check(cb::clear(now), "clear the current clip");
    c.check(!cb::has(cb::Format::Image) && matches!(cb::image(), Ok(None)), "the clipboard is empty");
    // From another thread at the same time (the clipboard takes no lock
    // of the crate's).
    let t = std::thread::spawn(|| (0..50).all(|i| cb::set_text(&format!("thread {i}")).is_ok()));
    let mine = (0..50).all(|_| cb::text().is_ok());
    c.check(matches!(t.join(), Ok(true)) && mine, "the clipboard from two threads at once");
    c.check(cb::clear(0), "clear always");
}

// -------------------------------------------------------------- choices --

fn choices(c: &mut Checks) {
    let ch = kw::choices();
    println!("rustwindow choices: {:?}", ch);
    c.check((100..=200).contains(&ch.scale) && ch.scale % 25 == 0, "scale in 100..200, steps of 25");
    c.check([100, 125, 150].contains(&ch.text_size), "text size 100, 125 or 150");
    c.check(ch.accent <= 7, "accent 0..7");
    c.check([1, 6, 7].contains(&ch.week_start), "week start Monday, Saturday or Sunday");
    c.check(ch.date_format <= 2, "date format 0..2");
    c.check(ch.scale == kw::scale_percent() && ch.dark == kw::dark(), "the same as scale_percent and dark");
}

// ---------------------------------------------------------- the limit --

fn window_limit(c: &mut Checks) {
    let mut open = Vec::new();
    for i in 0..kw::WINDOWS_PER_PROGRAM {
        match kw::open(&format!("rustwindow {}", i + 1), 64, 64, false) {
            Ok(w) => open.push(w),
            Err(e) => {
                c.check(false, &format!("window {} of {}: {}", i + 1, kw::WINDOWS_PER_PROGRAM, e));
                break;
            }
        }
    }
    c.check(open.len() == kw::WINDOWS_PER_PROGRAM as usize, "32 windows open");
    match kw::open("rustwindow one too many", 64, 64, false) {
        Ok(w) => {
            c.check(false, "a 33rd window was opened");
            kw::close(w);
        }
        Err(e) => {
            println!("rustwindow limit: the 33rd: {}", e);
            c.check(e.code() == -kw::EMFILE, "the 33rd is -EMFILE");
            c.check(e.to_string().contains("32"), "its message says the limit");
        }
    }
    for w in open {
        kw::close(w);
    }
    c.check(kw::open("rustwindow after", 64, 64, false).map(kw::close).is_ok(), "one more after closing");
}

// ------------------------------------------------------- drag and drop --

/// One round of drag and drop: the source starts a drag once the left
/// button is held in it and the pointer moved; the target answers copy.
/// What happened, for the checks.
#[derive(Default, Debug)]
struct Round {
    started: Option<u32>,
    enters: u32,
    overs_answered: u32,
    leaves: u32,
    dropped: Option<(u32, Vec<PathBuf>)>,
    done: Option<(u32, bool)>,
}

fn drag_round(source: kw::WindowId, target: kw::WindowId, paths: &[&Path]) -> Round {
    let mut r = Round::default();
    let mut press_at: Option<(i32, i32)> = None;
    let limit = Instant::now() + PATIENCE;
    while r.done.is_none() {
        let Some(e) = next_event(limit) else { break };
        match e {
            kw::Event::Pointer(w, p) if w == source && r.started.is_none() => {
                if p.buttons & kw::buttons::LEFT == 0 {
                    press_at = None;
                } else if press_at.is_none() {
                    press_at = Some((p.x, p.y));
                } else if let Some((x, y)) = press_at {
                    if (p.x - x).abs() + (p.y - y).abs() >= 4 {
                        match kw::drag_start(source, paths, kw::DRAG_COPY | kw::DRAG_MOVE) {
                            Ok(drag) => r.started = Some(drag),
                            Err(e) => {
                                println!("rustwindow dnd: drag_start: {}", e);
                                press_at = None;
                            }
                        }
                    }
                }
            }
            kw::Event::DragEnter { window, drag, actions, .. } if window == target => {
                r.enters += 1;
                if actions & kw::DRAG_COPY != 0 && kw::drag_answer(target, drag, kw::DRAG_COPY).is_ok() {
                    r.overs_answered += 1;
                }
            }
            kw::Event::DragOver { window, drag, .. } if window == target => {
                if kw::drag_answer(target, drag, kw::DRAG_COPY).is_ok() {
                    r.overs_answered += 1;
                }
            }
            kw::Event::DragLeave { window, .. } if window == target => r.leaves += 1,
            kw::Event::Drop { window, drag, action, count, .. } if window == target => {
                let got = kw::drag_paths(drag).map(|p| p.to_vec()).unwrap_or_default();
                if got.len() != count as usize {
                    println!("rustwindow dnd: the drop said {} paths, {} were kept", count, got.len());
                }
                r.dropped = Some((action, got));
            }
            kw::Event::DragDone { window, drag, action, dropped } if window == source => {
                if Some(drag) == r.started {
                    r.done = Some((action, dropped));
                }
            }
            _ => {}
        }
    }
    r
}

fn drag_and_drop(c: &mut Checks) {
    let target = kw::open("rustwindow target", kw::MAX_SIDE, kw::MAX_SIDE, false);
    let source = kw::open("rustwindow source", 200, 150, false);
    let (Ok(target), Ok(source)) = (target, source) else {
        c.check(false, "open the two windows for drag and drop");
        return;
    };
    let a = PathBuf::from(format!("{DIR}/a.txt"));
    let b = PathBuf::from(format!("{DIR}/b.txt"));
    let paths = [a.as_path(), b.as_path()];
    // What a careless caller may do: refused, nothing started.
    c.check(kw::drag_start(source, &[Path::new("relative")], kw::DRAG_COPY).is_err(), "a relative path");
    c.check(kw::drag_start(source, &paths, 0).is_err(), "no action");
    c.check(kw::drag_start(source, &paths, kw::DRAG_COPY).is_err(), "no button held");
    c.check(kw::drag_answer(target, 12345, 7).is_err(), "an answer that is no action");
    say(DND_READY);
    for round in 1..=2u32 {
        let r = drag_round(source, target, &paths);
        println!("rustwindow dnd: round {}: {:?}", round, r);
        c.check(r.started.is_some(), &format!("round {round}: the drag started"));
        c.check(r.enters == 1 && r.overs_answered >= 1, &format!("round {round}: entered once, answered"));
        if round == 1 {
            c.check(
                matches!(r.dropped, Some((kw::DRAG_COPY, ref p)) if p == &[a.clone(), b.clone()]),
                "round 1: both paths dropped, as a copy",
            );
            c.check(r.done == Some((kw::DRAG_COPY, true)), "round 1: the source hears dropped, copied");
        } else {
            c.check(r.dropped.is_none() && r.leaves == 1, "round 2: no drop, the target heard it leave");
            c.check(matches!(r.done, Some((_, false))), "round 2: the source hears cancelled");
        }
        say(&format!("{ROUND}{round}"));
    }
    kw::close(source);
    kw::close(target);
}

// --------------------------------------------------------- the chooser --

/// Ask, say so, and wait for the answer.
fn choose(window: kw::WindowId, step: u32, mode: kw::chooser::Mode, name: Option<&str>) -> Option<kw::chooser::Answer> {
    if let Err(e) = kw::chooser::ask(Some(window), step, mode, Some(Path::new(DIR)), name, Some("txt")) {
        println!("FAIL: step {}: ask: {}", step, e);
        return None;
    }
    say(&format!("{STEP}{step}"));
    wait_answer(step)
}

fn wait_answer(request: u32) -> Option<kw::chooser::Answer> {
    let limit = Instant::now() + PATIENCE;
    while let Some(e) = next_event(limit) {
        if matches!(e, kw::Event::Chosen { request: r } | kw::Event::Saved { request: r } if r == request) {
            return kw::chooser::take(request);
        }
    }
    println!("rustwindow chooser: no answer to request {}", request);
    None
}

fn chooser(c: &mut Checks) {
    let Ok(w) = kw::open("rustwindow chooser", 320, 200, false) else {
        c.check(false, "open the chooser's window");
        return;
    };
    use kw::chooser::{Answer, Mode};
    c.check(kw::chooser::ask(Some(w), 0, Mode::Open, None, None, None).is_err(), "request 0 is refused");

    // 1. Open: the first .txt, a File that reads and can't write.
    match choose(w, 1, Mode::Open, None) {
        Some(Answer::Chosen { mode: Mode::Open, path, mut file }) => {
            c.check(path == Path::new(DIR).join("a.txt"), &format!("Open chose {:?}", path));
            let mut text = String::new();
            c.check(file.read_to_string(&mut text).is_ok() && text == "alpha", "the file reads");
            c.check(file.write_all(b"x").is_err(), "the opened file can't be written");
        }
        other => c.check(false, &format!("step 1: {:?}", other)),
    }
    // 2. Save: written into the temporary file, closed, committed.
    let saved = Path::new(DIR).join("c.txt");
    match choose(w, 2, Mode::Save, Some("c.txt")) {
        Some(Answer::Chosen { mode: Mode::Save, path, mut file }) => {
            c.check(path == saved, &format!("Save chose {:?}", path));
            c.check(file.write_all(b"gamma").is_ok(), "write the saved file");
            c.check(!saved.exists(), "not there before the commit");
            drop(file);
            c.check(kw::chooser::finish_save(2, true).is_ok(), "commit");
            c.check(matches!(wait_answer(2), Some(Answer::Saved)), "the commit is answered");
            c.check(fs::read(&saved).ok().as_deref() == Some(&b"gamma"[..]), "the saved file is there");
        }
        other => c.check(false, &format!("step 2: {:?}", other)),
    }
    // 3. Cancel.
    match choose(w, 3, Mode::Open, None) {
        Some(Answer::Failed(e)) => c.check(e.code() == -kw::ECANCELED, &format!("cancelled: {}", e)),
        other => c.check(false, &format!("step 3: {:?}", other)),
    }
    c.check(kw::chooser::take(3).is_none(), "an answer is taken once");
    kw::close(w);
}

fn clean() {
    for name in ["a.txt", "b.txt", "c.txt"] {
        let _ = fs::remove_file(Path::new(DIR).join(name));
    }
    let _ = fs::remove_dir(DIR);
    for f in [DND_READY.to_string(), format!("{ROUND}1"), format!("{ROUND}2")] {
        let _ = fs::remove_file(f);
    }
    for step in 1..=3 {
        let _ = fs::remove_file(format!("{STEP}{step}"));
    }
}

fn main() -> ExitCode {
    let mut c = Checks { run: 0, failed: 0 };
    clean();
    let made = fs::create_dir_all(DIR)
        .and_then(|_| fs::write(format!("{DIR}/a.txt"), b"alpha"))
        .and_then(|_| fs::write(format!("{DIR}/b.txt"), b"beta"));
    c.check(made.is_ok(), "make the test's files");
    clipboard(&mut c);
    match kw::init() {
        Ok(()) => {
            c.check(!kw::standalone(), "a desktop is there");
            choices(&mut c);
            window_limit(&mut c);
            drag_and_drop(&mut c);
            chooser(&mut c);
        }
        Err(e) => c.check(false, &format!("reach the desktop: {}", e)),
    }
    // The test's files go, whatever happened (the kernel's runner fails a
    // test that leaves names in /tmp).
    let limit = Instant::now() + Duration::from_millis(500);
    while next_event(limit).is_some() {}
    clean();
    if c.failed == 0 {
        println!("rustwindow: PASS ({} checks)", c.run);
        ExitCode::SUCCESS
    } else {
        println!("rustwindow: FAIL ({} of {} checks failed)", c.failed, c.run);
        ExitCode::FAILURE
    }
}
