//! Kovalen's event loop (added by Kovalen's patch).
//!
//! One thread runs it (the one that made the EventLoop). Each round:
//!
//!   NewEvents; windows opened since the last round get their first
//!   Resized and a redraw; windows closed get Destroyed; then every event
//!   Kovalen has queued; user events; redraws that are due; AboutToWait;
//!   then a wait - for an event, the control flow's time, a redraw's
//!   fallback time, or a wake-up from another thread (kovalen-window).
//!
//! Redraws are paced by the desktop: request_redraw asks Kovalen for a
//! frame callback and RedrawRequested comes with it, once per refresh of
//! the screen, so a program that redraws on every RedrawRequested draws
//! exactly as often as the screen shows (60 a second, usually) and never
//! piles up frames. A window that is covered gets no frame callbacks, so a
//! redraw also comes after FRAME_FALLBACK without one; a minimized window
//! gets it when it is shown again.
//!
//! When the desktop goes away (Kovalen's "gone": the session ended, the
//! screen was taken back), every window gets CloseRequested, the loop
//! ends, and `run` returns the error.
//!
//! Files dragged onto a window (K611): winit's HoveredFile for each path
//! when a drag enters, DroppedFile for each when it is dropped,
//! HoveredFileCancelled when it leaves. winit has no way for the program
//! to refuse a drop or to ask for a move, so every drag is answered
//! "copy" when its source allows that (the program reads the files; the
//! source keeps them) and refused otherwise - a move-only drag (to the
//! Trash, say) is never accepted by a winit program. The file chooser's
//! answers have no winit event: a program asks kovalen_window::chooser
//! itself (`take`, after AboutToWait), as for the clipboard.

use std::cell::Cell;
use std::collections::{HashMap, VecDeque};
use std::marker::PhantomData;
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::{mpsc, Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant};

use kovalen_window as kw;

use crate::error::EventLoopError;
use crate::event::{self, ElementState, InnerSizeWriter, MouseButton, StartCause};
use crate::event_loop::{self, ControlFlow, DeviceEvents};
use crate::window::{
    CustomCursor as RootCustomCursor, CustomCursorSource, Theme, WindowId as RootWindowId,
};

use super::keyboard;
use super::{DeviceId, KeyEventExtra, MonitorHandle, OsError, PlatformSpecificEventLoopAttributes, WindowId};

/// A redraw is delivered after this long even without a frame callback (a
/// covered window gets none).
const FRAME_FALLBACK: Duration = Duration::from_millis(250);
/// Kovalen events handled in one round before the queues are looked at.
const EVENTS_PER_ROUND: usize = 256;

/// What winit keeps about a window that Kovalen does not.
pub(super) struct WindowState {
    pub title: String,
    pub resizable: bool,
    pub fullscreen: bool,
    pub focused: bool,
    pub visible: bool,
    pub cursor: kw::Cursor,
    pub cursor_visible: bool,
}

#[derive(Default)]
struct Queues {
    created: VecDeque<kw::WindowId>,
    destroyed: VecDeque<kw::WindowId>,
    redraws: Vec<kw::WindowId>,
}

/// Shared by the loop and every Window (any thread).
pub(super) struct Shared {
    queues: Mutex<Queues>,
    windows: Mutex<HashMap<kw::WindowId, WindowState>>,
    /// The person's scale in per cent.
    scale: AtomicU32,
}

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    // Panics abort (panic=abort): a lock is never poisoned by one; take it
    // anyway rather than panic again.
    m.lock().unwrap_or_else(|e| e.into_inner())
}

impl Shared {
    pub(super) fn scale_factor(&self) -> f64 {
        self.scale.load(Ordering::Relaxed) as f64 / 100.0
    }

    pub(super) fn add_window(&self, window: kw::WindowId, state: WindowState) {
        lock(&self.windows).insert(window, state);
        lock(&self.queues).created.push_back(window);
        kw::wake();
    }

    pub(super) fn remove_window(&self, window: kw::WindowId) {
        lock(&self.windows).remove(&window);
        let mut q = lock(&self.queues);
        q.redraws.retain(|w| *w != window);
        q.destroyed.push_back(window);
        drop(q);
        kw::wake();
    }

    pub(super) fn with_window<R>(
        &self,
        window: kw::WindowId,
        f: impl FnOnce(&mut WindowState) -> R,
    ) -> Option<R> {
        lock(&self.windows).get_mut(&window).map(f)
    }

    pub(super) fn request_redraw(&self, window: kw::WindowId) {
        let mut q = lock(&self.queues);
        if !q.redraws.contains(&window) {
            q.redraws.push(window);
            drop(q);
            kw::wake();
        }
    }

    fn has_work(&self) -> bool {
        let q = lock(&self.queues);
        !q.created.is_empty() || !q.destroyed.is_empty() || !q.redraws.is_empty()
    }
}

/// The loop's own record of a window.
#[derive(Default)]
struct LoopWindow {
    modifiers: u32,
    buttons: u32,
    pointer: Option<(i32, i32)>,
    inside: bool,
    visible: bool,
    /// A redraw was asked for: when the frame callback was asked for.
    redraw_since: Option<Instant>,
    /// The frame came (or the window was just opened): deliver it now.
    redraw_due: bool,
    /// A drag over the window that winit was told of (HoveredFile).
    drag: Option<u32>,
}

pub struct EventLoop<T: 'static> {
    window_target: event_loop::ActiveEventLoop,
    user_events_sender: mpsc::Sender<T>,
    user_events_receiver: mpsc::Receiver<T>,
    user_events: VecDeque<T>,
    windows: HashMap<kw::WindowId, LoopWindow>,
    pending: Option<kw::Event>,
    dark: bool,
    gone: Option<kw::Error>,
}

fn element_state(down: bool) -> ElementState {
    if down {
        ElementState::Pressed
    } else {
        ElementState::Released
    }
}

const BUTTONS: [(u32, MouseButton); 5] = [
    (kw::buttons::LEFT, MouseButton::Left),
    (kw::buttons::RIGHT, MouseButton::Right),
    (kw::buttons::MIDDLE, MouseButton::Middle),
    (kw::buttons::BACK, MouseButton::Back),
    (kw::buttons::FORWARD, MouseButton::Forward),
];

impl<T: 'static> EventLoop<T> {
    pub(crate) fn new(_: &PlatformSpecificEventLoopAttributes) -> Result<Self, EventLoopError> {
        kw::init().map_err(|e| EventLoopError::Os(os_error!(OsError(e))))?;
        let (user_events_sender, user_events_receiver) = mpsc::channel();
        let shared = Arc::new(Shared {
            queues: Mutex::new(Queues::default()),
            windows: Mutex::new(HashMap::new()),
            scale: AtomicU32::new(kw::scale_percent()),
        });
        Ok(Self {
            window_target: event_loop::ActiveEventLoop {
                p: ActiveEventLoop {
                    control_flow: Cell::new(ControlFlow::default()),
                    exit: Cell::new(false),
                    shared,
                },
                _marker: PhantomData,
            },
            user_events_sender,
            user_events_receiver,
            user_events: VecDeque::new(),
            windows: HashMap::new(),
            pending: None,
            dark: kw::dark(),
            gone: None,
        })
    }

    fn shared(&self) -> &Arc<Shared> {
        &self.window_target.p.shared
    }

    /// One Kovalen event as winit's.
    fn dispatch<F>(&mut self, event: kw::Event, handler: &mut F)
    where
        F: FnMut(event::Event<T>, &event_loop::ActiveEventLoop),
    {
        let target = &self.window_target;
        let send = |handler: &mut F, window: kw::WindowId, e: event::WindowEvent| {
            handler(
                event::Event::WindowEvent { window_id: RootWindowId(WindowId::of(window)), event: e },
                target,
            )
        };
        let device_id = event::DeviceId(DeviceId);
        match event {
            kw::Event::Key(window, input) => {
                let Some(w) = self.windows.get_mut(&window) else { return };
                let pressed = input.action != kw::KeyAction::Release;
                let (physical_key, named, location) = keyboard::physical(input.key);
                let (logical_key, key_without_modifiers, text, text_with_all_modifiers) =
                    keyboard::logical(&input, named, pressed);
                let mods = input.modifiers & keyboard::MODIFIER_BITS;
                let changed = mods != w.modifiers;
                w.modifiers = mods;
                send(handler, window, event::WindowEvent::KeyboardInput {
                    device_id,
                    event: event::KeyEvent {
                        physical_key,
                        logical_key,
                        text,
                        location,
                        state: element_state(pressed),
                        repeat: input.action == kw::KeyAction::Repeat,
                        platform_specific: KeyEventExtra {
                            key_without_modifiers,
                            text_with_all_modifiers,
                        },
                    },
                    is_synthetic: false,
                });
                if changed {
                    send(handler, window, event::WindowEvent::ModifiersChanged(keyboard::modifiers(mods)));
                }
            },
            kw::Event::Pointer(window, p) => {
                let Some(size) = kw::size(window).ok() else { return };
                let Some(w) = self.windows.get_mut(&window) else { return };
                let mods = p.modifiers & keyboard::MODIFIER_BITS;
                if mods != w.modifiers {
                    w.modifiers = mods;
                    send(handler, window, event::WindowEvent::ModifiersChanged(keyboard::modifiers(mods)));
                }
                let inside =
                    p.x >= 0 && p.y >= 0 && (p.x as u32) < size.0 && (p.y as u32) < size.1;
                if inside && !w.inside {
                    w.inside = true;
                    send(handler, window, event::WindowEvent::CursorEntered { device_id });
                }
                if w.pointer != Some((p.x, p.y)) {
                    w.pointer = Some((p.x, p.y));
                    send(handler, window, event::WindowEvent::CursorMoved {
                        device_id,
                        position: (p.x as f64, p.y as f64).into(),
                    });
                }
                if p.dx != 0 || p.dy != 0 {
                    handler(
                        event::Event::DeviceEvent {
                            device_id,
                            event: event::DeviceEvent::MouseMotion {
                                delta: (p.dx as f64, p.dy as f64),
                            },
                        },
                        target,
                    );
                }
                for (bit, button) in BUTTONS {
                    // Kovalen says which changed; the state is in `buttons`.
                    // Compared with ours too, so a lost event can't leave a
                    // button "down" for ever.
                    let down = p.buttons & bit != 0;
                    if (p.changed & bit != 0) || (w.buttons & bit != 0) != down {
                        send(handler, window, event::WindowEvent::MouseInput {
                            device_id,
                            state: element_state(down),
                            button,
                        });
                    }
                }
                w.buttons = p.buttons;
                if p.wheel != 0 || p.hwheel != 0 {
                    send(handler, window, event::WindowEvent::MouseWheel {
                        device_id,
                        delta: event::MouseScrollDelta::LineDelta(p.hwheel as f32, p.wheel as f32),
                        phase: event::TouchPhase::Moved,
                    });
                }
                if !inside && w.inside && p.buttons == 0 {
                    w.inside = false;
                    send(handler, window, event::WindowEvent::CursorLeft { device_id });
                }
            },
            kw::Event::Focus(window, on) => {
                let Some(w) = self.windows.get_mut(&window) else { return };
                self.window_target.p.shared.with_window(window, |s| s.focused = on);
                let released = if on { 0 } else { w.buttons };
                let had_mods = w.modifiers != 0;
                if !on {
                    // Keys and buttons let go while elsewhere are never
                    // told: forget them now.
                    w.modifiers = 0;
                    w.buttons = 0;
                }
                send(handler, window, event::WindowEvent::Focused(on));
                if !on && had_mods {
                    send(handler, window, event::WindowEvent::ModifiersChanged(keyboard::modifiers(0)));
                }
                for (bit, button) in BUTTONS {
                    if released & bit != 0 {
                        send(handler, window, event::WindowEvent::MouseInput {
                            device_id,
                            state: ElementState::Released,
                            button,
                        });
                    }
                }
            },
            kw::Event::CloseRequested(window) => {
                if self.windows.contains_key(&window) {
                    send(handler, window, event::WindowEvent::CloseRequested);
                }
            },
            kw::Event::Resized(window, width, height) => {
                let Some(w) = self.windows.get_mut(&window) else { return };
                w.redraw_due = true; // the new buffer holds nothing yet
                send(handler, window, event::WindowEvent::Resized((width, height).into()));
            },
            kw::Event::Visible(window, on) => {
                let Some(w) = self.windows.get_mut(&window) else { return };
                w.visible = on;
                if on && w.redraw_since.is_some() {
                    w.redraw_due = true;
                }
                self.window_target.p.shared.with_window(window, |s| s.visible = on);
                send(handler, window, event::WindowEvent::Occluded(!on));
            },
            kw::Event::Frame { window, .. } => {
                if let Some(w) = self.windows.get_mut(&window) {
                    if w.redraw_since.is_some() {
                        w.redraw_due = true;
                    }
                }
            },
            kw::Event::Settings => self.settings_changed(handler),
            kw::Event::DragEnter { window, drag, actions, .. }
            | kw::Event::DragOver { window, drag, actions, .. } => {
                let Some(w) = self.windows.get_mut(&window) else { return };
                let answer = if actions & kw::DRAG_COPY != 0 { kw::DRAG_COPY } else { 0 };
                if let Err(e) = kw::drag_answer(window, drag, answer) {
                    tracing::warn!("kovalen: cannot answer a drag: {e}");
                }
                if answer == 0 || w.drag == Some(drag) {
                    return; // refused, or told already
                }
                w.drag = Some(drag);
                for path in kw::drag_paths(drag).iter().flat_map(|p| p.iter()) {
                    send(handler, window, event::WindowEvent::HoveredFile(path.clone()));
                }
            },
            kw::Event::DragLeave { window, drag } => {
                let Some(w) = self.windows.get_mut(&window) else { return };
                if w.drag == Some(drag) {
                    w.drag = None;
                    send(handler, window, event::WindowEvent::HoveredFileCancelled);
                }
            },
            kw::Event::Drop { window, drag, action, .. } => {
                let Some(w) = self.windows.get_mut(&window) else { return };
                let told = w.drag == Some(drag);
                w.drag = None;
                if action != kw::DRAG_COPY {
                    if told {
                        send(handler, window, event::WindowEvent::HoveredFileCancelled);
                    }
                    return;
                }
                for path in kw::drag_paths(drag).iter().flat_map(|p| p.iter()) {
                    send(handler, window, event::WindowEvent::DroppedFile(path.clone()));
                }
            },
            // winit has neither drag sources nor a file chooser: these
            // are for the program, through kovalen_window.
            kw::Event::DragDone { .. } | kw::Event::Chosen { .. } | kw::Event::Saved { .. } => {},
            kw::Event::Gone => {
                if self.gone.is_none() {
                    self.gone = Some(kw::Error::gone());
                }
            },
        }
    }

    /// The person's scale or look changed (Settings, or "automatic" at its hour).
    fn settings_changed<F>(&mut self, handler: &mut F)
    where
        F: FnMut(event::Event<T>, &event_loop::ActiveEventLoop),
    {
        let scale = kw::scale_percent();
        let dark = kw::dark();
        let old = self.shared().scale.swap(scale, Ordering::Relaxed);
        let ids: Vec<kw::WindowId> = self.windows.keys().copied().collect();
        if old != scale {
            for window in &ids {
                let Ok((w, h)) = kw::size(*window) else { continue };
                let size = Arc::new(Mutex::new(crate::dpi::PhysicalSize::new(w, h)));
                handler(
                    event::Event::WindowEvent {
                        window_id: RootWindowId(WindowId::of(*window)),
                        event: event::WindowEvent::ScaleFactorChanged {
                            scale_factor: scale as f64 / 100.0,
                            inner_size_writer: InnerSizeWriter::new(Arc::downgrade(&size)),
                        },
                    },
                    &self.window_target,
                );
                let wanted = *lock(&size);
                if (wanted.width, wanted.height) != (w, h) {
                    if let Err(e) = kw::set_size(*window, wanted.width, wanted.height) {
                        tracing::warn!("kovalen: new size refused: {e}");
                    }
                }
            }
        }
        if dark != self.dark {
            self.dark = dark;
            let theme = if dark { Theme::Dark } else { Theme::Light };
            for window in ids {
                handler(
                    event::Event::WindowEvent {
                        window_id: RootWindowId(WindowId::of(window)),
                        event: event::WindowEvent::ThemeChanged(theme),
                    },
                    &self.window_target,
                );
            }
        }
    }

    /// Windows opened and closed since the last round.
    fn take_window_changes<F>(&mut self, handler: &mut F)
    where
        F: FnMut(event::Event<T>, &event_loop::ActiveEventLoop),
    {
        loop {
            let created = lock(&self.shared().queues).created.pop_front();
            let Some(window) = created else { break };
            // Closed again before the loop saw it: nothing to tell.
            let Ok(size) = kw::size(window) else { continue };
            self.windows.insert(window, LoopWindow {
                visible: true,
                redraw_due: true, // the first picture
                ..LoopWindow::default()
            });
            handler(
                event::Event::WindowEvent {
                    window_id: RootWindowId(WindowId::of(window)),
                    event: event::WindowEvent::Resized(size.into()),
                },
                &self.window_target,
            );
        }
        loop {
            let destroyed = lock(&self.shared().queues).destroyed.pop_front();
            let Some(window) = destroyed else { break };
            self.windows.remove(&window);
            handler(
                event::Event::WindowEvent {
                    window_id: RootWindowId(WindowId::of(window)),
                    event: event::WindowEvent::Destroyed,
                },
                &self.window_target,
            );
        }
    }

    /// Redraws asked for: ask Kovalen for a frame callback, and deliver
    /// those whose frame came (or whose fallback time passed).
    fn redraws<F>(&mut self, handler: &mut F)
    where
        F: FnMut(event::Event<T>, &event_loop::ActiveEventLoop),
    {
        let asked = std::mem::take(&mut lock(&self.shared().queues).redraws);
        let now = Instant::now();
        for window in asked {
            let Some(w) = self.windows.get_mut(&window) else { continue };
            if w.redraw_since.is_none() {
                w.redraw_since = Some(now);
                if !w.redraw_due {
                    if let Err(e) = kw::request_frame(window) {
                        // No frame will come: deliver it at once instead.
                        tracing::warn!("kovalen: frame callback refused: {e}");
                        w.redraw_due = true;
                    }
                }
            }
        }
        let due: Vec<kw::WindowId> = self
            .windows
            .iter_mut()
            .filter_map(|(id, w)| {
                let late = w.visible
                    && w.redraw_since.is_some_and(|since| now.duration_since(since) >= FRAME_FALLBACK);
                let now_due = w.redraw_due || late;
                if now_due {
                    w.redraw_due = false;
                    w.redraw_since = None;
                }
                now_due.then_some(*id)
            })
            .collect();
        for window in due {
            handler(
                event::Event::WindowEvent {
                    window_id: RootWindowId(WindowId::of(window)),
                    event: event::WindowEvent::RedrawRequested,
                },
                &self.window_target,
            );
        }
    }

    /// The earliest redraw fallback.
    fn redraw_deadline(&self) -> Option<Instant> {
        self.windows
            .values()
            .filter(|w| w.visible)
            .filter_map(|w| w.redraw_since.map(|since| since + FRAME_FALLBACK))
            .min()
    }

    fn user_events_waiting(&mut self) -> bool {
        while let Ok(event) = self.user_events_receiver.try_recv() {
            self.user_events.push_back(event);
        }
        !self.user_events.is_empty()
    }

    fn work_waiting(&mut self) -> bool {
        self.shared().has_work()
            || self.user_events_waiting()
            || self.windows.values().any(|w| w.redraw_due)
    }

    pub fn run<F>(mut self, mut handler: F) -> Result<(), EventLoopError>
    where
        F: FnMut(event::Event<T>, &event_loop::ActiveEventLoop),
    {
        let mut start_cause = StartCause::Init;
        loop {
            handler(event::Event::NewEvents(start_cause), &self.window_target);
            if start_cause == StartCause::Init {
                handler(event::Event::Resumed, &self.window_target);
            }
            self.take_window_changes(&mut handler);

            // The event the wait ended with, then what else is queued.
            if let Some(event) = self.pending.take() {
                self.dispatch(event, &mut handler);
            }
            for _ in 0..EVENTS_PER_ROUND {
                if self.gone.is_some() {
                    break;
                }
                match kw::wait(Some(Duration::ZERO)) {
                    Ok(kw::Wait::Event(event)) => self.dispatch(event, &mut handler),
                    Ok(kw::Wait::Timeout) => break,
                    Ok(kw::Wait::Woken) => continue,
                    Err(e) => self.gone = Some(e),
                }
            }

            while let Some(event) = {
                self.user_events_waiting();
                self.user_events.pop_front()
            } {
                handler(event::Event::UserEvent(event), &self.window_target);
            }
            // A window opened or closed by the handlers above.
            self.take_window_changes(&mut handler);
            self.redraws(&mut handler);

            if self.gone.is_some() {
                // Nothing will work any more: ask every window to close,
                // then end the loop.
                let ids: Vec<kw::WindowId> = self.windows.keys().copied().collect();
                for window in ids {
                    handler(
                        event::Event::WindowEvent {
                            window_id: RootWindowId(WindowId::of(window)),
                            event: event::WindowEvent::CloseRequested,
                        },
                        &self.window_target,
                    );
                }
                self.window_target.p.exit();
            }

            handler(event::Event::AboutToWait, &self.window_target);
            if self.window_target.p.exiting() {
                break;
            }

            let requested_resume = match self.window_target.p.control_flow() {
                ControlFlow::Poll => {
                    start_cause = StartCause::Poll;
                    continue;
                },
                ControlFlow::Wait => None,
                ControlFlow::WaitUntil(instant) => Some(instant),
            };
            let start = Instant::now();
            start_cause = self.wait(start, requested_resume);
        }

        handler(event::Event::LoopExiting, &self.window_target);
        match self.gone.take() {
            Some(e) => Err(EventLoopError::Os(os_error!(OsError(e)))),
            None => Ok(()),
        }
    }

    /// Wait for the next round: an event, the time asked for, a redraw's
    /// fallback, or work from another thread.
    fn wait(&mut self, start: Instant, requested_resume: Option<Instant>) -> StartCause {
        loop {
            if self.work_waiting() {
                return StartCause::WaitCancelled { start, requested_resume };
            }
            let now = Instant::now();
            if let Some(resume) = requested_resume {
                if now >= resume {
                    return StartCause::ResumeTimeReached { start, requested_resume: resume };
                }
            }
            let redraw = self.redraw_deadline();
            if redraw.is_some_and(|at| now >= at) {
                return StartCause::WaitCancelled { start, requested_resume };
            }
            let until = match (requested_resume, redraw) {
                (Some(a), Some(b)) => Some(a.min(b)),
                (a, b) => a.or(b),
            };
            match kw::wait(until.map(|at| at.saturating_duration_since(now))) {
                Ok(kw::Wait::Event(event)) => {
                    self.pending = Some(event);
                    return StartCause::WaitCancelled { start, requested_resume };
                },
                // The time, or another thread: look again at the top.
                Ok(kw::Wait::Timeout) | Ok(kw::Wait::Woken) => continue,
                Err(e) => {
                    self.gone = Some(e);
                    return StartCause::WaitCancelled { start, requested_resume };
                },
            }
        }
    }

    pub fn window_target(&self) -> &event_loop::ActiveEventLoop {
        &self.window_target
    }

    pub fn create_proxy(&self) -> EventLoopProxy<T> {
        EventLoopProxy { user_events_sender: self.user_events_sender.clone() }
    }
}

pub struct EventLoopProxy<T: 'static> {
    user_events_sender: mpsc::Sender<T>,
}

impl<T> EventLoopProxy<T> {
    pub fn send_event(&self, event: T) -> Result<(), event_loop::EventLoopClosed<T>> {
        self.user_events_sender
            .send(event)
            .map_err(|mpsc::SendError(x)| event_loop::EventLoopClosed(x))?;
        kw::wake();
        Ok(())
    }
}

impl<T> Clone for EventLoopProxy<T> {
    fn clone(&self) -> Self {
        Self { user_events_sender: self.user_events_sender.clone() }
    }
}

impl<T> Unpin for EventLoopProxy<T> {}

pub struct ActiveEventLoop {
    control_flow: Cell<ControlFlow>,
    exit: Cell<bool>,
    pub(super) shared: Arc<Shared>,
}

impl ActiveEventLoop {
    pub fn create_custom_cursor(&self, source: CustomCursorSource) -> RootCustomCursor {
        let _ = source.inner;
        RootCustomCursor { inner: super::PlatformCustomCursor }
    }

    pub fn primary_monitor(&self) -> Option<MonitorHandle> {
        Some(MonitorHandle)
    }

    pub fn available_monitors(&self) -> VecDeque<MonitorHandle> {
        VecDeque::from([MonitorHandle])
    }

    #[inline]
    pub fn listen_device_events(&self, _allowed: DeviceEvents) {}

    #[inline]
    pub fn system_theme(&self) -> Option<Theme> {
        Some(if kw::dark() { Theme::Dark } else { Theme::Light })
    }

    #[cfg(feature = "rwh_06")]
    #[inline]
    pub fn raw_display_handle_rwh_06(
        &self,
    ) -> Result<rwh_06::RawDisplayHandle, rwh_06::HandleError> {
        Ok(rwh_06::RawDisplayHandle::Kovalen(rwh_06::KovalenDisplayHandle::new()))
    }

    pub fn set_control_flow(&self, control_flow: ControlFlow) {
        self.control_flow.set(control_flow)
    }

    pub fn control_flow(&self) -> ControlFlow {
        self.control_flow.get()
    }

    pub(crate) fn exit(&self) {
        self.exit.set(true);
    }

    pub(crate) fn exiting(&self) -> bool {
        self.exit.get()
    }

    pub(crate) fn owned_display_handle(&self) -> OwnedDisplayHandle {
        OwnedDisplayHandle
    }
}

#[derive(Clone)]
pub(crate) struct OwnedDisplayHandle;

impl OwnedDisplayHandle {
    #[cfg(feature = "rwh_06")]
    #[inline]
    pub fn raw_display_handle_rwh_06(
        &self,
    ) -> Result<rwh_06::RawDisplayHandle, rwh_06::HandleError> {
        Ok(rwh_06::KovalenDisplayHandle::new().into())
    }
}
