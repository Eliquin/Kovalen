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
//!
//! # Drags, the file chooser, the clipboard, the person's choices
//!
//! Events stay small and `Copy`: what they would carry that is not -
//! a drag's paths, a chosen file - is kept here, taken under the same lock
//! right after the event arrived, and fetched by number: [`drag_paths`]
//! for an [`Event::DragEnter`] or [`Event::Drop`], [`chooser::take`] for an
//! [`Event::Chosen`] (winit's back end turns the first into `DroppedFile`
//! events; a winit program asks [`chooser::take`] itself). The clipboard
//! ([`clipboard`]) is the kernel's and needs no lock. [`choices`] gives
//! every system-wide choice (Settings > Appearance, Accessibility,
//! Region).

use std::collections::VecDeque;
use std::ffi::{c_char, c_int, c_void, CStr, CString, OsStr};
use std::fmt;
use std::fs::File;
use std::num::NonZeroU32;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::io::FromRawFd;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicUsize, Ordering::SeqCst};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::Duration;

mod keys;
pub use keys::Key;

/// The flat interface's version this crate is written for (wm_flat.h).
const ABI_VERSION: u32 = 3;

/// How many windows one program may have open (WM_WINDOWS_PER_PROGRAM in
/// wm/protocol.h), and how many screens' worth of pixels they may hold
/// together (WM_PROGRAM_SCREENS).
pub const WINDOWS_PER_PROGRAM: u32 = 32;
pub const PROGRAM_SCREENS: u32 = 8;
/// How many screens' worth of pixels all the windows of one account's
/// programs may hold together (WM_ACCOUNT_SCREENS).
pub const ACCOUNT_SCREENS: u32 = 12;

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
    use std::ffi::{c_char, c_int, c_void};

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
        pub drag: u32,
        pub actions: u32,
        pub drag_action: u32,
        pub drag_result: u32,
        pub count: u32,
        pub request: u32,
        pub status: i32,
        pub mode: u32,
        pub file: i32,
        pub reserved3: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct KvwChoices {
        pub serial: u32,
        pub dark: u32,
        pub accent: u32,
        pub scale: u32,
        pub text_size: u32,
        pub high_contrast: u32,
        pub reduce_motion: u32,
        pub focus_always: u32,
        pub week_start: u32,
        pub date_format: u32,
        pub temperature: u32,
        pub reserved: u32,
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
        pub fn kvw_choices(out: *mut KvwChoices, size: usize) -> c_int;
        pub fn kvw_event_path(index: usize, out: *mut c_char, size: usize, needed: *mut usize) -> c_int;
        pub fn kvw_drag_answer(window: u32, drag: u32, action: u32) -> c_int;
        pub fn kvw_drag_start(
            window: u32,
            paths: *const *const c_char,
            count: usize,
            actions: u32,
            drag: *mut u32,
        ) -> c_int;
        pub fn kvw_drag_cancel(window: u32, drag: u32) -> c_int;
        pub fn kvw_choose(
            window: u32,
            request: u32,
            mode: u32,
            start: *const c_char,
            name: *const c_char,
            types: *const c_char,
        ) -> c_int;
        pub fn kvw_save_finish(request: u32, commit: c_int) -> c_int;
        pub fn kvw_clipboard_put_text(text: *const c_char, size: usize) -> c_int;
        pub fn kvw_clipboard_get_text(data: *mut *mut c_char, size: *mut usize) -> c_int;
        pub fn kvw_clipboard_put_files(paths: *const *const c_char, count: usize, cut: c_int) -> c_int;
        pub fn kvw_clipboard_get_files(
            data: *mut *mut c_char,
            size: *mut usize,
            count: *mut usize,
            cut: *mut c_int,
        ) -> c_int;
        pub fn kvw_clipboard_put_image(bmp: *const c_void, size: usize) -> c_int;
        pub fn kvw_clipboard_get_image(data: *mut *mut c_void, size: *mut usize) -> c_int;
        pub fn kvw_clipboard_has(format: u32) -> c_int;
        pub fn kvw_clipboard_sequence() -> u64;
        pub fn kvw_clipboard_clear(sequence: u64) -> c_int;
        pub fn kvw_free(data: *mut c_void);
    }

    pub const EVENT_DRAG_ENTER: u32 = 10;
    pub const EVENT_DRAG_OVER: u32 = 11;
    pub const EVENT_DRAG_LEAVE: u32 = 12;
    pub const EVENT_DROP: u32 = 13;
    pub const EVENT_DRAG_DONE: u32 = 14;
    pub const EVENT_CHOSEN: u32 = 15;
    pub const EVENT_SAVED: u32 = 16;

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
pub const EBUSY: i32 = 16;
pub const EINVAL: i32 = 22;
pub const ENFILE: i32 = 23;
pub const EMFILE: i32 = 24;
pub const EPIPE: i32 = 32;
pub const ERANGE: i32 = 34;
pub const ENOSYS: i32 = 38;
pub const EDQUOT: i32 = 122;
pub const ECANCELED: i32 = 125;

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
        let r = unsafe { ffi::kvw_open(title.as_ptr(), w, h, flags, &mut number) };
        // The limits say which (wm/protocol.h "A PROGRAM'S WINDOWS").
        check(
            match -r {
                EMFILE => "cannot open a window: this program has as many open as Kovalen allows (32)",
                EDQUOT => {
                    "cannot open a window: the windows would hold more pixels than Kovalen \
                     allows one program (8 screens) or all of one account's programs (12 \
                     screens); close or shrink one"
                }
                ENFILE => {
                    "cannot open a window: the desktop has as many open as it allows; \
                     close some (the system's own windows still open)"
                }
                _ => "cannot open a window",
            },
            r,
        )?;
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
    /// The person's choices changed ([`choices`], [`scale_percent`], [`dark`]).
    Settings,
    /// Files are dragged over the window: answer with [`drag_answer`]
    /// (every `DragEnter` and `DragOver`, or the drop is refused). The
    /// paths: [`drag_paths`]. `actions`: what the source allows
    /// ([`DRAG_COPY`], [`DRAG_MOVE`]).
    DragEnter { window: WindowId, drag: u32, x: i32, y: i32, modifiers: u32, actions: u32, count: u32 },
    /// They moved, or Ctrl/Shift changed: answer again.
    DragOver { window: WindowId, drag: u32, x: i32, y: i32, modifiers: u32, actions: u32, count: u32 },
    /// They went away (or the drag was cancelled).
    DragLeave { window: WindowId, drag: u32 },
    /// They were dropped here: copy or move them now (`action`: the last
    /// answer). The paths: [`drag_paths`]; look again, they may have
    /// changed since the drag began.
    Drop { window: WindowId, drag: u32, x: i32, y: i32, modifiers: u32, action: u32, count: u32 },
    /// A drag this program started ([`drag_start`]) is over: `action` is
    /// what the target does (0: nothing), `dropped` false if cancelled.
    DragDone { window: WindowId, drag: u32, action: u32, dropped: bool },
    /// The file chooser answered request `request` ([`chooser::ask`]):
    /// the answer with [`chooser::take`].
    Chosen { request: u32 },
    /// A Save was put in place or thrown away ([`chooser::finish_save`]):
    /// the answer with [`chooser::take`].
    Saved { request: u32 },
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

/// A path the C side gave as bytes.
fn path_of(bytes: &[u8]) -> PathBuf {
    PathBuf::from(OsStr::from_bytes(bytes))
}

/// The paths of the event kvw_wait gave last, `count` of them (with the
/// lock held, before the next wait). A path that can't be read ends the
/// list there: never a made-up one.
fn event_paths(count: u32) -> Vec<PathBuf> {
    let mut paths = Vec::with_capacity(count.min(1024) as usize);
    let mut buffer = vec![0u8; 512];
    for index in 0..count as usize {
        let mut needed = 0usize;
        // SAFETY: the buffer holds buffer.len() bytes; kvw_event_path
        // writes at most that many, or none and says how many it needs.
        let mut r = unsafe {
            ffi::kvw_event_path(index, buffer.as_mut_ptr() as *mut c_char, buffer.len(), &mut needed)
        };
        if r == -ERANGE && needed > buffer.len() && needed <= 64 * 1024 {
            buffer.resize(needed, 0);
            // SAFETY: as above, with the size it asked for.
            r = unsafe {
                ffi::kvw_event_path(index, buffer.as_mut_ptr() as *mut c_char, buffer.len(), &mut needed)
            };
        }
        if r < 0 {
            break;
        }
        paths.push(path_of(&buffer[..r as usize]));
    }
    paths
}

/// The last drags' paths ([`drag_paths`]): a few are kept, as wm.h keeps
/// two - plenty to handle a drop.
const DRAGS_KEPT: usize = 4;
static DRAGS: Mutex<VecDeque<(u32, Arc<[PathBuf]>)>> = Mutex::new(VecDeque::new());

fn keep_drag(drag: u32, paths: Vec<PathBuf>) {
    let mut drags = DRAGS.lock().unwrap_or_else(|e| e.into_inner());
    drags.retain(|(d, _)| *d != drag);
    if drags.len() == DRAGS_KEPT {
        drags.pop_front();
    }
    drags.push_back((drag, paths.into()));
}

/// The paths dragged in drag `drag` (absolute; checked by the desktop), as
/// its latest [`Event::DragEnter`], [`Event::DragOver`] or [`Event::Drop`]
/// gave them. None for a drag too old to be kept, or unknown.
pub fn drag_paths(drag: u32) -> Option<Arc<[PathBuf]>> {
    let drags = DRAGS.lock().unwrap_or_else(|e| e.into_inner());
    drags.iter().rev().find(|(d, _)| *d == drag).map(|(_, p)| Arc::clone(p))
}

/// What the event carries beyond itself, taken right after kvw_wait gave
/// it (the lock still held): a drag's paths, a chooser's answer.
fn take_extras(e: &ffi::KvwEvent) {
    match e.kind {
        ffi::EVENT_DRAG_ENTER | ffi::EVENT_DRAG_OVER | ffi::EVENT_DROP => {
            if e.window != 0 {
                keep_drag(e.drag, event_paths(e.count));
            }
        }
        ffi::EVENT_CHOSEN => {
            let answer = if e.status == 0 && e.file >= 0 {
                let path = event_paths(e.count).into_iter().next();
                // SAFETY: the C side gave us this descriptor to own
                // (wm_flat.h `file`): nothing else closes it.
                let file = unsafe { File::from_raw_fd(e.file) };
                match (path, chooser::Mode::from_raw(e.mode)) {
                    (Some(path), Some(mode)) => chooser::Answer::Chosen { mode, path, file },
                    _ => chooser::Answer::Failed(Error::new("the file chooser's answer was not whole", -EINVAL)),
                }
            } else {
                chooser::Answer::Failed(chooser::refusal(e.status))
            };
            chooser::keep(e.request, answer);
        }
        ffi::EVENT_SAVED => {
            let answer = if e.status == 0 {
                chooser::Answer::Saved
            } else {
                chooser::Answer::Failed(chooser::refusal(e.status))
            };
            chooser::keep(e.request, answer);
        }
        _ => {}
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
        ffi::EVENT_DRAG_ENTER => Event::DragEnter {
            window: window?,
            drag: e.drag,
            x: e.x,
            y: e.y,
            modifiers: e.modifiers,
            actions: e.actions & (DRAG_COPY | DRAG_MOVE),
            count: e.count,
        },
        ffi::EVENT_DRAG_OVER => Event::DragOver {
            window: window?,
            drag: e.drag,
            x: e.x,
            y: e.y,
            modifiers: e.modifiers,
            actions: e.actions & (DRAG_COPY | DRAG_MOVE),
            count: e.count,
        },
        ffi::EVENT_DRAG_LEAVE => Event::DragLeave { window: window?, drag: e.drag },
        ffi::EVENT_DROP => Event::Drop {
            window: window?,
            drag: e.drag,
            x: e.x,
            y: e.y,
            modifiers: e.modifiers,
            action: e.drag_action & (DRAG_COPY | DRAG_MOVE),
            count: e.count,
        },
        ffi::EVENT_DRAG_DONE => Event::DragDone {
            window: window?,
            drag: e.drag,
            action: e.drag_action & (DRAG_COPY | DRAG_MOVE),
            dropped: e.drag_result == 1,
        },
        ffi::EVENT_CHOSEN => Event::Chosen { request: e.request },
        ffi::EVENT_SAVED => Event::Saved { request: e.request },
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
        if r == 1 {
            take_extras(&raw);
        }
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
    if r == 1 {
        take_extras(&raw);
    }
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

// ------------------------------------------------------- drag and drop

/// Drag actions: the target copies the files, or moves them.
pub const DRAG_COPY: u32 = 1;
pub const DRAG_MOVE: u32 = 2;

/// Answer an [`Event::DragEnter`] or [`Event::DragOver`]: what a drop here
/// would do - [`DRAG_COPY`], [`DRAG_MOVE`] (one the source allows) or 0
/// (no).
pub fn drag_answer(window: WindowId, drag: u32, action: u32) -> Result<()> {
    // SAFETY: plain values; the C side checks them.
    with(|_| check("cannot answer the drag", unsafe { ffi::kvw_drag_answer(window.get(), drag, action) }))
}

fn c_path(path: &Path) -> Result<CString> {
    CString::new(path.as_os_str().as_bytes()).map_err(|_| Error::new("a path with a NUL in it", -EINVAL))
}

/// Start dragging `paths` (absolute and canonical) out of the window,
/// once the left button went down in it and the pointer moved with it
/// held. `actions`: what the target may do ([`DRAG_COPY`] | [`DRAG_MOVE`]).
/// The drag's number; [`Event::DragDone`] tells how it ended.
pub fn drag_start(window: WindowId, paths: &[&Path], actions: u32) -> Result<u32> {
    let owned = paths.iter().map(|p| c_path(p)).collect::<Result<Vec<CString>>>()?;
    let pointers: Vec<*const c_char> = owned.iter().map(|p| p.as_ptr()).collect();
    with(|lib| {
        ready(lib)?;
        let mut drag = 0u32;
        // SAFETY: `pointers` holds pointers to live NUL-terminated paths.
        check("cannot start the drag", unsafe {
            ffi::kvw_drag_start(window.get(), pointers.as_ptr(), pointers.len(), actions, &mut drag)
        })?;
        Ok(drag)
    })
}

/// Call off a drag this program started.
pub fn drag_cancel(window: WindowId, drag: u32) -> Result<()> {
    // SAFETY: plain values.
    with(|_| check("cannot cancel the drag", unsafe { ffi::kvw_drag_cancel(window.get(), drag) }))
}

// ------------------------------------------------------------- the chooser

/// The system's file chooser (wm.h "THE SYSTEM FILE CHOOSER"): the person
/// picks a file to open, a place to save or a folder in a window the
/// system draws; the program gets the file, opened, and its path - it
/// never needs a right to the folder.
pub mod chooser {
    use super::*;
    use std::collections::HashMap;

    /// What the chooser asks for.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub enum Mode {
        Open,
        Save,
        Folder,
    }

    impl Mode {
        fn raw(self) -> u32 {
            match self {
                Mode::Open => 1,
                Mode::Save => 2,
                Mode::Folder => 3,
            }
        }
        pub(crate) fn from_raw(raw: u32) -> Option<Mode> {
            match raw {
                1 => Some(Mode::Open),
                2 => Some(Mode::Save),
                3 => Some(Mode::Folder),
                _ => None,
            }
        }
    }

    /// An answer, for [`take`].
    #[derive(Debug)]
    pub enum Answer {
        /// `file` is the program's: Open - the file, to read; Save - the
        /// empty temporary file to write the whole file into, then
        /// [`finish_save`]; Folder - the folder. `path`: where it is (a
        /// Save's: where it will be).
        Chosen { mode: Mode, path: PathBuf, file: File },
        /// [`finish_save`] was carried out.
        Saved,
        /// The person said no ([`Error::code`] is -ECANCELED: not a
        /// failure), or it failed.
        Failed(Error),
    }

    pub(crate) fn refusal(status: i32) -> Error {
        match -status {
            ECANCELED => Error::new("the person closed the file chooser", status),
            _ => Error::new("the file chooser failed", if status == 0 { -EINVAL } else { status }),
        }
    }

    /// Answers not yet taken, by request. The C side answers each request
    /// once (and at most WM_CHOOSE_OPEN_MAX are open), so this stays small.
    static ANSWERS: Mutex<Option<HashMap<u32, Answer>>> = Mutex::new(None);

    pub(crate) fn keep(request: u32, answer: Answer) {
        let mut answers = ANSWERS.lock().unwrap_or_else(|e| e.into_inner());
        // A second answer for the same number replaces an untaken one (its
        // file is closed when dropped).
        answers.get_or_insert_with(HashMap::new).insert(request, answer);
    }

    /// The answer to request `request`, once ([`Event::Chosen`] or
    /// [`Event::Saved`] said it came). None while none came.
    pub fn take(request: u32) -> Option<Answer> {
        let mut answers = ANSWERS.lock().unwrap_or_else(|e| e.into_inner());
        answers.as_mut().and_then(|a| a.remove(&request))
    }

    fn c_opt(text: Option<&str>) -> Result<Option<CString>> {
        text.map(|t| CString::new(t).map_err(|_| Error::new("a NUL in the chooser's text", -EINVAL))).transpose()
    }

    /// Ask the person (`window`: the window the chooser belongs to, or
    /// None). `request`: the program's own non-zero number for it, which
    /// the answer carries. `start`: a folder, or a Save's old path (None:
    /// where this program last chose); `name`: a Save's suggested name;
    /// `types`: name endings to offer, "txt md" (None: any). -EBUSY: too
    /// many requests open, or this number is; -ENOSYS: no desktop.
    pub fn ask(
        window: Option<WindowId>,
        request: u32,
        mode: Mode,
        start: Option<&Path>,
        name: Option<&str>,
        types: Option<&str>,
    ) -> Result<()> {
        if request == 0 {
            return Err(Error::new("a chooser request's number is 0", -EINVAL));
        }
        let start = start.map(c_path).transpose()?;
        let (name, types) = (c_opt(name)?, c_opt(types)?);
        let ptr = |t: &Option<CString>| t.as_ref().map_or(std::ptr::null(), |t| t.as_ptr());
        with(|lib| {
            ready(lib)?;
            // SAFETY: NUL-terminated texts or NULL, alive for the call.
            let r = unsafe {
                ffi::kvw_choose(
                    window.map_or(0, |w| w.get()),
                    request,
                    mode.raw(),
                    ptr(&start),
                    ptr(&name),
                    ptr(&types),
                )
            };
            check(
                match -r {
                    EBUSY => "cannot open the file chooser: it is open already for this program",
                    ENOSYS => "cannot open the file chooser: there is no desktop",
                    _ => "cannot open the file chooser",
                },
                r,
            )
        })
    }

    /// After a Save's [`Answer::Chosen`] - the whole file written into its
    /// `file`, and the file closed (dropped) - put it in place (`commit`)
    /// or throw it away. [`Event::Saved`] answers.
    pub fn finish_save(request: u32, commit: bool) -> Result<()> {
        // SAFETY: plain values.
        with(|_| check("cannot finish the save", unsafe { ffi::kvw_save_finish(request, commit as c_int) }))
    }
}

// ------------------------------------------------------------ the clipboard

/// The clipboard (user/include/clipboard.h): one for the whole computer,
/// kept by the kernel - what one program copies every other can paste,
/// also after it quit. Any thread may use it at any time (it takes no
/// lock of this crate's). There is no "it changed" event: compare
/// [`sequence`] to notice a copy.
pub mod clipboard {
    use super::*;

    /// The formats on the clipboard.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub enum Format {
        Text = 1,
        Files = 2,
        /// A picture, as the bytes of a BMP file.
        Image = 3,
    }

    /// The most bytes of one format (CLIPBOARD_ITEM_LIMIT, 64 MB; the
    /// kernel may also refuse a big clip when RAM is short).
    pub const ITEM_MAX: usize = 64 << 20;

    /// Files on the clipboard.
    #[derive(Clone, Debug, PartialEq, Eq)]
    pub struct Files {
        pub paths: Vec<PathBuf>,
        /// To be moved (Cut), not copied.
        pub cut: bool,
    }

    /// Memory the C side gave, freed when dropped.
    struct Given(*mut c_void, usize);

    impl Given {
        fn bytes(&self) -> &[u8] {
            if self.0.is_null() || self.1 == 0 {
                &[]
            } else {
                // SAFETY: the C side gave `self.1` bytes at `self.0`, ours
                // until kvw_free.
                unsafe { std::slice::from_raw_parts(self.0 as *const u8, self.1) }
            }
        }
    }

    impl Drop for Given {
        fn drop(&mut self) {
            // SAFETY: memory from a kvw_clipboard_get_*, freed once.
            unsafe { ffi::kvw_free(self.0) }
        }
    }

    /// Ok(None) for "nothing of that format".
    fn got(what: &'static str, r: c_int) -> Result<bool> {
        match r {
            0 => Ok(true),
            r if r == -ENOENT => Ok(false),
            r => Err(Error::new(what, r)),
        }
    }

    /// Copy text (no NUL in it; at most [`ITEM_MAX`] bytes).
    pub fn set_text(text: &str) -> Result<()> {
        // SAFETY: `text.len()` bytes at its pointer; the C side copies them.
        check("cannot copy the text", unsafe {
            ffi::kvw_clipboard_put_text(text.as_ptr() as *const c_char, text.len())
        })
    }

    /// The clipboard's text (bytes that aren't UTF-8 shown as U+FFFD), or
    /// None.
    pub fn text() -> Result<Option<String>> {
        let (mut data, mut size) = (std::ptr::null_mut::<c_char>(), 0usize);
        // SAFETY: two values written; the memory is ours to free.
        let r = unsafe { ffi::kvw_clipboard_get_text(&mut data, &mut size) };
        let given = Given(data as *mut c_void, size);
        Ok(got("cannot read the clipboard's text", r)?.then(|| String::from_utf8_lossy(given.bytes()).into_owned()))
    }

    /// Copy files and folders (absolute paths), to be moved if `cut`.
    /// They are stored as text too, one per line.
    pub fn set_files(paths: &[&Path], cut: bool) -> Result<()> {
        let owned = paths.iter().map(|p| c_path(p)).collect::<Result<Vec<CString>>>()?;
        let pointers: Vec<*const c_char> = owned.iter().map(|p| p.as_ptr()).collect();
        // SAFETY: `pointers` holds pointers to live NUL-terminated paths.
        check("cannot copy the files", unsafe {
            ffi::kvw_clipboard_put_files(pointers.as_ptr(), pointers.len(), cut as c_int)
        })
    }

    /// The clipboard's files, or None.
    pub fn files() -> Result<Option<Files>> {
        let (mut data, mut size, mut count, mut cut) = (std::ptr::null_mut::<c_char>(), 0usize, 0usize, 0);
        // SAFETY: four values written; the memory is ours to free.
        let r = unsafe { ffi::kvw_clipboard_get_files(&mut data, &mut size, &mut count, &mut cut) };
        let given = Given(data as *mut c_void, size);
        if !got("cannot read the clipboard's files", r)? {
            return Ok(None);
        }
        let paths: Vec<PathBuf> = given
            .bytes()
            .split(|&b| b == 0)
            .filter(|p| !p.is_empty())
            .take(count)
            .map(path_of)
            .collect();
        Ok(Some(Files { paths, cut: cut != 0 }))
    }

    /// Copy a picture: the bytes of a BMP file.
    pub fn set_image(bmp: &[u8]) -> Result<()> {
        // SAFETY: `bmp.len()` bytes at its pointer; the C side copies them.
        check("cannot copy the picture", unsafe {
            ffi::kvw_clipboard_put_image(bmp.as_ptr() as *const c_void, bmp.len())
        })
    }

    /// The clipboard's picture as BMP bytes (decode them as untrusted), or
    /// None.
    pub fn image() -> Result<Option<Vec<u8>>> {
        let (mut data, mut size) = (std::ptr::null_mut::<c_void>(), 0usize);
        // SAFETY: two values written; the memory is ours to free.
        let r = unsafe { ffi::kvw_clipboard_get_image(&mut data, &mut size) };
        let given = Given(data, size);
        Ok(got("cannot read the clipboard's picture", r)?.then(|| given.bytes().to_vec()))
    }

    /// Is there something of `format`?
    pub fn has(format: Format) -> bool {
        // SAFETY: a plain value.
        unsafe { ffi::kvw_clipboard_has(format as u32) != 0 }
    }

    /// Changes whenever the clipboard does.
    pub fn sequence() -> u64 {
        // SAFETY: no arguments.
        unsafe { ffi::kvw_clipboard_sequence() }
    }

    /// Empty the clipboard if it still holds clip `sequence` (0: always).
    /// False when something else was copied since.
    pub fn clear(sequence: u64) -> bool {
        // SAFETY: a plain value.
        unsafe { ffi::kvw_clipboard_clear(sequence) == 0 }
    }
}

// ------------------------------------------------------- the person's choices

/// The person's system-wide choices (Settings > Appearance,
/// Accessibility, Region): what the desktop sent last, or as saved
/// without a desktop. [`Event::Settings`] says they changed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Choices {
    /// Grows by one at each change.
    pub serial: u32,
    /// The dark look (Kovalen's default), or the light one.
    pub dark: bool,
    /// 0 blue, 1 teal, 2 green, 3 orange, 4 red, 5 pink, 6 purple, 7 graphite.
    pub accent: u32,
    /// Per cent, 100..200 in steps of 25.
    pub scale: u32,
    /// Per cent: 100, 125 or 150.
    pub text_size: u32,
    /// "High contrast black".
    pub high_contrast: bool,
    /// No animations.
    pub reduce_motion: bool,
    /// Show the keyboard focus ring always, not only after a key.
    pub focus_always: bool,
    /// ISO weekday the week starts on: 1 Monday, 6 Saturday, 7 Sunday.
    pub week_start: u32,
    /// 0 day-month-year, 1 month-day-year, 2 year-month-day.
    pub date_format: u32,
    pub fahrenheit: bool,
}

pub fn choices() -> Choices {
    let mut c = ffi::KvwChoices::default();
    // SAFETY: the struct's own size; the C side fills at most that.
    let r = with(|_| unsafe { ffi::kvw_choices(&mut c, std::mem::size_of::<ffi::KvwChoices>()) });
    if r < 0 {
        c = ffi::KvwChoices { dark: 1, scale: 100, text_size: 100, week_start: 1, ..Default::default() };
    }
    Choices {
        serial: c.serial,
        dark: c.dark != 0,
        accent: c.accent.min(7),
        scale: c.scale.clamp(100, 200),
        text_size: c.text_size.clamp(100, 150),
        high_contrast: c.high_contrast != 0,
        reduce_motion: c.reduce_motion != 0,
        focus_always: c.focus_always != 0,
        week_start: c.week_start,
        date_format: c.date_format.min(2),
        fahrenheit: c.temperature != 0,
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
