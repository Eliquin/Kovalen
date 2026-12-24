//! Kovalen (added by Kovalen's patch: user/rust/patches/ in the Kovalen
//! repository; docs/RUST.md section 8).
//!
//! Kovalen's desktop through `kovalen-window`, the safe Rust side of the
//! C window client's flat interface (user/wm/wm_flat.h). Kovalen's Rust
//! programs are built for `x86_64-unknown-linux-musl` with `--cfg kovalen`
//! (tools/kovalen-cargo), so this back end is chosen by the `kovalen_platform`
//! alias (build.rs) in place of X11 and Wayland. It follows the shape of
//! the Orbital back end (Redox), the smallest one: one event loop thread,
//! queues behind locks for what other threads ask (redraws, user events),
//! and a wake-up that ends the loop's wait.
//!
//! Every call into Kovalen can fail - the desktop may go away, a window
//! may be refused - and none panics: failures come back as winit's errors,
//! or are logged and ignored where winit's interface has no error to give
//! (setters such as `set_title`).

#[cfg(any(feature = "rwh_04", feature = "rwh_05"))]
compile_error!("winit on Kovalen gives raw-window-handle 0.6 handles only (the rwh_06 feature)");

use std::fmt::{self, Display, Formatter};

use smol_str::SmolStr;

use crate::dpi::{PhysicalPosition, PhysicalSize};
use crate::keyboard::Key;

pub(crate) use self::event_loop::{ActiveEventLoop, EventLoop, EventLoopProxy, OwnedDisplayHandle};
mod event_loop;
mod keyboard;

pub use self::window::Window;
mod window;

#[derive(Default, Debug, Copy, Clone, PartialEq, Eq, Hash)]
pub(crate) struct PlatformSpecificEventLoopAttributes {}

/// A window's number (kovalen-window's `WindowId`; 0 is never one).
#[derive(Clone, Copy, Debug, Eq, Hash, Ord, PartialEq, PartialOrd)]
pub struct WindowId {
    number: u32,
}

impl WindowId {
    pub const fn dummy() -> Self {
        WindowId { number: 0 }
    }

    fn of(window: kovalen_window::WindowId) -> Self {
        WindowId { number: window.get() }
    }
}

impl From<WindowId> for u64 {
    fn from(id: WindowId) -> Self {
        id.number as u64
    }
}

impl From<u64> for WindowId {
    fn from(raw: u64) -> Self {
        // A number that doesn't fit is no window of ours: the dummy, which
        // every call refuses.
        Self { number: u32::try_from(raw).unwrap_or(0) }
    }
}

#[derive(Clone, Copy, Debug, Eq, Hash, Ord, PartialEq, PartialOrd)]
pub struct DeviceId;

impl DeviceId {
    pub const fn dummy() -> Self {
        DeviceId
    }
}

#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub struct PlatformSpecificWindowAttributes;

#[derive(Clone, Debug)]
pub struct OsError(kovalen_window::Error);

impl Display for OsError {
    fn fmt(&self, fmt: &mut Formatter<'_>) -> Result<(), fmt::Error> {
        self.0.fmt(fmt)
    }
}

pub(crate) use crate::cursor::{
    NoCustomCursor as PlatformCustomCursor, NoCustomCursor as PlatformCustomCursorSource,
};
pub(crate) use crate::icon::NoIcon as PlatformIcon;

/// The screen: Kovalen's desktop shows one (the laptop's panel, or the
/// external screen chosen at boot).
#[derive(Clone, Debug, Eq, Hash, Ord, PartialEq, PartialOrd)]
pub struct MonitorHandle;

impl MonitorHandle {
    pub fn name(&self) -> Option<String> {
        Some("Kovalen screen".to_owned())
    }

    pub fn size(&self) -> PhysicalSize<u32> {
        kovalen_window::screen().map_or(PhysicalSize::new(0, 0), |(w, h, _)| PhysicalSize::new(w, h))
    }

    pub fn position(&self) -> PhysicalPosition<i32> {
        (0, 0).into()
    }

    pub fn scale_factor(&self) -> f64 {
        kovalen_window::scale_percent() as f64 / 100.0
    }

    pub fn refresh_rate_millihertz(&self) -> Option<u32> {
        let period = kovalen_window::frame_period().as_nanos();
        (period > 0).then(|| (1_000_000_000_000u128 / period).min(u32::MAX as u128) as u32)
    }

    pub fn video_modes(&self) -> impl Iterator<Item = VideoModeHandle> {
        // The desktop's own mode only: programs can't change it.
        let size = self.size().into();
        std::iter::once(VideoModeHandle {
            size,
            bit_depth: 32,
            refresh_rate_millihertz: self.refresh_rate_millihertz().unwrap_or(60_000),
            monitor: self.clone(),
        })
    }
}

#[derive(Clone, Debug, Eq, Hash, PartialEq)]
pub struct VideoModeHandle {
    size: (u32, u32),
    bit_depth: u16,
    refresh_rate_millihertz: u32,
    monitor: MonitorHandle,
}

impl VideoModeHandle {
    pub fn size(&self) -> PhysicalSize<u32> {
        self.size.into()
    }

    pub fn bit_depth(&self) -> u16 {
        self.bit_depth
    }

    pub fn refresh_rate_millihertz(&self) -> u32 {
        self.refresh_rate_millihertz
    }

    pub fn monitor(&self) -> MonitorHandle {
        self.monitor.clone()
    }
}

#[derive(Debug, Clone, Eq, PartialEq, Hash)]
pub struct KeyEventExtra {
    pub key_without_modifiers: Key,
    pub text_with_all_modifiers: Option<SmolStr>,
}
