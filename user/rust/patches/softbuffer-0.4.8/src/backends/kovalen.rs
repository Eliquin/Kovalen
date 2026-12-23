//! Kovalen (added by Kovalen's patch: user/rust/patches/ in the Kovalen
//! repository; docs/RUST.md section 8).
//!
//! The program draws into a buffer of its own, kept here between frames;
//! `present` copies it into the window through kovalen-window - only the
//! damaged rectangles with `present_with_damage` - and the desktop shows
//! it (paced: when the desktop is ready for it). The window's own memory
//! is never lent out, because Kovalen replaces it when the window is
//! resized. The buffer is kept, so after the first present `age` is 1:
//! a program may redraw only what changed.
//!
//! A buffer smaller than the window leaves the rest of the window as it
//! was; a bigger one is cut to the window (as on Orbital).

use std::marker::PhantomData;
use std::num::NonZeroU32;

use kovalen_window as kw;
use raw_window_handle::{HasDisplayHandle, HasWindowHandle, RawWindowHandle};

use crate::backend_interface::*;
use crate::error::InitError;
use crate::{Rect, SoftBufferError};

fn platform_error(e: kw::Error) -> SoftBufferError {
    SoftBufferError::PlatformError(Some(e.to_string()), Some(Box::new(e)))
}

#[derive(Debug)]
pub struct KovalenImpl<D, W> {
    window: kw::WindowId,
    width: u32,
    height: u32,
    /// width * height pixels, 0x00RRGGBB (empty until the first resize).
    pixels: Vec<u32>,
    /// The buffer was presented since its last resize (its age is 1).
    presented: bool,
    window_handle: W,
    _display: PhantomData<D>,
}

impl<D: HasDisplayHandle, W: HasWindowHandle> SurfaceInterface<D, W> for KovalenImpl<D, W> {
    type Context = D;
    type Buffer<'a>
        = BufferImpl<'a, D, W>
    where
        Self: 'a;

    fn new(window: W, _display: &D) -> Result<Self, InitError<W>> {
        let raw = window.window_handle()?.as_raw();
        let RawWindowHandle::Kovalen(handle) = raw else {
            return Err(InitError::Unsupported(window));
        };
        let Some(number) = kw::WindowId::from_raw(handle.window.get()) else {
            return Err(InitError::Unsupported(window));
        };
        Ok(Self {
            window: number,
            width: 0,
            height: 0,
            pixels: Vec::new(),
            presented: false,
            window_handle: window,
            _display: PhantomData,
        })
    }

    #[inline]
    fn window(&self) -> &W {
        &self.window_handle
    }

    fn resize(&mut self, width: NonZeroU32, height: NonZeroU32) -> Result<(), SoftBufferError> {
        let (w, h) = (width.get(), height.get());
        if w > kw::MAX_SIDE || h > kw::MAX_SIDE {
            return Err(SoftBufferError::SizeOutOfRange { width, height });
        }
        if w != self.width || h != self.height {
            let count = w as usize * h as usize;
            let mut pixels = Vec::new();
            pixels.try_reserve_exact(count).map_err(|_| {
                SoftBufferError::PlatformError(Some(format!("no memory for a {w}x{h} buffer")), None)
            })?;
            pixels.resize(count, 0);
            self.pixels = pixels;
            self.width = w;
            self.height = h;
            self.presented = false;
        }
        Ok(())
    }

    fn buffer_mut(&mut self) -> Result<BufferImpl<'_, D, W>, SoftBufferError> {
        if self.width == 0 || self.height == 0 {
            return Err(SoftBufferError::PlatformError(
                Some("Surface::resize must be called before Surface::buffer_mut".into()),
                None,
            ));
        }
        Ok(BufferImpl { imp: self })
    }

    fn fetch(&mut self) -> Result<Vec<u32>, SoftBufferError> {
        // What was last shown is our own buffer (the window may also show
        // a part the buffer did not cover; that part is not ours).
        if !self.presented {
            return Err(SoftBufferError::PlatformError(Some("nothing presented yet".into()), None));
        }
        Ok(self.pixels.clone())
    }
}

#[derive(Debug)]
pub struct BufferImpl<'a, D, W> {
    imp: &'a mut KovalenImpl<D, W>,
}

impl<D: HasDisplayHandle, W: HasWindowHandle> BufferInterface for BufferImpl<'_, D, W> {
    fn width(&self) -> NonZeroU32 {
        NonZeroU32::new(self.imp.width).expect("buffer_mut checked the size")
    }

    fn height(&self) -> NonZeroU32 {
        NonZeroU32::new(self.imp.height).expect("buffer_mut checked the size")
    }

    #[inline]
    fn pixels(&self) -> &[u32] {
        &self.imp.pixels
    }

    #[inline]
    fn pixels_mut(&mut self) -> &mut [u32] {
        &mut self.imp.pixels
    }

    fn age(&self) -> u8 {
        if self.imp.presented {
            1
        } else {
            0
        }
    }

    fn present(self) -> Result<(), SoftBufferError> {
        let imp = self.imp;
        kw::present(imp.window, &imp.pixels, imp.width, imp.height, None).map_err(platform_error)?;
        imp.presented = true;
        Ok(())
    }

    fn present_with_damage(self, damage: &[Rect]) -> Result<(), SoftBufferError> {
        let imp = self.imp;
        let mut rects = Vec::with_capacity(damage.len());
        for r in damage {
            // softbuffer's rule: damage outside the buffer is an error.
            let fits = r.x.checked_add(r.width.get()).is_some_and(|right| right <= imp.width)
                && r.y.checked_add(r.height.get()).is_some_and(|bottom| bottom <= imp.height);
            if !fits {
                return Err(SoftBufferError::DamageOutOfRange { rect: *r });
            }
            rects.push(kw::Rect {
                x: r.x as i32,
                y: r.y as i32,
                width: r.width.get(),
                height: r.height.get(),
            });
        }
        // The first present after a resize shows all of it: the window held
        // nothing of this buffer yet.
        let changed = if imp.presented { Some(rects.as_slice()) } else { None };
        kw::present(imp.window, &imp.pixels, imp.width, imp.height, changed).map_err(platform_error)?;
        imp.presented = true;
        Ok(())
    }
}
