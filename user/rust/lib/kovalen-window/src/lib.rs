//! kovalen-window - Kovalen's windows for Rust (docs/RUST.md section 8).
//!
//! A safe interface to the window client of Kovalen's C library, through
//! its flat interface (`user/wm/wm_flat.h`): open a window, give it
//! pictures, take its events. The Kovalen back ends of winit and softbuffer
//! (`user/rust/patches/`) are made of it; a program may also use it alone.
//!
//! # Threads
//!
//! The C library is single-threaded (wm.h: "not thread-safe"). Every call
//! here takes one lock, so any thread may call any function. One thread at
//! a time waits for events ([`wait`]; winit's event loop); it holds the
//! lock while it waits, so a call from another thread would be stuck
//! behind it. The waiter therefore also watches a wake-up pipe: a thread
//! that wants the lock says so (`WANT`) and, if the waiter is inside the
//! C library's wait (`WAITING`), writes a byte to the pipe. The waiter
//! comes back with [`Wait::Woken`], lets go of the lock and gives the
//! processor away before waiting again. Both sides use sequentially
//! consistent atomics in the order "announce mine, then read the other's",
//! so at least one of them always sees the other: no call is ever left
//! waiting for an event that may never come. [`wake`] uses the same
//! handshake for a thread that only wants the waiter to look at its own
//! queues again (winit's user events and redraw requests).
//!
//! Starvation is bounded both ways: a waiter told to let go first looks
//! for an event without waiting, so events still arrive while another
//! thread calls the library nonstop; and such a thread yields to a waiter
//! that is about to take the lock (`WAITER_PENDING`; std's Mutex is not
//! fair) a bounded number of times before taking it anyway.
//!
//! Without a desktop (the program has the whole screen) the C library
//! does not watch the pipe, so the wait is cut into slices of
//! [`STANDALONE_SLICE`] and other threads get the lock between them.
//!
//! # Pictures
//!
//! The window's own memory is never handed out: the C library replaces it
//! when the window is resized (inside the wait), so a slice of it could
//! dangle. [`present`] copies the program's picture in - only the parts
//! that changed, when the program says which.

use std::ffi::{c_char, c_int, CStr, CString};
use std::fmt;
use std::num::NonZeroU32;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicUsize, Ordering::SeqCst};
use std::sync::{Mutex, MutexGuard};
use std::time::Duration;

mod keys;
pub use keys::Key;

/// The flat interface's version this crate is written for (wm_flat.h).
const ABI_VERSION: u32 = 2;

/// Without a desktop, the longest single wait (other threads get the lock
/// between slices).
pub const STANDALONE_SLICE: Duration = Duration::from_millis(10);

/// The smallest and the biggest side of a window's contents
/// (WM_WINDOW_MIN_SIDE, WM_WINDOW_MAX_SIDE in wm/protocol.h). Smaller
/// sizes are raised to the least; bigger ones are refused.
pub const MIN_SIDE: u32 = 64;
pub const MAX_SIDE: u32 = 4096;

// ---------------------------------------------------------------- the C side

mod ffi {
    use std::ffi::{c_char, c_int};

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct KvwEvent {
        pub kind: u32,
        pub window: u32,
        pub time_ms: u64,
        pub key: u32,
        pub action: u32,
        pub codepoint: u32,
        pub accent: u32,
        pub modifiers: u32,
        pub buttons: u32,
        pub changed: u32,
        pub x: i32,
        pub y: i32,
        pub dx: i32,
        pub dy: i32,
        pub wheel: i32,
        pub hwheel: i32,
        pub width: i32,
        pub height: i32,
        pub on: u32,
        pub reserved: u32,
        pub frame_next_ns: u64,
        pub frame_period_ns: u64,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct KvwRect {
        pub x: i32,
        pub y: i32,
        pub width: i32,
        pub height: i32,
    }

    extern "C" {
        pub fn kvw_abi(event_size: *mut u32) -> u32;
        pub fn kvw_key_count() -> u32;
        pub fn kvw_error_name(code: c_int) -> *const c_char;
        pub fn kvw_connect() -> c_int;
        pub fn kvw_standalone() -> c_int;
        pub fn kvw_open(
            title: *const c_char,
            width: i32,
            height: i32,
            flags: u32,
            window: *mut u32,
        ) -> c_int;
        pub fn kvw_close(window: u32);
        pub fn kvw_size(window: u32, width: *mut i32, height: *mut i32) -> c_int;
        pub fn kvw_present(
            window: u32,
            pixels: *const u32,
            width: i32,
            height: i32,
            stride: i32,
            rects: *const KvwRect,
            count: usize,
        ) -> c_int;
        pub fn kvw_set_title(window: u32, title: *const c_char) -> c_int;
        pub fn kvw_set_size(window: u32, width: i32, height: i32) -> c_int;
        pub fn kvw_set_fullscreen(window: u32, on: c_int) -> c_int;
        pub fn kvw_set_cursor(window: u32, cursor: u32) -> c_int;
        pub fn kvw_request_frame(window: u32) -> c_int;
        pub fn kvw_screen(width: *mut i32, height: *mut i32, work_height: *mut i32) -> c_int;
        pub fn kvw_scale() -> u32;
        pub fn kvw_dark() -> c_int;
        pub fn kvw_frame_period_ns() -> u64;
        pub fn kvw_wait(out: *mut KvwEvent, timeout_ms: u64, wake: c_int) -> c_int;
        pub fn kvw_wake_open(read_end: *mut c_int, write_end: *mut c_int) -> c_int;
        pub fn kvw_wake(write_end: c_int) -> c_int;
        pub fn kvw_wake_drain(read_end: c_int);
        pub fn kvw_golden_hash(pixels: *const u32, width: i32, height: i32, stride: i32) -> u64;
        pub fn kvw_golden_check(
            app: *const c_char,
            name: *const c_char,
            pixels: *const u32,
            width: i32,
            height: i32,
            stride: i32,
            expected: u64,
        ) -> c_int;
        pub fn kvw_golden_set_output(folder: *const c_char);
    }

    pub const KVW_RESIZABLE: u32 = 1;
    pub const TIMEOUT_FOREVER: u64 = u64::MAX;
}

// ------------------------------------------------------------------ errors

/// A Kovalen error: what failed and the (negative) error number the C
/// library gave.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Error {
    what: &'static str,
    code: i32,
}

/// Kovalen's error numbers that callers tell apart (abi/errno.h).
pub const ENOENT: i32 = 2;
pub const EINVAL: i32 = 22;
pub const EPIPE: i32 = 32;

impl Error {
    fn new(what: &'static str, code: i32) -> Self {
        Error { what, code: if code > 0 { -code } else { code } }
    }
    /// The error number, negative (-ENOENT ...).
    pub fn code(&self) -> i32 {
        self.code
    }
    /// What was being done.
    pub fn what(&self) -> &'static str {
        self.what
    }
    /// The error of a desktop that went away (the event `Event::Gone`).
    pub fn gone() -> Self {
        Error::new("the desktop is gone", -EPIPE)
    }
    /// The desktop is gone (or never was): nothing more will work.
    pub fn is_gone(&self) -> bool {
        self.code == -EPIPE
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        // SAFETY: kvw_error_name returns a static, NUL-terminated string for
        // any number (an unknown one gets a generic name, never NULL).
        let name = unsafe { CStr::from_ptr(ffi::kvw_error_name(self.code)) };
        write!(f, "{}: {} ({})", self.what, name.to_string_lossy(), self.code)
    }
}

impl std::error::Error for Error {}

pub type Result<T> = std::result::Result<T, Error>;

fn check(what: &'static str, r: c_int) -> Result<()> {
    if r < 0 {
        Err(Error::new(what, r))
    } else {
        Ok(())
    }
}

// ------------------------------------------------------- the lock and wakes

struct Lib {
    ready: bool,
    wake_read: c_int,
}

static LIB: Mutex<Lib> = Mutex::new(Lib { ready: false, wake_read: -1 });
/// Threads waiting for the lock (they want the waiter to let go).
static WANT: AtomicUsize = AtomicUsize::new(0);
/// The waiter is inside kvw_wait (with the lock).
static WAITING: AtomicBool = AtomicBool::new(false);
/// A thread asked the waiter to come back (see `wake`).
static KICK: AtomicBool = AtomicBool::new(false);
/// The pipe's write end (-1 until `init`).
static WAKE_WRITE: AtomicI32 = AtomicI32::new(-1);
/// The waiter wants the lock back (it is in `wait`, before the lock).
/// std's Mutex is not fair: a thread calling the library nonstop could take
/// the lock again every time, before the waiter runs. Such a thread lets
/// the waiter go first, for a bounded number of yields (`with`).
static WAITER_PENDING: AtomicBool = AtomicBool::new(false);
/// How many times `with` yields to a pending waiter before it takes the
/// lock anyway (the waiter may be slow to run: never wait on it forever).
const YIELDS_TO_WAITER: u32 = 64;

/// If the waiter is inside the C library's wait, end it: one byte down
/// the pipe. Needs no lock (a pipe write touches nothing of the library).
fn nudge() {
    if WAITING.load(SeqCst) {
        let fd = WAKE_WRITE.load(SeqCst);
        if fd >= 0 {
            // SAFETY: a plain write of one byte to our own pipe's handle.
            // Its only failure is a full pipe, which is a wake pending.
            unsafe { ffi::kvw_wake(fd) };
        }
    }
}

/// Run `f` with the C library to ourselves.
fn with<R>(f: impl FnOnce(&mut Lib) -> R) -> R {
    WANT.fetch_add(1, SeqCst);
    nudge();
    // The waiter first, if it is about to take the lock (fairness, above).
    for _ in 0..YIELDS_TO_WAITER {
        if !WAITER_PENDING.load(SeqCst) {
            break;
        }
        std::thread::yield_now();
    }
    // A panic aborts (panic=abort), so the lock is never poisoned by one of
    // ours; take it back anyway rather than panic again.
    let mut lib: MutexGuard<'_, Lib> = LIB.lock().unwrap_or_else(|e| e.into_inner());
    WANT.fetch_sub(1, SeqCst);
    f(&mut lib)
}

/// Check the flat interface once and make the wake pipe. Called by every
/// function that needs it; cheap after the first time.
fn ready(lib: &mut Lib) -> Result<()> {
    if lib.ready {
        return Ok(());
    }
    let mut size = 0u32;
    // SAFETY: kvw_abi writes one u32.
    let version = unsafe { ffi::kvw_abi(&mut size) };
    if version != ABI_VERSION || size as usize != std::mem::size_of::<ffi::KvwEvent>() {
        return Err(Error::new("the window library is another version than this program's", -EINVAL));
    }
    // SAFETY: no arguments.
    if unsafe { ffi::kvw_key_count() } as usize != keys::COUNT {
        return Err(Error::new("the window library's key codes are not this program's", -EINVAL));
    }
    let (mut r, mut w) = (-1, -1);
    // SAFETY: kvw_wake_open writes two ints.
    check("cannot make the wake pipe", unsafe { ffi::kvw_wake_open(&mut r, &mut w) })?;
    lib.wake_read = r;
    WAKE_WRITE.store(w, SeqCst);
    lib.ready = true;
    Ok(())
}

/// Get ready: check that the C library is the one this crate speaks to,
/// and connect to the desktop (or take the screen). winit's event loop
/// calls it first; everything else calls it too when needed.
pub fn init() -> Result<()> {
    with(|lib| {
        ready(lib)?;
        // SAFETY: no arguments.
        check("cannot reach the desktop", unsafe { ffi::kvw_connect() })
    })
}

/// Ask the thread waiting in [`wait`] to come back with [`Wait::Woken`]
/// (soon, if it isn't waiting yet). For a thread that put work in a queue
/// the waiter's thread looks at.
pub fn wake() {
    KICK.store(true, SeqCst);
    nudge();
}

// --------------------------------------------------------------- windows

/// A window, by its number (never reused while the program runs). The
/// number of a closed window is refused (`-ENOENT`) by every function.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct WindowId(NonZeroU32);

impl WindowId {
    pub fn get(self) -> u32 {
        self.0.get()
    }
    pub fn from_raw(raw: u32) -> Option<WindowId> {
        NonZeroU32::new(raw).map(WindowId)
    }
}

fn c_text(text: &str) -> CString {
    // A NUL inside would end the title early: it can't be shown anyway.
    CString::new(text.replace('\0', " ")).expect("NULs were replaced")
}

fn side(value: u32, what: &'static str) -> Result<i32> {
    if value > MAX_SIDE {
        return Err(Error::new(what, -EINVAL));
    }
    Ok(value.max(MIN_SIDE) as i32)
}

/// Open a window of `width` x `height` pixels of contents (each raised to
/// at least [`MIN_SIDE`]; above [`MAX_SIDE`] is refused). Without a desktop
/// the window is the whole screen whatever size was asked, and there can
/// be only one.
pub fn open(title: &str, width: u32, height: u32, resizable: bool) -> Result<WindowId> {
    let w = side(width, "a window's width is too big")?;
    let h = side(height, "a window's height is too big")?;
    let title = c_text(title);
    with(|lib| {
        ready(lib)?;
        let mut number = 0u32;
        let flags = if resizable { ffi::KVW_RESIZABLE } else { 0 };
        // SAFETY: the title is NUL-terminated; kvw_open writes one u32.
        check("cannot open a window", unsafe {
            ffi::kvw_open(title.as_ptr(), w, h, flags, &mut number)
        })?;
        WindowId::from_raw(number).ok_or(Error::new("the window library gave no number", -EINVAL))
    })
}

/// Close a window. Its events still queued are forgotten. Closing one
/// that is closed already does nothing.
pub fn close(window: WindowId) {
    // SAFETY: any number is accepted; an unknown one is ignored.
    with(|_| unsafe { ffi::kvw_close(window.get()) })
}

/// The size of the window's contents now.
pub fn size(window: WindowId) -> Result<(u32, u32)> {
    with(|_| {
        let (mut w, mut h) = (0i32, 0i32);
        // SAFETY: two i32 written; an unknown number is -ENOENT.
        check("no such window", unsafe { ffi::kvw_size(window.get(), &mut w, &mut h) })?;
        Ok((w.max(0) as u32, h.max(0) as u32))
    })
}

/// A rectangle of a picture, in pixels.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Rect {
    pub x: i32,
    pub y: i32,
    pub width: u32,
    pub height: u32,
}

/// Show a picture in the window: `pixels` holds `width` x `height` pixels,
/// 0x00RRGGBB, row after row. It is copied in from the window's top left
/// corner, cut to the window's size (the rest of the window stays as it
/// was). `changed`: the parts that differ from the last picture shown
/// (only those are copied and sent), or `None` for all of it.
pub fn present(
    window: WindowId,
    pixels: &[u32],
    width: u32,
    height: u32,
    changed: Option<&[Rect]>,
) -> Result<()> {
    if width == 0 || height == 0 || width > MAX_SIDE || height > MAX_SIDE {
        return Err(Error::new("a picture of no size, or too big", -EINVAL));
    }
    let needed = width as usize * height as usize;
    if pixels.len() < needed {
        return Err(Error::new("the picture is smaller than its size says", -EINVAL));
    }
    // Rectangles as the C side wants them; the C side cuts them to the
    // picture and the window, so any values are safe.
    let rects: Vec<ffi::KvwRect> = changed
        .unwrap_or(&[])
        .iter()
        .map(|r| ffi::KvwRect {
            x: r.x,
            y: r.y,
            width: r.width.min(MAX_SIDE) as i32,
            height: r.height.min(MAX_SIDE) as i32,
        })
        .collect();
    if changed.is_some() && rects.is_empty() {
        return Ok(()); // nothing changed
    }
    with(|_| {
        // SAFETY: `pixels` holds at least width * height values (checked
        // above), read only; `rects` is a live slice of `rects.len()`.
        check("cannot show the picture", unsafe {
            ffi::kvw_present(
                window.get(),
                pixels.as_ptr(),
                width as i32,
                height as i32,
                width as i32,
                if rects.is_empty() { std::ptr::null() } else { rects.as_ptr() },
                rects.len(),
            )
        })
    })
}

/// The title bar's text (cut to what the desktop keeps: 63 bytes).
pub fn set_title(window: WindowId, title: &str) -> Result<()> {
    let title = c_text(title);
    // SAFETY: NUL-terminated; an unknown number is -ENOENT.
    with(|_| check("cannot set the title", unsafe { ffi::kvw_set_title(window.get(), title.as_ptr()) }))
}

/// Ask for a new size of the contents; a resize event answers if it
/// changed (the desktop keeps the window on the screen).
pub fn set_size(window: WindowId, width: u32, height: u32) -> Result<()> {
    let w = side(width, "a window's width is too big")?;
    let h = side(height, "a window's height is too big")?;
    // SAFETY: plain values; an unknown number is -ENOENT.
    with(|_| check("cannot resize the window", unsafe { ffi::kvw_set_size(window.get(), w, h) }))
}

/// Full screen, or back (a resizable window only; a resize event answers).
pub fn set_fullscreen(window: WindowId, on: bool) -> Result<()> {
    // SAFETY: plain values.
    with(|_| {
        check("cannot change full screen", unsafe {
            ffi::kvw_set_fullscreen(window.get(), on as c_int)
        })
    })
}

/// The pointer's shape over the window (wm/cursor.h).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub enum Cursor {
    Arrow = 0,
    ResizeLeftRight = 1,
    ResizeUpDown = 2,
    ResizeNwSe = 3,
    ResizeNeSw = 4,
    Text = 5,
    None = 6,
}

pub fn set_cursor(window: WindowId, cursor: Cursor) -> Result<()> {
    // SAFETY: plain values; the C side checks the shape's number.
    with(|_| check("cannot set the pointer", unsafe { ffi::kvw_set_cursor(window.get(), cursor as u32) }))
}

/// One [`Event::Frame`] after the next frame the window is seen in.
pub fn request_frame(window: WindowId) -> Result<()> {
    // SAFETY: plain value.
    with(|_| check("cannot ask for a frame", unsafe { ffi::kvw_request_frame(window.get()) }))
}

/// The screen's size and the height above the taskbar, once connected.
pub fn screen() -> Option<(u32, u32, u32)> {
    with(|_| {
        let (mut w, mut h, mut work) = (0i32, 0i32, 0i32);
        // SAFETY: three i32 written.
        let r = unsafe { ffi::kvw_screen(&mut w, &mut h, &mut work) };
        (r == 0 && w > 0 && h > 0).then(|| (w as u32, h as u32, work.max(0) as u32))
    })
}

/// The person's scale in per cent (100..200; 100 without a desktop).
pub fn scale_percent() -> u32 {
    // SAFETY: no arguments.
    with(|_| unsafe { ffi::kvw_scale() }).clamp(100, 200)
}

/// The person chose the dark look (Kovalen's default) rather than the light one.
pub fn dark() -> bool {
    // SAFETY: no arguments.
    with(|_| unsafe { ffi::kvw_dark() } != 0)
}

/// One refresh of the screen.
pub fn frame_period() -> Duration {
    // SAFETY: no arguments.
    let ns = with(|_| unsafe { ffi::kvw_frame_period_ns() });
    Duration::from_nanos(if ns == 0 { 16_666_667 } else { ns })
}

/// True without a desktop: the window is the whole screen.
pub fn standalone() -> bool {
    // SAFETY: no arguments.
    with(|_| unsafe { ffi::kvw_standalone() } != 0)
}

// ----------------------------------------------------------------- events

/// Modifier keys and locks (MOD_* in abi/input.h).
pub mod modifiers {
    pub const LEFT_SHIFT: u32 = 1 << 0;
    pub const RIGHT_SHIFT: u32 = 1 << 1;
    pub const LEFT_CTRL: u32 = 1 << 2;
    pub const RIGHT_CTRL: u32 = 1 << 3;
    pub const LEFT_ALT: u32 = 1 << 4;
    pub const RIGHT_ALT: u32 = 1 << 5;
    pub const LEFT_SUPER: u32 = 1 << 6;
    pub const RIGHT_SUPER: u32 = 1 << 7;
    pub const CAPS_LOCK: u32 = 1 << 8;
    pub const NUM_LOCK: u32 = 1 << 9;
    pub const SCROLL_LOCK: u32 = 1 << 10;
    pub const SHIFT: u32 = LEFT_SHIFT | RIGHT_SHIFT;
    pub const CTRL: u32 = LEFT_CTRL | RIGHT_CTRL;
    pub const ALT: u32 = LEFT_ALT | RIGHT_ALT;
    pub const SUPER: u32 = LEFT_SUPER | RIGHT_SUPER;
}

/// Mouse buttons (BUTTON_* in abi/input.h).
pub mod buttons {
    pub const LEFT: u32 = 1 << 0;
    pub const RIGHT: u32 = 1 << 1;
    pub const MIDDLE: u32 = 1 << 2;
    pub const BACK: u32 = 1 << 3;
    pub const FORWARD: u32 = 1 << 4;
    pub const ALL: u32 = LEFT | RIGHT | MIDDLE | BACK | FORWARD;
}

/// What a key did.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum KeyAction {
    Release,
    Press,
    Repeat,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KeyInput {
    /// The physical key, by its place on a US keyboard.
    pub key: Key,
    pub action: KeyAction,
    /// The character this press types in the person's layout (None for
    /// releases, keys like F1, a dead key's first half).
    pub text: Option<char>,
    /// A dead key's accent that could not combine: type it before `text`.
    pub accent: Option<char>,
    /// [`modifiers`] after the event.
    pub modifiers: u32,
    pub time_ms: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PointerInput {
    /// In the window's contents (may be outside it while a button is held).
    pub x: i32,
    pub y: i32,
    pub dx: i32,
    pub dy: i32,
    /// [`buttons`] held after the event, and those that went down or up.
    pub buttons: u32,
    pub changed: u32,
    /// Scroll steps: + is up (away from you) / right.
    pub wheel: i32,
    pub hwheel: i32,
    pub modifiers: u32,
    pub time_ms: u64,
}

/// An event of a window (or of the desktop).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Event {
    Key(WindowId, KeyInput),
    Pointer(WindowId, PointerInput),
    /// The window is now the active one (true), or no longer.
    Focus(WindowId, bool),
    /// The person asked for the window to close.
    CloseRequested(WindowId),
    /// The window's contents have a new size.
    Resized(WindowId, u32, u32),
    /// Shown (true) or minimized.
    Visible(WindowId, bool),
    /// A frame callback (see [`request_frame`]): draw for `next`.
    Frame { window: WindowId, next_ns: u64, period_ns: u64 },
    /// The person's choices changed ([`scale_percent`], [`dark`]).
    Settings,
    /// The desktop is gone: nothing more will work. Exit.
    Gone,
}

/// What [`wait`] found.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Wait {
    Event(Event),
    /// The time passed.
    Timeout,
    /// Another thread wanted the lock or called [`wake`]: look at your
    /// queues, then wait again.
    Woken,
}

fn char_of(value: u32) -> Option<char> {
    if value == 0 {
        None
    } else {
        char::from_u32(value)
    }
}

/// The C side's event as ours; None for numbers we don't know (a newer
/// library: skipped, never guessed at).
fn decode(e: &ffi::KvwEvent) -> Option<Event> {
    let window = WindowId::from_raw(e.window);
    let event = match e.kind {
        1 => {
            let action = match e.action {
                0 => KeyAction::Release,
                1 => KeyAction::Press,
                2 => KeyAction::Repeat,
                _ => return None,
            };
            Event::Key(
                window?,
                KeyInput {
                    key: Key::from_raw(e.key),
                    action,
                    text: char_of(e.codepoint),
                    accent: char_of(e.accent),
                    modifiers: e.modifiers,
                    time_ms: e.time_ms,
                },
            )
        }
        2 => Event::Pointer(
            window?,
            PointerInput {
                x: e.x,
                y: e.y,
                dx: e.dx,
                dy: e.dy,
                buttons: e.buttons & buttons::ALL,
                changed: e.changed & buttons::ALL,
                wheel: e.wheel,
                hwheel: e.hwheel,
                modifiers: e.modifiers,
                time_ms: e.time_ms,
            },
        ),
        3 => Event::Focus(window?, e.on != 0),
        4 => Event::CloseRequested(window?),
        5 => {
            if e.width <= 0 || e.height <= 0 {
                return None;
            }
            Event::Resized(window?, e.width as u32, e.height as u32)
        }
        6 => Event::Visible(window?, e.on != 0),
        7 => Event::Gone,
        8 => Event::Frame { window: window?, next_ns: e.frame_next_ns, period_ns: e.frame_period_ns },
        9 => Event::Settings,
        _ => return None,
    };
    Some(event)
}

/// Wait up to `timeout` (None: as long as it takes; zero: just look) for
/// an event. Only one thread may wait at a time (a second waiter would
/// simply wait its turn for the lock). `Err` with [`Error::is_gone`] when
/// there is no desktop connection any more.
pub fn wait(timeout: Option<Duration>) -> Result<Wait> {
    WAITER_PENDING.store(true, SeqCst);
    let mut lib = LIB.lock().unwrap_or_else(|e| e.into_inner());
    WAITER_PENDING.store(false, SeqCst);
    ready(&mut lib)?;
    // SAFETY: no arguments.
    let standalone = unsafe { ffi::kvw_standalone() } != 0;
    if standalone {
        // Without a desktop the C side doesn't watch the pipe (KICK carries
        // the wake instead): empty it here, or `wake` would fill it.
        // SAFETY: our own pipe's read end (non-blocking).
        unsafe { ffi::kvw_wake_drain(lib.wake_read) };
    }
    // Announce that we wait, then look for anyone who wants us not to.
    WAITING.store(true, SeqCst);
    let wanted = WANT.load(SeqCst) > 0;
    let kicked = KICK.swap(false, SeqCst);
    if wanted || kicked {
        WAITING.store(false, SeqCst);
        // Look once without waiting before letting go, so a thread that
        // calls the library nonstop can't keep the events from us.
        let mut raw = ffi::KvwEvent::default();
        // SAFETY: as below; no pipe, no waiting.
        let r = unsafe { ffi::kvw_wait(&mut raw, 0, -1) };
        drop(lib);
        if r == 1 {
            if let Some(event) = decode(&raw) {
                if kicked {
                    KICK.store(true, SeqCst); // still to be seen by the caller
                }
                return Ok(Wait::Event(event));
            }
        } else if r < 0 {
            return Err(Error::new("waiting for the window's events failed", r));
        }
        std::thread::yield_now();
        return Ok(Wait::Woken);
    }
    let mut ms = match timeout {
        None => ffi::TIMEOUT_FOREVER,
        // Rounded up, so a wait never ends before its time.
        Some(t) => (t.as_nanos().div_ceil(1_000_000)).min(u64::MAX as u128 - 1) as u64,
    };
    let sliced = standalone && ms > STANDALONE_SLICE.as_millis() as u64;
    if sliced {
        ms = STANDALONE_SLICE.as_millis() as u64;
    }
    let mut raw = ffi::KvwEvent::default();
    // SAFETY: `raw` is a KvwEvent of the size kvw_abi gave (checked in
    // `ready`); the pipe's read end is ours.
    let r = unsafe { ffi::kvw_wait(&mut raw, ms, if standalone { -1 } else { lib.wake_read }) };
    WAITING.store(false, SeqCst);
    match r {
        1 => match decode(&raw) {
            Some(event) => Ok(Wait::Event(event)),
            None => Ok(Wait::Woken), // of no use to us: look again
        },
        0 if sliced => {
            drop(lib);
            std::thread::yield_now();
            Ok(Wait::Woken)
        }
        0 => Ok(Wait::Timeout),
        2 => {
            // SAFETY: our own pipe's read end.
            unsafe { ffi::kvw_wake_drain(lib.wake_read) };
            KICK.store(false, SeqCst);
            drop(lib);
            std::thread::yield_now();
            Ok(Wait::Woken)
        }
        err => Err(Error::new("waiting for the window's events failed", err)),
    }
}

// --------------------------------------------------------- golden pictures

/// Golden pictures (user/include/golden.h): the apps' self-tests hash what
/// they drew and compare it with the hash kept in their source.
pub mod golden {
    use super::*;

    fn fits(pixels: &[u32], width: u32, height: u32) -> bool {
        width > 0
            && height > 0
            && width <= MAX_SIDE
            && height <= MAX_SIDE
            && pixels.len() >= width as usize * height as usize
    }

    /// FNV-1a over every pixel's four bytes (the hash golden.h keeps).
    pub fn hash(pixels: &[u32], width: u32, height: u32) -> u64 {
        if !fits(pixels, width, height) {
            return 0;
        }
        // SAFETY: the picture holds width * height values (checked).
        unsafe { ffi::kvw_golden_hash(pixels.as_ptr(), width as i32, height as i32, width as i32) }
    }

    /// Compare the picture's hash with `expected`; on a difference print
    /// the line to paste. With an output folder set the picture is also
    /// saved as APP-NAME.bmp. `app` and `name`: letters, digits and '-'.
    pub fn check(app: &str, name: &str, pixels: &[u32], width: u32, height: u32, expected: u64) -> bool {
        let ok_word = |s: &str| !s.is_empty() && s.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-');
        if !fits(pixels, width, height) || !ok_word(app) || !ok_word(name) {
            return false;
        }
        let (app, name) = (c_text(app), c_text(name));
        // SAFETY: NUL-terminated words; the picture holds width * height values.
        with(|_| unsafe {
            ffi::kvw_golden_check(
                app.as_ptr(),
                name.as_ptr(),
                pixels.as_ptr(),
                width as i32,
                height as i32,
                width as i32,
                expected,
            ) == 0
        })
    }

    /// Save every checked picture in `folder` too. The text is kept for the
    /// rest of the program (golden.h keeps it by pointer).
    pub fn set_output(folder: &str) {
        let folder: &'static CStr = Box::leak(c_text(folder).into_boxed_c_str());
        // SAFETY: the text lives for the rest of the program.
        with(|_| unsafe { ffi::kvw_golden_set_output(folder.as_ptr() as *const c_char) })
    }
}
