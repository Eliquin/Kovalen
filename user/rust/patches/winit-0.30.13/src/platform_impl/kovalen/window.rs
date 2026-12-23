//! A Kovalen window (added by Kovalen's patch).
//!
//! The window itself lives in Kovalen's C library; this holds its number
//! and what winit asks about that Kovalen doesn't keep (the title, the
//! pointer's shape). Any thread may call these: kovalen-window takes its
//! lock, and what the event loop must do (send the first size, a redraw,
//! the window's end) goes through the shared queues and a wake-up.
//!
//! Kovalen's desktop places windows itself, gives every window its frame
//! (title bar, close button) and has no always-on-top, hidden or
//! borderless windows, so those requests are accepted and change nothing,
//! as winit documents for platforms without them.

use std::collections::VecDeque;
use std::num::NonZeroU32;
use std::sync::Arc;

use kovalen_window as kw;

use crate::cursor::Cursor;
use crate::window::CursorIcon;
use crate::dpi::{PhysicalPosition, PhysicalSize, Position, Size};
use crate::error;
use crate::platform_impl::Fullscreen;
use crate::window::{self, ImePurpose, Theme, WindowButtons, WindowLevel};

use super::event_loop::{ActiveEventLoop, Shared, WindowState};
use super::{MonitorHandle, OsError, WindowId};

/// A window's size when the program asks for none.
const DEFAULT_SIZE: (u32, u32) = (800, 600);

pub struct Window {
    window: kw::WindowId,
    shared: Arc<Shared>,
}

/// winit's cursor icons as the shapes Kovalen's desktop draws.
fn kovalen_cursor(icon: CursorIcon) -> kw::Cursor {
    match icon {
        CursorIcon::Text | CursorIcon::VerticalText => kw::Cursor::Text,
        CursorIcon::EwResize | CursorIcon::ColResize | CursorIcon::EResize | CursorIcon::WResize => {
            kw::Cursor::ResizeLeftRight
        },
        CursorIcon::NsResize | CursorIcon::RowResize | CursorIcon::NResize | CursorIcon::SResize => {
            kw::Cursor::ResizeUpDown
        },
        CursorIcon::NwseResize | CursorIcon::NwResize | CursorIcon::SeResize => {
            kw::Cursor::ResizeNwSe
        },
        CursorIcon::NeswResize | CursorIcon::NeResize | CursorIcon::SwResize => {
            kw::Cursor::ResizeNeSw
        },
        // Kovalen's desktop has no other shapes yet: the arrow.
        _ => kw::Cursor::Arrow,
    }
}

impl Window {
    pub(crate) fn new(
        el: &ActiveEventLoop,
        attrs: window::WindowAttributes,
    ) -> Result<Self, error::OsError> {
        let scale = el.shared.scale_factor();
        let (w, h): (u32, u32) = match attrs.inner_size {
            Some(size) => size.to_physical::<u32>(scale).into(),
            None => DEFAULT_SIZE,
        };
        // Kovalen's limits: raised to the least side, the biggest refused
        // by the C library - cut to it here instead, as other platforms do.
        let (w, h) = (w.min(kw::MAX_SIDE), h.min(kw::MAX_SIDE));
        // Full screen needs a resizable window on Kovalen.
        let fullscreen = attrs.fullscreen.is_some();
        let resizable = attrs.resizable || fullscreen;
        let number = kw::open(&attrs.title, w, h, resizable).map_err(|e| os_error!(OsError(e)))?;
        if fullscreen {
            if let Err(e) = kw::set_fullscreen(number, true) {
                tracing::warn!("kovalen: full screen refused: {e}");
            }
        }
        let cursor = match attrs.cursor {
            Cursor::Icon(icon) => kovalen_cursor(icon),
            Cursor::Custom(_) => kw::Cursor::Arrow,
        };
        if cursor != kw::Cursor::Arrow {
            if let Err(e) = kw::set_cursor(number, cursor) {
                tracing::warn!("kovalen: pointer shape refused: {e}");
            }
        }
        el.shared.add_window(number, WindowState {
            title: attrs.title.clone(),
            resizable: attrs.resizable,
            fullscreen,
            focused: false,
            visible: true,
            cursor,
            cursor_visible: true,
        });
        Ok(Self { window: number, shared: el.shared.clone() })
    }

    pub(crate) fn maybe_queue_on_main(&self, f: impl FnOnce(&Self) + Send + 'static) {
        f(self)
    }

    pub(crate) fn maybe_wait_on_main<R: Send>(&self, f: impl FnOnce(&Self) -> R + Send) -> R {
        f(self)
    }

    fn state<R>(&self, f: impl FnOnce(&mut WindowState) -> R) -> Option<R> {
        self.shared.with_window(self.window, f)
    }

    #[inline]
    pub fn id(&self) -> WindowId {
        WindowId::of(self.window)
    }

    #[inline]
    pub fn primary_monitor(&self) -> Option<MonitorHandle> {
        Some(MonitorHandle)
    }

    #[inline]
    pub fn available_monitors(&self) -> VecDeque<MonitorHandle> {
        VecDeque::from([MonitorHandle])
    }

    #[inline]
    pub fn current_monitor(&self) -> Option<MonitorHandle> {
        Some(MonitorHandle)
    }

    #[inline]
    pub fn scale_factor(&self) -> f64 {
        self.shared.scale_factor()
    }

    #[inline]
    pub fn request_redraw(&self) {
        self.shared.request_redraw(self.window);
    }

    #[inline]
    pub fn pre_present_notify(&self) {}

    #[inline]
    pub fn reset_dead_keys(&self) {
        // Kovalen keeps a dead key's state in the kernel's input hub, per
        // keyboard, not per window: nothing to reset from here.
    }

    #[inline]
    pub fn inner_position(&self) -> Result<PhysicalPosition<i32>, error::NotSupportedError> {
        // The desktop places windows and doesn't tell programs where.
        Err(error::NotSupportedError::new())
    }

    #[inline]
    pub fn outer_position(&self) -> Result<PhysicalPosition<i32>, error::NotSupportedError> {
        Err(error::NotSupportedError::new())
    }

    #[inline]
    pub fn set_outer_position(&self, _position: Position) {}

    #[inline]
    pub fn inner_size(&self) -> PhysicalSize<u32> {
        match kw::size(self.window) {
            Ok((w, h)) => PhysicalSize::new(w, h),
            Err(_) => PhysicalSize::new(0, 0), // closed (the desktop is gone)
        }
    }

    #[inline]
    pub fn request_inner_size(&self, size: Size) -> Option<PhysicalSize<u32>> {
        let (w, h): (u32, u32) = size.to_physical::<u32>(self.scale_factor()).into();
        if let Err(e) = kw::set_size(self.window, w.min(kw::MAX_SIDE), h.min(kw::MAX_SIDE)) {
            tracing::warn!("kovalen: new size refused: {e}");
        }
        None // the answer is a Resized event
    }

    #[inline]
    pub fn outer_size(&self) -> PhysicalSize<u32> {
        // The frame is the desktop's; programs see their contents only.
        self.inner_size()
    }

    #[inline]
    pub fn set_min_inner_size(&self, _: Option<Size>) {}

    #[inline]
    pub fn set_max_inner_size(&self, _: Option<Size>) {}

    #[inline]
    pub fn title(&self) -> String {
        self.state(|s| s.title.clone()).unwrap_or_default()
    }

    #[inline]
    pub fn set_title(&self, title: &str) {
        match kw::set_title(self.window, title) {
            Ok(()) => {
                self.state(|s| s.title = title.to_owned());
            },
            Err(e) => tracing::warn!("kovalen: title refused: {e}"),
        }
    }

    #[inline]
    pub fn set_transparent(&self, _transparent: bool) {}

    #[inline]
    pub fn set_blur(&self, _blur: bool) {}

    #[inline]
    pub fn set_visible(&self, _visible: bool) {}

    #[inline]
    pub fn is_visible(&self) -> Option<bool> {
        self.state(|s| s.visible)
    }

    #[inline]
    pub fn resize_increments(&self) -> Option<PhysicalSize<u32>> {
        None
    }

    #[inline]
    pub fn set_resize_increments(&self, _increments: Option<Size>) {}

    #[inline]
    pub fn set_resizable(&self, _resizable: bool) {
        // Kovalen fixes it when the window is opened.
    }

    #[inline]
    pub fn is_resizable(&self) -> bool {
        self.state(|s| s.resizable).unwrap_or(false)
    }

    #[inline]
    pub fn set_minimized(&self, _minimized: bool) {}

    #[inline]
    pub fn is_minimized(&self) -> Option<bool> {
        self.state(|s| !s.visible)
    }

    #[inline]
    pub fn set_maximized(&self, _maximized: bool) {}

    #[inline]
    pub fn is_maximized(&self) -> bool {
        false
    }

    #[inline]
    pub(crate) fn set_fullscreen(&self, monitor: Option<Fullscreen>) {
        let on = monitor.is_some();
        match kw::set_fullscreen(self.window, on) {
            Ok(()) => {
                self.state(|s| s.fullscreen = on);
            },
            Err(e) => tracing::warn!("kovalen: full screen refused: {e}"),
        }
    }

    #[inline]
    pub(crate) fn fullscreen(&self) -> Option<Fullscreen> {
        self.state(|s| s.fullscreen)
            .unwrap_or(false)
            .then_some(Fullscreen::Borderless(Some(MonitorHandle)))
    }

    #[inline]
    pub fn set_decorations(&self, _decorations: bool) {}

    #[inline]
    pub fn is_decorated(&self) -> bool {
        true
    }

    #[inline]
    pub fn set_window_level(&self, _level: WindowLevel) {}

    #[inline]
    pub fn set_window_icon(&self, _window_icon: Option<crate::icon::Icon>) {}

    #[inline]
    pub fn set_ime_cursor_area(&self, _position: Position, _size: Size) {}

    #[inline]
    pub fn set_ime_allowed(&self, _allowed: bool) {}

    #[inline]
    pub fn set_ime_purpose(&self, _purpose: ImePurpose) {}

    #[inline]
    pub fn focus_window(&self) {}

    #[inline]
    pub fn request_user_attention(&self, _request_type: Option<window::UserAttentionType>) {}

    fn apply_cursor(&self, shape: kw::Cursor, visible: bool) {
        let shown = if visible { shape } else { kw::Cursor::None };
        if let Err(e) = kw::set_cursor(self.window, shown) {
            tracing::warn!("kovalen: pointer shape refused: {e}");
        }
    }

    #[inline]
    pub fn set_cursor(&self, cursor: Cursor) {
        let shape = match cursor {
            Cursor::Icon(icon) => kovalen_cursor(icon),
            Cursor::Custom(_) => kw::Cursor::Arrow, // no custom pointers on Kovalen yet
        };
        if let Some(visible) = self.state(|s| {
            s.cursor = shape;
            s.cursor_visible
        }) {
            self.apply_cursor(shape, visible);
        }
    }

    #[inline]
    pub fn set_cursor_position(&self, _: Position) -> Result<(), error::ExternalError> {
        Err(error::ExternalError::NotSupported(error::NotSupportedError::new()))
    }

    #[inline]
    pub fn set_cursor_grab(&self, mode: window::CursorGrabMode) -> Result<(), error::ExternalError> {
        match mode {
            window::CursorGrabMode::None => Ok(()),
            _ => Err(error::ExternalError::NotSupported(error::NotSupportedError::new())),
        }
    }

    #[inline]
    pub fn set_cursor_visible(&self, visible: bool) {
        if let Some(shape) = self.state(|s| {
            s.cursor_visible = visible;
            s.cursor
        }) {
            self.apply_cursor(shape, visible);
        }
    }

    #[inline]
    pub fn drag_window(&self) -> Result<(), error::ExternalError> {
        Err(error::ExternalError::NotSupported(error::NotSupportedError::new()))
    }

    #[inline]
    pub fn drag_resize_window(
        &self,
        _direction: window::ResizeDirection,
    ) -> Result<(), error::ExternalError> {
        Err(error::ExternalError::NotSupported(error::NotSupportedError::new()))
    }

    #[inline]
    pub fn show_window_menu(&self, _position: Position) {}

    #[inline]
    pub fn set_cursor_hittest(&self, _hittest: bool) -> Result<(), error::ExternalError> {
        Err(error::ExternalError::NotSupported(error::NotSupportedError::new()))
    }

    #[cfg(feature = "rwh_06")]
    #[inline]
    pub fn raw_window_handle_rwh_06(&self) -> Result<rwh_06::RawWindowHandle, rwh_06::HandleError> {
        let number = NonZeroU32::new(self.window.get()).ok_or(rwh_06::HandleError::Unavailable)?;
        Ok(rwh_06::RawWindowHandle::Kovalen(rwh_06::KovalenWindowHandle::new(number)))
    }

    #[cfg(feature = "rwh_06")]
    #[inline]
    pub fn raw_display_handle_rwh_06(
        &self,
    ) -> Result<rwh_06::RawDisplayHandle, rwh_06::HandleError> {
        Ok(rwh_06::RawDisplayHandle::Kovalen(rwh_06::KovalenDisplayHandle::new()))
    }

    #[inline]
    pub fn set_enabled_buttons(&self, _buttons: WindowButtons) {}

    #[inline]
    pub fn enabled_buttons(&self) -> WindowButtons {
        WindowButtons::CLOSE | WindowButtons::MINIMIZE | WindowButtons::MAXIMIZE
    }

    #[inline]
    pub fn theme(&self) -> Option<Theme> {
        Some(if kw::dark() { Theme::Dark } else { Theme::Light })
    }

    #[inline]
    pub fn has_focus(&self) -> bool {
        self.state(|s| s.focused).unwrap_or(false)
    }

    #[inline]
    pub fn set_theme(&self, _theme: Option<Theme>) {}

    pub fn set_content_protected(&self, _protected: bool) {}
}

impl Drop for Window {
    fn drop(&mut self) {
        kw::close(self.window);
        self.shared.remove_window(self.window);
    }
}
