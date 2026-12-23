//! Glowmoth - a small game in Rust in a Kovalen window (docs/RUST.md
//! section 8; PLAN.md "Rust step 4"). Fly the moth through the lanterns
//! before they burn out, and keep away from the shades; every lantern
//! left to go out lets another shade in.
//!
//! It is an ordinary winit + softbuffer program - the same source would
//! run on Linux or Windows - built for Kovalen with tools/kovalen-cargo,
//! where winit and softbuffer carry Kovalen's back ends
//! (user/rust/patches/). The game itself (game.rs) draws into a picture
//! of its own size, scaled to fit the window.
//!
//!   glowmoth                          play
//!   glowmoth --selftest [--golden-out DIR]
//!       the kernel's test (src/proc/rust_window_test.c): first the game
//!       alone - its rules and three golden pictures (golden.h) - then a
//!       real window: hostile sizes (1x1, 100000x100000, back); another
//!       thread waking the idle loop (EventLoopProxy, request_redraw)
//!       while it waits with no time limit; a buffer too big for
//!       softbuffer, a picture for a closed window, damage out of range;
//!       then it says it is ready in /tmp/glowmoth.ready and the test
//!       plays: Enter, the right arrow, Space twice, the pointer, a click,
//!       a maximize (Super+Up, /tmp/glowmoth.resized answers), F2 (a known
//!       picture the test reads back from the screen; /tmp/glowmoth.pattern
//!       says it was shown) and Alt+F4 - all while a second thread calls
//!       the window library nonstop. On Alt+F4 it closes its window inside
//!       the loop, opens a new one, shows a frame in it and ends. Exit code
//!       0, or the bits of what was missing (below).

mod canvas;
mod font;
mod game;

use std::num::NonZeroU32;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Arc;
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use winit::application::ApplicationHandler;
use winit::dpi::PhysicalSize;
use winit::event::{ElementState, MouseButton, StartCause, WindowEvent};
use winit::event_loop::{ActiveEventLoop, ControlFlow, EventLoop, EventLoopProxy};
use winit::keyboard::{KeyCode, PhysicalKey};
use winit::window::{Window, WindowId};

use canvas::{rgb, Canvas};
use game::{Controls, Game, Phase};

const READY_FILE: &str = "/tmp/glowmoth.ready";
const RESIZED_FILE: &str = "/tmp/glowmoth.resized";
const PATTERN_FILE: &str = "/tmp/glowmoth.pattern";
/// The letterbox around the game's picture.
const BORDER: u32 = rgb(2, 3, 12);

// --selftest: the bits of the exit code for what went wrong or was missing.
const FAILED_START: i32 = 1 << 0; // no window, or softbuffer refused it
const MISSED_KEYS: i32 = 1 << 1; // Enter, the right arrow, Space
const MISSED_POINTER: i32 = 1 << 2; // a move and a left click
const MISSED_RESIZE: i32 = 1 << 3; // no bigger size after Super+Up
const MISSED_FRAMES: i32 = 1 << 4; // fewer than MIN_FRAMES pictures shown
const MISSED_CLOSE: i32 = 1 << 5; // the test never closed it (time)
// (Eight bits only: an exit code is a byte.)
const FAILED_CHECKS: i32 = 1 << 6; // a window check failed: hostile sizes and
                                   // calls, threads, the pattern, reopening
const FAILED_GAME: i32 = 1 << 7; // the rules or a golden picture
const MIN_FRAMES: u64 = 20;
const SELFTEST_TIME: Duration = Duration::from_secs(90);
/// How long a hostile size request may take to be answered.
const RESIZE_WAIT: Duration = Duration::from_secs(5);
/// The user events the wake test's thread sends, and the one that ends it.
const QUIET_EVENTS: u32 = 20;
const QUIET_DONE: u32 = 1000;
/// The gap between the thread's wakes: long enough for the loop to be
/// back in its wait each time.
const QUIET_GAP: Duration = Duration::from_millis(25);
/// How long the loop runs with no window before opening a new one.
const REOPEN_AFTER: Duration = Duration::from_millis(300);

/// The F2 picture: each pixel says where it is in the window (x and y,
/// low bytes in red and green, high nibbles in blue), so a picture copied
/// with a wrong offset or stride can't pass the test's read-back
/// (src/proc/rust_window_test.c decodes the same).
fn pattern(x: u32, y: u32) -> u32 {
    ((x & 0xFF) << 16) | ((y & 0xFF) << 8) | (((x >> 8) & 0xF) << 4) | ((y >> 8) & 0xF)
}

// ------------------------------------------------------- the game alone

/// The golden pictures (FNV-1a of the pixels, golden.h): the title, the
/// game after 400 scripted steps, the end. Change one only after looking
/// at the new picture (--golden-out).
const GOLDEN_TITLE: u64 = 0xb3684f8bea56551f;
const GOLDEN_PLAY: u64 = 0x5b90beeb89c8dbdd;
const GOLDEN_OVER: u64 = 0xfce75f16b64480cf;

fn check(failures: &mut u32, ok: bool, what: &str) {
    if !ok {
        println!("glowmoth --selftest: FAILED {what}");
        *failures += 1;
    }
}

/// The rules, and the golden pictures, with no window.
fn selftest_game() -> u32 {
    let mut failures = 0;
    let mut canvas = Canvas::new(game::WIDTH, game::HEIGHT);
    let idle = Controls::default();

    // The title, as the first frame shows it.
    let mut g = Game::new(42);
    g.draw(&mut canvas);
    check(&mut failures, golden("title", &canvas, GOLDEN_TITLE), "the title's picture");

    // Reaching a lantern scores and keeps one lit.
    g.start();
    check(&mut failures, g.phase == Phase::Playing, "Enter starts the game");
    let (x, y) = (g.x, g.y);
    g.place_lantern(x + 4.0, y);
    let before = g.score;
    g.step(&idle);
    check(&mut failures, g.score >= before + 10 && g.collected == 1, "a reached lantern scores");
    // Pausing stops the game.
    g.toggle_pause();
    let frozen = (g.x, g.y, g.score, g.lanterns.len());
    for _ in 0..120 {
        g.step(&Controls { right: true, ..idle });
    }
    check(&mut failures, frozen == (g.x, g.y, g.score, g.lanterns.len()), "a pause stops the game");
    g.toggle_pause();
    // Keys move the moth; the pointer pulls it.
    let x0 = g.x;
    for _ in 0..30 {
        g.step(&Controls { right: true, ..idle });
    }
    check(&mut failures, g.x > x0 + 20.0, "the right arrow moves the moth right");
    let y0 = g.y;
    for _ in 0..60 {
        g.step(&Controls { pointer: Some((g.x, 380.0)), ..idle });
    }
    check(&mut failures, g.y > y0 + 20.0, "the moth follows the pointer");
    // A shade costs a life (once: then the moth is safe for a while), and
    // the last life ends the game.
    g.safe = 0.0;
    g.shades.clear();
    let (x, y) = (g.x, g.y);
    g.place_shade(x, y);
    let lives = g.lives;
    g.step(&idle);
    check(&mut failures, g.lives == lives - 1 && g.safe > 0.0, "a shade costs a life");
    g.step(&idle);
    check(&mut failures, g.lives == lives - 1, "the moth is safe just after");
    while g.phase == Phase::Playing && g.time < 1000.0 {
        g.safe = 0.0;
        let (x, y) = (g.x, g.y);
        g.place_shade(x, y);
        g.step(&idle);
    }
    check(&mut failures, g.phase == Phase::Over && g.lives == 0, "the last life ends the game");
    check(&mut failures, g.best == g.score, "the best score is kept");

    // A scripted game: the same seed and steps give the same picture.
    let mut g = Game::new(7);
    g.start();
    for i in 0..400 {
        let c = match i / 100 {
            0 => Controls { right: true, down: true, ..idle },
            1 => Controls { pointer: Some((120.0, 90.0)), ..idle },
            2 => Controls { left: true, ..idle },
            _ => Controls { up: true, right: true, ..idle },
        };
        g.step(&c);
    }
    g.draw(&mut canvas);
    check(&mut failures, golden("play", &canvas, GOLDEN_PLAY), "the scripted game's picture");

    // The end.
    g.lives = 1;
    g.safe = 0.0;
    let (x, y) = (g.x, g.y);
    g.place_shade(x, y);
    g.step(&idle);
    for _ in 0..60 {
        g.step(&idle); // the sparks settle
    }
    g.draw(&mut canvas);
    check(&mut failures, g.phase == Phase::Over, "the scripted game ends");
    check(&mut failures, golden("over", &canvas, GOLDEN_OVER), "the end's picture");
    failures
}

/// Hash the picture as the window shows it: opaque (the game's pixels
/// leave the alpha byte 0; Kovalen's windows make every pixel opaque, and
/// gfx's BMP writer for --golden-out would weigh colours by it).
fn golden(name: &str, c: &Canvas, expected: u64) -> bool {
    let opaque: Vec<u32> = c.pixels.iter().map(|p| p | 0xFF00_0000).collect();
    kovalen_window::golden::check("glowmoth", name, &opaque, c.width as u32, c.height as u32, expected)
}

// ------------------------------------------------------- hostile calls

/// What a program may do wrong to its window, done on purpose: each must
/// be refused or survived, never crash. (Sizes go through winit, in the
/// event loop: see Stage.)
fn selftest_hostile_calls() -> u32 {
    use kovalen_window as kw;
    let mut failures = 0;
    // A picture for a window closed just before (closed mid-frame).
    match kw::open("closing", 200, 120, false) {
        Ok(w) => {
            let pixels = vec![0x00FF_8800u32; 200 * 120];
            check(&mut failures, kw::present(w, &pixels, 200, 120, None).is_ok(), "a picture for an open window");
            kw::close(w);
            let late = kw::present(w, &pixels, 200, 120, None);
            check(&mut failures, matches!(late, Err(e) if e.code() == -kw::ENOENT), "a picture for a closed window is refused");
            check(&mut failures, kw::size(w).is_err(), "a closed window has no size");
            check(&mut failures, kw::set_title(w, "gone").is_err(), "a closed window has no title");
            kw::close(w); // twice: nothing happens
        },
        Err(e) => {
            println!("glowmoth --selftest: FAILED a second window: {e}");
            failures += 1;
        },
    }
    // A picture shorter than its size says; sizes of nothing and too big.
    if let Ok(w) = kw::open("hostile", 160, 100, true) {
        let short = vec![0u32; 10];
        check(&mut failures, kw::present(w, &short, 160, 100, None).is_err(), "a short picture is refused");
        check(&mut failures, kw::present(w, &short, 0, 0, None).is_err(), "a picture of no size is refused");
        let huge = kw::present(w, &short, 100_000, 1, None);
        check(&mut failures, huge.is_err(), "a picture too wide is refused");
        // Damage far outside, negative, enormous: cut, never written outside.
        let pixels = vec![0x0022_4466u32; 160 * 100];
        let wild = [
            kw::Rect { x: i32::MAX - 3, y: 5, width: u32::MAX, height: 10 },
            kw::Rect { x: -1000, y: -1000, width: 1100, height: 1050 },
            kw::Rect { x: 10, y: 10, width: 0, height: 50 },
            kw::Rect { x: i32::MIN, y: i32::MIN, width: u32::MAX, height: u32::MAX },
        ];
        check(&mut failures, kw::present(w, &pixels, 160, 100, Some(&wild)).is_ok(), "wild damage is cut to the window");
        check(&mut failures, kw::set_title(w, "a\0title with a NUL").is_ok(), "a title with a NUL");
        let long: String = "moth ".repeat(80);
        check(&mut failures, kw::set_title(w, &long).is_ok(), "a title too long is cut");
        check(&mut failures, kw::set_size(w, 1_000_000, 10).is_err(), "a size too big is refused");
        check(&mut failures, kw::open("too big", 5000, 100, false).is_err(), "a window too big is refused");
        kw::close(w);
    } else {
        failures += 1;
    }
    failures
}

// --------------------------------------------------------- the window

/// The self-test's steps in the window (hostile sizes first).
#[derive(Clone, Copy, Debug, PartialEq)]
enum Stage {
    Tiny,
    Huge,
    Back,
    /// No redraws, ControlFlow::Wait: only another thread can wake the loop.
    Quiet,
    Play,
    /// The window was closed inside the loop; a new one opens soon.
    Reopen,
    /// The new window: its first frame ends the test.
    Reopened,
}

struct SelfTest {
    stage: Stage,
    asked_at: Instant,
    deadline: Instant,
    failures: u32,
    entered: bool,
    right_down: bool,
    right_up: bool,
    spaces: u32,
    moved: bool,
    clicked: bool,
    resized_bigger: bool,
    play_size: (u32, u32),
    closed: bool,
    // The wake test (Stage::Quiet).
    user_events: u32,
    done_seen: bool,
    wake_asked: Arc<AtomicBool>,
    quiet_redraw: bool,
    quiet_thread: Option<JoinHandle<()>>,
    // The thread calling the library nonstop during Stage::Play.
    hammer_stop: Arc<AtomicBool>,
    hammer_calls: Arc<AtomicU64>,
    hammer: Option<JoinHandle<()>>,
    pattern: bool,
    pattern_written: bool,
    reopen_at: Instant,
    reopened: bool,
}

struct App {
    selftest: Option<SelfTest>,
    proxy: Option<EventLoopProxy<u32>>,
    ever_opened: bool,
    window: Option<Arc<Window>>,
    surface: Option<softbuffer::Surface<Arc<Window>, Arc<Window>>>,
    context: Option<softbuffer::Context<Arc<Window>>>,
    game: Game,
    canvas: Canvas,
    controls: Controls,
    last: Instant,
    carry: f32,
    frames: u64,
    size: (u32, u32),
    failed: Option<String>,
}

impl App {
    fn new(selftest: bool, proxy: EventLoopProxy<u32>) -> App {
        let now = Instant::now();
        App {
            selftest: selftest.then(|| SelfTest {
                stage: Stage::Tiny,
                asked_at: now,
                deadline: now + SELFTEST_TIME,
                failures: 0,
                entered: false,
                right_down: false,
                right_up: false,
                spaces: 0,
                moved: false,
                clicked: false,
                resized_bigger: false,
                play_size: (0, 0),
                closed: false,
                user_events: 0,
                done_seen: false,
                wake_asked: Arc::new(AtomicBool::new(false)),
                quiet_redraw: false,
                quiet_thread: None,
                hammer_stop: Arc::new(AtomicBool::new(false)),
                hammer_calls: Arc::new(AtomicU64::new(0)),
                hammer: None,
                pattern: false,
                pattern_written: false,
                reopen_at: now,
                reopened: false,
            }),
            proxy: Some(proxy),
            ever_opened: false,
            window: None,
            surface: None,
            context: None,
            game: Game::new(now.elapsed().as_nanos() as u64 ^ 0x6D6F_7468),
            canvas: Canvas::new(game::WIDTH, game::HEIGHT),
            controls: Controls::default(),
            last: now,
            carry: 0.0,
            frames: 0,
            size: (0, 0),
            failed: None,
        }
    }

    fn open(&mut self, el: &ActiveEventLoop) -> Result<(), String> {
        let attrs = Window::default_attributes()
            .with_title("Glowmoth")
            .with_inner_size(PhysicalSize::new(game::WIDTH as u32, game::HEIGHT as u32))
            .with_resizable(true);
        let window = Arc::new(el.create_window(attrs).map_err(|e| format!("no window: {e}"))?);
        let context = softbuffer::Context::new(window.clone()).map_err(|e| format!("softbuffer: {e}"))?;
        let surface =
            softbuffer::Surface::new(&context, window.clone()).map_err(|e| format!("softbuffer: {e}"))?;
        self.window = Some(window);
        self.context = Some(context);
        self.surface = Some(surface);
        self.size = (0, 0);
        self.ever_opened = true;
        Ok(())
    }

    /// Close the window from inside the loop (surface, context, window).
    fn close_window(&mut self) {
        self.surface = None;
        self.context = None;
        self.window = None;
        self.size = (0, 0);
    }

    /// The game's picture, scaled into the window, shown.
    fn redraw(&mut self) -> Result<(), String> {
        let (Some(window), Some(surface)) = (&self.window, &mut self.surface) else { return Ok(()) };
        let size = window.inner_size();
        let (Some(w), Some(h)) = (NonZeroU32::new(size.width), NonZeroU32::new(size.height)) else {
            return Ok(()); // no size (minimized): nothing to draw
        };
        if (w.get(), h.get()) != self.size {
            surface.resize(w, h).map_err(|e| format!("resize to {w}x{h}: {e}"))?;
            self.size = (w.get(), h.get());
        }
        // The game by the time that passed (at most a quarter second: a
        // long stall must not fast-forward the night).
        let now = Instant::now();
        self.carry += now.duration_since(self.last).as_secs_f32().min(0.25);
        self.last = now;
        while self.carry >= game::STEP {
            self.game.step(&self.controls);
            self.carry -= game::STEP;
        }
        let show_pattern = self.selftest.as_ref().is_some_and(|t| t.pattern);
        let mut buffer = surface.buffer_mut().map_err(|e| format!("no buffer: {e}"))?;
        if show_pattern {
            let width = w.get() as usize;
            for (i, px) in buffer.iter_mut().enumerate() {
                *px = pattern((i % width) as u32, (i / width) as u32);
            }
        } else {
            self.game.draw(&mut self.canvas);
            self.canvas.scale_into(&mut buffer, w.get() as usize, h.get() as usize, BORDER);
        }
        buffer.present().map_err(|e| format!("present: {e}"))?;
        self.frames += 1;
        if let Some(t) = &mut self.selftest {
            if show_pattern && !t.pattern_written {
                t.pattern_written = true;
                if let Err(e) = std::fs::write(PATTERN_FILE, format!("{} {}\n", w, h)) {
                    println!("glowmoth --selftest: FAILED cannot write {PATTERN_FILE}: {e}");
                    t.failures += 1;
                }
            }
        }
        Ok(())
    }

    /// The window's position as the game's picture's (inverse of scale_into).
    fn to_game(&self, x: f64, y: f64) -> Option<(f32, f32)> {
        let (w, h) = (self.size.0 as f64, self.size.1 as f64);
        if w < 1.0 || h < 1.0 {
            return None;
        }
        let scale = (w / game::WIDTH as f64).min(h / game::HEIGHT as f64);
        let left = (w - game::WIDTH as f64 * scale) / 2.0;
        let top = (h - game::HEIGHT as f64 * scale) / 2.0;
        Some((((x - left) / scale) as f32, ((y - top) / scale) as f32))
    }

    fn key(&mut self, el: &ActiveEventLoop, code: KeyCode, down: bool, repeat: bool) {
        let held = |c: &mut Controls, f: fn(&mut Controls) -> &mut bool| *f(c) = down;
        match code {
            KeyCode::ArrowLeft | KeyCode::KeyA => held(&mut self.controls, |c| &mut c.left),
            KeyCode::ArrowRight | KeyCode::KeyD => held(&mut self.controls, |c| &mut c.right),
            KeyCode::ArrowUp | KeyCode::KeyW => held(&mut self.controls, |c| &mut c.up),
            KeyCode::ArrowDown | KeyCode::KeyS => held(&mut self.controls, |c| &mut c.down),
            KeyCode::Enter | KeyCode::NumpadEnter if down && !repeat => self.game.start(),
            KeyCode::Space | KeyCode::KeyP if down && !repeat => self.game.toggle_pause(),
            KeyCode::Escape if down && self.selftest.is_none() => el.exit(),
            _ => {},
        }
        if down && matches!(code, KeyCode::ArrowLeft | KeyCode::ArrowRight | KeyCode::ArrowUp
            | KeyCode::ArrowDown | KeyCode::KeyA | KeyCode::KeyD | KeyCode::KeyW | KeyCode::KeyS)
        {
            self.controls.pointer = None; // keys take over from the pointer
        }
        if let Some(t) = &mut self.selftest {
            match code {
                KeyCode::Enter if down => t.entered = true,
                KeyCode::ArrowRight if down => t.right_down = true,
                KeyCode::ArrowRight if !down => t.right_up = true,
                KeyCode::Space if down && !repeat => t.spaces += 1,
                KeyCode::F2 if down && t.stage == Stage::Play => t.pattern = true,
                _ => {},
            }
        }
    }

    /// The self-test's hostile sizes: ask, wait for the answer, check it.
    fn selftest_resized(&mut self, size: PhysicalSize<u32>) {
        let screen = self.window.as_ref().and_then(|w| w.current_monitor()).map(|m| m.size());
        let Some(t) = &mut self.selftest else { return };
        let mut failures = 0;
        let ok_side = |v: u32| (64..=4096).contains(&v);
        // Each stage waits for the answer it asked for (other sizes - the
        // first one, the desktop settling - pass by); no answer in
        // RESIZE_WAIT is a failure (new_events).
        let answered = match t.stage {
            Stage::Tiny if size.width <= 64 || size.height <= 64 => {
                // 1x1 asked: raised to Kovalen's least side, never below.
                check(&mut failures, ok_side(size.width) && ok_side(size.height),
                      "a 1x1 window is raised to the least size");
                true
            },
            Stage::Huge if size.width > game::WIDTH as u32 || size.height > game::HEIGHT as u32 => {
                // 100000 x 100000 asked: cut to the most, kept on the screen.
                let fits = screen.map_or(true, |s| size.width <= s.width && size.height <= s.height);
                check(&mut failures, ok_side(size.width) && ok_side(size.height) && fits,
                      "a huge window is cut to the screen");
                true
            },
            Stage::Back => size == PhysicalSize::new(game::WIDTH as u32, game::HEIGHT as u32),
            Stage::Play => {
                if size.width > t.play_size.0 && size.height > t.play_size.1 && t.play_size.0 > 0 {
                    t.resized_bigger = true;
                    let _ = std::fs::write(RESIZED_FILE, "resized\n");
                }
                false
            },
            _ => false,
        };
        t.failures += failures;
        if answered {
            self.next_stage();
        }
    }

    fn next_stage(&mut self) {
        let Some(window) = self.window.clone() else { return };
        let Some(t) = &mut self.selftest else { return };
        t.stage = match t.stage {
            Stage::Tiny => Stage::Huge,
            Stage::Huge => Stage::Back,
            Stage::Back => Stage::Quiet,
            Stage::Quiet | Stage::Play => Stage::Play,
            other => other,
        };
        t.asked_at = Instant::now();
        match t.stage {
            Stage::Huge => {
                let _ = window.request_inner_size(PhysicalSize::new(100_000u32, 100_000u32));
            },
            Stage::Back => {
                let _ = window.request_inner_size(PhysicalSize::new(game::WIDTH as u32, game::HEIGHT as u32));
            },
            Stage::Quiet => {
                // Another thread wakes the loop, which waits with no time
                // limit and no redraw of its own: QUIET_EVENTS user events
                // in order, a redraw request, then QUIET_DONE.
                let Some(proxy) = self.proxy.clone() else { return };
                let asked = t.wake_asked.clone();
                let window = window.clone();
                let spawned = std::thread::Builder::new()
                    .name("wake-test".into())
                    .stack_size(256 << 10)
                    .spawn(move || {
                        for i in 0..QUIET_EVENTS {
                            std::thread::sleep(QUIET_GAP);
                            if proxy.send_event(i).is_err() {
                                return;
                            }
                        }
                        std::thread::sleep(QUIET_GAP);
                        asked.store(true, Ordering::SeqCst);
                        window.request_redraw();
                        std::thread::sleep(QUIET_GAP);
                        let _ = proxy.send_event(QUIET_DONE);
                    });
                match spawned {
                    Ok(handle) => t.quiet_thread = Some(handle),
                    Err(e) => {
                        println!("glowmoth --selftest: FAILED no wake-test thread: {e}");
                        t.failures += 1;
                        self.next_stage();
                    },
                }
                return; // no redraw: the thread asks for it
            },
            Stage::Play => {
                t.play_size = (window.inner_size().width, window.inner_size().height);
                // softbuffer: a buffer bigger than Kovalen's windows can be.
                if let Some(surface) = &mut self.surface {
                    let big = NonZeroU32::new(5000).expect("not zero");
                    let refused = matches!(surface.resize(big, big),
                                           Err(softbuffer::SoftBufferError::SizeOutOfRange { .. }));
                    if !refused {
                        println!("glowmoth --selftest: FAILED a 5000x5000 buffer was not refused");
                        t.failures += 1;
                    }
                    self.size = (0, 0); // set the real size again at the next frame
                }
                t.failures += selftest_hostile_calls();
                // A thread calling the window library nonstop while the
                // test plays: input must still arrive (the lock's fairness).
                let stop = t.hammer_stop.clone();
                let calls = t.hammer_calls.clone();
                let spawned = std::thread::Builder::new()
                    .name("nonstop".into())
                    .stack_size(256 << 10)
                    .spawn(move || {
                        while !stop.load(Ordering::Relaxed) {
                            let _ = kovalen_window::screen();
                            calls.fetch_add(1, Ordering::Relaxed);
                        }
                    });
                match spawned {
                    Ok(handle) => t.hammer = Some(handle),
                    Err(e) => {
                        println!("glowmoth --selftest: FAILED no nonstop thread: {e}");
                        t.failures += 1;
                    },
                }
                if let Err(e) = std::fs::write(READY_FILE, "ready\n") {
                    println!("glowmoth --selftest: FAILED cannot write {READY_FILE}: {e}");
                    t.failures += 1;
                }
            },
            _ => {},
        }
        window.request_redraw();
    }

    /// The wake test is over when every event came and the redraw asked
    /// for by the other thread was delivered.
    fn quiet_progress(&mut self) {
        let Some(t) = &mut self.selftest else { return };
        if t.stage != Stage::Quiet || !(t.done_seen && t.quiet_redraw) {
            return;
        }
        if t.user_events != QUIET_EVENTS {
            println!("glowmoth --selftest: FAILED the wake test: {} of {QUIET_EVENTS} user events",
                     t.user_events);
            t.failures += 1;
        }
        if let Some(handle) = t.quiet_thread.take() {
            let _ = handle.join();
        }
        self.next_stage();
    }

    /// Stop the nonstop thread; it must have run.
    fn stop_hammer(&mut self) {
        let Some(t) = &mut self.selftest else { return };
        t.hammer_stop.store(true, Ordering::Relaxed);
        if let Some(handle) = t.hammer.take() {
            let _ = handle.join();
            if t.hammer_calls.load(Ordering::Relaxed) == 0 {
                println!("glowmoth --selftest: FAILED the nonstop thread never got the library");
                t.failures += 1;
            }
        }
    }

    fn finish(&mut self) -> i32 {
        self.stop_hammer();
        let Some(t) = &mut self.selftest else {
            return if self.failed.is_some() { 1 } else { 0 };
        };
        if !t.pattern_written {
            println!("glowmoth --selftest: FAILED the F2 picture was never shown");
            t.failures += 1;
        }
        if !t.reopened {
            println!("glowmoth --selftest: FAILED no new window after closing the last one in the loop");
            t.failures += 1;
        }
        let mut code = 0;
        if !self.ever_opened || self.failed.is_some() {
            code |= FAILED_START;
        }
        if !(t.entered && t.right_down && t.right_up && t.spaces >= 2) {
            code |= MISSED_KEYS;
        }
        if !(t.moved && t.clicked) {
            code |= MISSED_POINTER;
        }
        if !t.resized_bigger {
            code |= MISSED_RESIZE;
        }
        if self.frames < MIN_FRAMES {
            code |= MISSED_FRAMES;
        }
        if !t.closed {
            code |= MISSED_CLOSE;
        }
        if t.failures > 0 {
            code |= FAILED_CHECKS;
        }
        println!(
            "glowmoth --selftest: window: stage {:?}, {} frames, keys enter {} right {}/{} spaces {}, \
             pointer moved {} clicked {}, bigger {}, closed {}, wake test {} events, {} library calls \
             from another thread, pattern {}, reopened {}, {} check failures: {} ({code})",
            t.stage, self.frames, t.entered, t.right_down, t.right_up, t.spaces, t.moved, t.clicked,
            t.resized_bigger, t.closed, t.user_events, t.hammer_calls.load(Ordering::Relaxed),
            t.pattern_written, t.reopened, t.failures,
            if code == 0 { "all checks passed" } else { "FAILED" }
        );
        if let Some(why) = &self.failed {
            println!("glowmoth --selftest: {why}");
        }
        code
    }
}

impl ApplicationHandler<u32> for App {
    fn new_events(&mut self, el: &ActiveEventLoop, cause: StartCause) {
        let Some(t) = &self.selftest else { return };
        let now = Instant::now();
        if now >= t.deadline {
            el.exit();
            return;
        }
        // No window for a while: open a new one (the last one was closed
        // inside the loop; the loop must not take that as the end).
        if t.stage == Stage::Reopen && now >= t.reopen_at {
            if let Err(why) = self.open(el) {
                println!("glowmoth --selftest: FAILED a new window after the last one closed: {why}");
                if let Some(t) = &mut self.selftest {
                    t.failures += 1;
                }
                el.exit();
            } else if let Some(t) = &mut self.selftest {
                t.stage = Stage::Reopened;
            }
            return;
        }
        // A hostile size whose answer never came: the check fails, go on.
        if matches!(cause, StartCause::ResumeTimeReached { .. })
            && matches!(t.stage, Stage::Tiny | Stage::Huge | Stage::Back)
            && now.duration_since(t.asked_at) >= RESIZE_WAIT
        {
            println!("glowmoth --selftest: FAILED no answer to the size asked in stage {:?}", t.stage);
            if let Some(t) = &mut self.selftest {
                t.failures += 1;
            }
            self.next_stage();
        }
    }

    fn resumed(&mut self, el: &ActiveEventLoop) {
        if self.window.is_some() {
            return;
        }
        if let Err(why) = self.open(el) {
            eprintln!("glowmoth: {why}");
            self.failed = Some(why);
            el.exit();
            return;
        }
        if let (Some(window), Some(t)) = (&self.window, &mut self.selftest) {
            t.asked_at = Instant::now();
            let _ = window.request_inner_size(PhysicalSize::new(1u32, 1u32));
        }
    }

    fn window_event(&mut self, el: &ActiveEventLoop, _id: WindowId, event: WindowEvent) {
        match event {
            WindowEvent::CloseRequested => {
                let play = self.selftest.as_ref().is_some_and(|t| t.stage == Stage::Play);
                if !play {
                    el.exit();
                    return;
                }
                // The self-test: close the last window inside the loop,
                // run without one a while, then open another (new_events).
                self.stop_hammer();
                self.close_window();
                if let Some(t) = &mut self.selftest {
                    t.closed = true;
                    t.stage = Stage::Reopen;
                    t.reopen_at = Instant::now() + REOPEN_AFTER;
                }
            },
            WindowEvent::Resized(size) => {
                if let Some(w) = &self.window {
                    w.request_redraw();
                }
                if self.selftest.is_some() {
                    self.selftest_resized(size);
                }
            },
            WindowEvent::RedrawRequested => {
                if let Err(why) = self.redraw() {
                    eprintln!("glowmoth: {why}");
                    self.failed = Some(why);
                    el.exit();
                    return;
                }
                let stage = self.selftest.as_ref().map(|t| t.stage);
                match stage {
                    Some(Stage::Quiet) => {
                        // No frame of our own: only the other thread's.
                        if let Some(t) = &mut self.selftest {
                            if t.wake_asked.load(Ordering::SeqCst) {
                                t.quiet_redraw = true;
                            }
                        }
                        self.quiet_progress();
                        return;
                    },
                    Some(Stage::Reopened) => {
                        // A frame in the new window: done.
                        if let Some(t) = &mut self.selftest {
                            t.reopened = true;
                        }
                        self.close_window();
                        el.exit();
                        return;
                    },
                    _ => {},
                }
                // The night moves on: the next frame (the desktop paces them).
                if let Some(w) = &self.window {
                    w.request_redraw();
                }
            },
            WindowEvent::KeyboardInput { event, .. } => {
                if let PhysicalKey::Code(code) = event.physical_key {
                    self.key(el, code, event.state == ElementState::Pressed, event.repeat);
                }
            },
            WindowEvent::CursorMoved { position, .. } => {
                self.controls.pointer = self.to_game(position.x, position.y);
                if let Some(t) = &mut self.selftest {
                    t.moved |= t.stage == Stage::Play;
                }
            },
            WindowEvent::MouseInput { state: ElementState::Pressed, button: MouseButton::Left, .. } => {
                if matches!(self.game.phase, Phase::Title | Phase::Over) {
                    self.game.start();
                }
                if let Some(t) = &mut self.selftest {
                    t.clicked |= t.stage == Stage::Play;
                }
            },
            WindowEvent::Focused(false) => self.controls = Controls::default(),
            _ => {},
        }
    }

    fn user_event(&mut self, _el: &ActiveEventLoop, event: u32) {
        let Some(t) = &mut self.selftest else { return };
        if t.stage != Stage::Quiet {
            return;
        }
        if event == QUIET_DONE {
            t.done_seen = true;
        } else if event == t.user_events {
            t.user_events += 1;
        } else {
            println!("glowmoth --selftest: FAILED user event {event} came when {} was due", t.user_events);
            t.failures += 1;
        }
        self.quiet_progress();
    }

    fn about_to_wait(&mut self, el: &ActiveEventLoop) {
        // The self-test's clock: wake up for its deadlines - except in the
        // wake test, where only the other thread may wake the loop.
        let next = self.selftest.as_ref().and_then(|t| match t.stage {
            Stage::Quiet => None,
            Stage::Play | Stage::Reopened => Some(t.deadline),
            Stage::Reopen => Some(t.reopen_at.min(t.deadline)),
            Stage::Tiny | Stage::Huge | Stage::Back => Some((t.asked_at + RESIZE_WAIT).min(t.deadline)),
        });
        el.set_control_flow(match next {
            Some(at) => ControlFlow::WaitUntil(at),
            None => ControlFlow::Wait,
        });
    }
}

fn main() {
    let mut selftest = false;
    let mut args = std::env::args().skip(1);
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--selftest" => selftest = true,
            "--golden-out" => match args.next() {
                Some(folder) => kovalen_window::golden::set_output(&folder),
                None => {
                    eprintln!("glowmoth: --golden-out needs a folder");
                    std::process::exit(2);
                },
            },
            _ => {
                eprintln!("usage: glowmoth [--selftest [--golden-out FOLDER]]");
                std::process::exit(2);
            },
        }
    }
    let mut code = 0;
    if selftest {
        let _ = std::fs::remove_file(READY_FILE);
        let _ = std::fs::remove_file(RESIZED_FILE);
        let failures = selftest_game();
        println!("glowmoth --selftest: the game alone: {failures} failures");
        if failures > 0 {
            code |= FAILED_GAME;
        }
    }
    let event_loop = match EventLoop::<u32>::with_user_event().build() {
        Ok(el) => el,
        Err(e) => {
            eprintln!("glowmoth: no event loop: {e}");
            std::process::exit(code | FAILED_START);
        },
    };
    let mut app = App::new(selftest, event_loop.create_proxy());
    if let Err(e) = event_loop.run_app(&mut app) {
        eprintln!("glowmoth: the event loop ended: {e}");
        if app.failed.is_none() {
            app.failed = Some(format!("the event loop ended: {e}"));
        }
    }
    code |= app.finish();
    // The window (and its surface) are closed before the exit.
    drop(app);
    std::process::exit(code);
}
