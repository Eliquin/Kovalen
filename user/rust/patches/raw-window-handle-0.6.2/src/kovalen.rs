// Kovalen's handles (added by Kovalen's patch, user/rust/patches/ in the
// Kovalen repository; docs/RUST.md section 8). Kovalen's windows are named
// by a number (kovalen-window's WindowId), never by a pointer, so the
// window handle holds the number: a closed window's number is refused by
// every call, so a stale handle can't reach freed memory.
use core::num::NonZeroU32;

/// Raw display handle for Kovalen: there is one desktop per session, so
/// there is nothing to name.
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct KovalenDisplayHandle {}

impl KovalenDisplayHandle {
    /// Create a new display handle.
    pub fn new() -> Self {
        Self {}
    }
}

/// Raw window handle for Kovalen.
#[non_exhaustive]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct KovalenWindowHandle {
    /// The window's number (kovalen-window's `WindowId`).
    pub window: NonZeroU32,
}

impl KovalenWindowHandle {
    /// Create a new handle to the window with this number.
    pub fn new(window: NonZeroU32) -> Self {
        Self { window }
    }
}
