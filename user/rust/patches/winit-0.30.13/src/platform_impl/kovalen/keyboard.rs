//! Kovalen's keys as winit's (added by Kovalen's patch).
//!
//! Kovalen names a key by its place on a US keyboard (abi/input.h), as
//! winit's `KeyCode` does, so the physical key maps one to one. The
//! logical key is the character the key typed in the person's layout
//! (Kovalen works it out, dead keys included) or, for keys that type
//! nothing, winit's named key.

use kovalen_window::{modifiers as kmod, Key as K, KeyInput};
use smol_str::SmolStr;

use crate::keyboard::{
    Key, KeyCode, KeyLocation, ModifiersKeys, ModifiersState, NamedKey, NativeKey, NativeKeyCode,
    PhysicalKey,
};

/// The physical key, its named key if it has one, and where it is.
pub(super) fn physical(key: K) -> (PhysicalKey, Option<NamedKey>, KeyLocation) {
    use KeyLocation::{Left, Numpad, Right, Standard};
    let (code, named, location) = match key {
        K::A => (KeyCode::KeyA, None, Standard),
        K::B => (KeyCode::KeyB, None, Standard),
        K::C => (KeyCode::KeyC, None, Standard),
        K::D => (KeyCode::KeyD, None, Standard),
        K::E => (KeyCode::KeyE, None, Standard),
        K::F => (KeyCode::KeyF, None, Standard),
        K::G => (KeyCode::KeyG, None, Standard),
        K::H => (KeyCode::KeyH, None, Standard),
        K::I => (KeyCode::KeyI, None, Standard),
        K::J => (KeyCode::KeyJ, None, Standard),
        K::K => (KeyCode::KeyK, None, Standard),
        K::L => (KeyCode::KeyL, None, Standard),
        K::M => (KeyCode::KeyM, None, Standard),
        K::N => (KeyCode::KeyN, None, Standard),
        K::O => (KeyCode::KeyO, None, Standard),
        K::P => (KeyCode::KeyP, None, Standard),
        K::Q => (KeyCode::KeyQ, None, Standard),
        K::R => (KeyCode::KeyR, None, Standard),
        K::S => (KeyCode::KeyS, None, Standard),
        K::T => (KeyCode::KeyT, None, Standard),
        K::U => (KeyCode::KeyU, None, Standard),
        K::V => (KeyCode::KeyV, None, Standard),
        K::W => (KeyCode::KeyW, None, Standard),
        K::X => (KeyCode::KeyX, None, Standard),
        K::Y => (KeyCode::KeyY, None, Standard),
        K::Z => (KeyCode::KeyZ, None, Standard),
        K::Digit1 => (KeyCode::Digit1, None, Standard),
        K::Digit2 => (KeyCode::Digit2, None, Standard),
        K::Digit3 => (KeyCode::Digit3, None, Standard),
        K::Digit4 => (KeyCode::Digit4, None, Standard),
        K::Digit5 => (KeyCode::Digit5, None, Standard),
        K::Digit6 => (KeyCode::Digit6, None, Standard),
        K::Digit7 => (KeyCode::Digit7, None, Standard),
        K::Digit8 => (KeyCode::Digit8, None, Standard),
        K::Digit9 => (KeyCode::Digit9, None, Standard),
        K::Digit0 => (KeyCode::Digit0, None, Standard),
        K::Enter => (KeyCode::Enter, Some(NamedKey::Enter), Standard),
        K::Escape => (KeyCode::Escape, Some(NamedKey::Escape), Standard),
        K::Backspace => (KeyCode::Backspace, Some(NamedKey::Backspace), Standard),
        K::Tab => (KeyCode::Tab, Some(NamedKey::Tab), Standard),
        K::Space => (KeyCode::Space, Some(NamedKey::Space), Standard),
        K::Minus => (KeyCode::Minus, None, Standard),
        K::Equal => (KeyCode::Equal, None, Standard),
        K::LeftBracket => (KeyCode::BracketLeft, None, Standard),
        K::RightBracket => (KeyCode::BracketRight, None, Standard),
        K::Backslash => (KeyCode::Backslash, None, Standard),
        K::Semicolon => (KeyCode::Semicolon, None, Standard),
        K::Apostrophe => (KeyCode::Quote, None, Standard),
        K::Grave => (KeyCode::Backquote, None, Standard),
        K::Comma => (KeyCode::Comma, None, Standard),
        K::Period => (KeyCode::Period, None, Standard),
        K::Slash => (KeyCode::Slash, None, Standard),
        K::Iso102nd => (KeyCode::IntlBackslash, None, Standard),
        K::CapsLock => (KeyCode::CapsLock, Some(NamedKey::CapsLock), Standard),
        K::F1 => (KeyCode::F1, Some(NamedKey::F1), Standard),
        K::F2 => (KeyCode::F2, Some(NamedKey::F2), Standard),
        K::F3 => (KeyCode::F3, Some(NamedKey::F3), Standard),
        K::F4 => (KeyCode::F4, Some(NamedKey::F4), Standard),
        K::F5 => (KeyCode::F5, Some(NamedKey::F5), Standard),
        K::F6 => (KeyCode::F6, Some(NamedKey::F6), Standard),
        K::F7 => (KeyCode::F7, Some(NamedKey::F7), Standard),
        K::F8 => (KeyCode::F8, Some(NamedKey::F8), Standard),
        K::F9 => (KeyCode::F9, Some(NamedKey::F9), Standard),
        K::F10 => (KeyCode::F10, Some(NamedKey::F10), Standard),
        K::F11 => (KeyCode::F11, Some(NamedKey::F11), Standard),
        K::F12 => (KeyCode::F12, Some(NamedKey::F12), Standard),
        K::PrintScreen => (KeyCode::PrintScreen, Some(NamedKey::PrintScreen), Standard),
        K::ScrollLock => (KeyCode::ScrollLock, Some(NamedKey::ScrollLock), Standard),
        K::Pause => (KeyCode::Pause, Some(NamedKey::Pause), Standard),
        K::Insert => (KeyCode::Insert, Some(NamedKey::Insert), Standard),
        K::Home => (KeyCode::Home, Some(NamedKey::Home), Standard),
        K::PageUp => (KeyCode::PageUp, Some(NamedKey::PageUp), Standard),
        K::Delete => (KeyCode::Delete, Some(NamedKey::Delete), Standard),
        K::End => (KeyCode::End, Some(NamedKey::End), Standard),
        K::PageDown => (KeyCode::PageDown, Some(NamedKey::PageDown), Standard),
        K::Right => (KeyCode::ArrowRight, Some(NamedKey::ArrowRight), Standard),
        K::Left => (KeyCode::ArrowLeft, Some(NamedKey::ArrowLeft), Standard),
        K::Down => (KeyCode::ArrowDown, Some(NamedKey::ArrowDown), Standard),
        K::Up => (KeyCode::ArrowUp, Some(NamedKey::ArrowUp), Standard),
        K::NumLock => (KeyCode::NumLock, Some(NamedKey::NumLock), Numpad),
        K::KpSlash => (KeyCode::NumpadDivide, None, Numpad),
        K::KpStar => (KeyCode::NumpadMultiply, None, Numpad),
        K::KpMinus => (KeyCode::NumpadSubtract, None, Numpad),
        K::KpPlus => (KeyCode::NumpadAdd, None, Numpad),
        K::KpEnter => (KeyCode::NumpadEnter, Some(NamedKey::Enter), Numpad),
        K::Kp1 => (KeyCode::Numpad1, None, Numpad),
        K::Kp2 => (KeyCode::Numpad2, None, Numpad),
        K::Kp3 => (KeyCode::Numpad3, None, Numpad),
        K::Kp4 => (KeyCode::Numpad4, None, Numpad),
        K::Kp5 => (KeyCode::Numpad5, None, Numpad),
        K::Kp6 => (KeyCode::Numpad6, None, Numpad),
        K::Kp7 => (KeyCode::Numpad7, None, Numpad),
        K::Kp8 => (KeyCode::Numpad8, None, Numpad),
        K::Kp9 => (KeyCode::Numpad9, None, Numpad),
        K::Kp0 => (KeyCode::Numpad0, None, Numpad),
        K::KpPeriod => (KeyCode::NumpadDecimal, None, Numpad),
        K::Menu => (KeyCode::ContextMenu, Some(NamedKey::ContextMenu), Standard),
        K::LeftCtrl => (KeyCode::ControlLeft, Some(NamedKey::Control), Left),
        K::LeftShift => (KeyCode::ShiftLeft, Some(NamedKey::Shift), Left),
        K::LeftAlt => (KeyCode::AltLeft, Some(NamedKey::Alt), Left),
        K::LeftSuper => (KeyCode::SuperLeft, Some(NamedKey::Super), Left),
        K::RightCtrl => (KeyCode::ControlRight, Some(NamedKey::Control), Right),
        K::RightShift => (KeyCode::ShiftRight, Some(NamedKey::Shift), Right),
        // AltGr on most European layouts; Alt on a US one. Kovalen does not
        // say which the layout means, so it is the plain right Alt.
        K::RightAlt => (KeyCode::AltRight, Some(NamedKey::Alt), Right),
        K::RightSuper => (KeyCode::SuperRight, Some(NamedKey::Super), Right),
        K::None | K::Unknown(_) => {
            return (PhysicalKey::Unidentified(NativeKeyCode::Unidentified), None, Standard);
        },
    };
    (PhysicalKey::Code(code), named, location)
}

/// The logical key, the key without modifiers, the text typed, and the
/// text with Ctrl applied too (winit's `KeyEventExtra`).
pub(super) fn logical(
    input: &KeyInput,
    named: Option<NamedKey>,
    pressed: bool,
) -> (Key, Key, Option<SmolStr>, Option<SmolStr>) {
    if let Some(named) = named {
        // Enter, Tab, Space ... type text too; winit gives it in `text`.
        let text = match named {
            NamedKey::Enter => Some("\r"),
            NamedKey::Tab => Some("\t"),
            NamedKey::Space => Some(" "),
            NamedKey::Backspace => Some("\u{8}"),
            NamedKey::Escape => Some("\u{1b}"),
            _ => None,
        }
        .filter(|_| pressed)
        .map(SmolStr::new);
        return (Key::Named(named), Key::Named(named), text.clone(), text);
    }
    let Some(c) = input.text else {
        let unidentified = Key::Unidentified(NativeKey::Unidentified);
        return (unidentified.clone(), unidentified, None, None);
    };
    let mut text = String::new();
    if let Some(accent) = input.accent {
        text.push(accent); // a dead key's accent that did not combine
    }
    text.push(c);
    let logical = Key::Character(SmolStr::new(&text));
    let without = Key::Character(SmolStr::from_iter(c.to_lowercase()));
    if !pressed {
        return (logical, without, None, None);
    }
    // With Ctrl, Kovalen gives the plain character ('c' for Ctrl+C); the
    // text "with all modifiers" is then the control character, as on X11.
    let all = if input.modifiers & kmod::CTRL != 0 && c.is_ascii_alphabetic() {
        SmolStr::new(((c.to_ascii_lowercase() as u8 - b'a' + 1) as char).to_string())
    } else {
        SmolStr::new(&text)
    };
    (logical, without, Some(SmolStr::new(&text)), Some(all))
}

/// Kovalen's MOD_* bits as winit's modifiers.
pub(super) fn modifiers(bits: u32) -> crate::event::Modifiers {
    let mut state = ModifiersState::empty();
    let mut keys = ModifiersKeys::empty();
    state.set(ModifiersState::SHIFT, bits & kmod::SHIFT != 0);
    state.set(ModifiersState::CONTROL, bits & kmod::CTRL != 0);
    state.set(ModifiersState::ALT, bits & kmod::ALT != 0);
    state.set(ModifiersState::SUPER, bits & kmod::SUPER != 0);
    keys.set(ModifiersKeys::LSHIFT, bits & kmod::LEFT_SHIFT != 0);
    keys.set(ModifiersKeys::RSHIFT, bits & kmod::RIGHT_SHIFT != 0);
    keys.set(ModifiersKeys::LCONTROL, bits & kmod::LEFT_CTRL != 0);
    keys.set(ModifiersKeys::RCONTROL, bits & kmod::RIGHT_CTRL != 0);
    keys.set(ModifiersKeys::LALT, bits & kmod::LEFT_ALT != 0);
    keys.set(ModifiersKeys::RALT, bits & kmod::RIGHT_ALT != 0);
    keys.set(ModifiersKeys::LSUPER, bits & kmod::LEFT_SUPER != 0);
    keys.set(ModifiersKeys::RSUPER, bits & kmod::RIGHT_SUPER != 0);
    crate::event::Modifiers { state, pressed_mods: keys }
}

/// The bits of MOD_* that winit reports (the locks are not modifiers).
pub(super) const MODIFIER_BITS: u32 = kmod::SHIFT | kmod::CTRL | kmod::ALT | kmod::SUPER;
