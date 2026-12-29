//! The terminal, drawn with ratatui. ui.c decides what is shown; this file only knows how to put it there.
//! One frame: scr_begin, any number of the drawing calls, scr_end. Everything is cut to the window.
use std::cell::RefCell;
use std::collections::VecDeque;
use std::ffi::{c_char, c_int, c_uint, CStr};
use std::io::{stdout, Stdout, Write};
use std::mem::ManuallyDrop;
use std::time::Duration;

use ratatui::backend::CrosstermBackend;
use ratatui::buffer::{Buffer, CellWidth};
use ratatui::crossterm::event::{self, Event, KeyCode, KeyModifiers, MouseButton, MouseEventKind};
use ratatui::crossterm::{cursor, execute, terminal as tty};
use ratatui::layout::{Alignment, Rect};
use ratatui::style::{Color, Modifier, Style};
use ratatui::text::Line;
use ratatui::widgets::{Block, BorderType, Clear, Scrollbar, ScrollbarOrientation, ScrollbarState, StatefulWidget, Widget};
use ratatui::Terminal;

struct Screen {
    /// never dropped: that prints an error when the terminal has been closed, and a failing print is a panic
    term: ManuallyDrop<Terminal<CrosstermBackend<Stdout>>>,
    buf: Buffer,
    cursor: Option<(u16, u16)>,
    keys: VecDeque<c_int>,
    mouse: (c_int, c_int),
}

thread_local!(static SCREEN: RefCell<Option<Screen>> = const { RefCell::new(None) });

/// Runs f on the open screen. Before scr_open there is none, and nothing happens.
fn with<R: Default>(f: impl FnOnce(&mut Screen) -> R) -> R {
    SCREEN.with_borrow_mut(|s| s.as_mut().map(f).unwrap_or_default())
}

/// the ink of screen.h: a colour of the terminal's theme and some of its styles
fn style(ink: c_uint) -> Style {
    let mut s = Style::reset();     // what was there before must not shine through
    match ink & 15 {
        2 => s = s.fg(Color::Green),
        3 => s = s.fg(Color::Yellow),
        5 => s = s.fg(Color::Magenta),
        6 => s = s.fg(Color::Cyan),
        _ => {}
    }
    for (bit, m) in [(16, Modifier::BOLD), (32, Modifier::DIM), (64, Modifier::REVERSED), (128, Modifier::UNDERLINED)] {
        if ink & bit != 0 {
            s = s.add_modifier(m);
        }
    }
    s
}

/// # Safety: s points to n readable bytes, or is null
unsafe fn text<'a>(s: *const c_char, n: usize) -> std::borrow::Cow<'a, str> {
    if s.is_null() {
        return "".into();
    }
    String::from_utf8_lossy(unsafe { std::slice::from_raw_parts(s.cast(), n) })
}

fn rect(y: c_int, x: c_int, h: c_int, w: c_int, buf: &Buffer) -> Rect {
    let (x0, y0) = (x.clamp(0, u16::MAX.into()), y.clamp(0, u16::MAX.into()));
    let (x1, y1) = (x.saturating_add(w).clamp(x0, u16::MAX.into()), y.saturating_add(h).clamp(y0, u16::MAX.into()));
    Rect::new(x0 as u16, y0 as u16, (x1 - x0) as u16, (y1 - y0) as u16).intersection(buf.area)
}

fn enter() -> std::io::Result<()> {
    tty::enable_raw_mode()?;
    execute!(stdout(), tty::EnterAlternateScreen, cursor::Hide)?;
    // clicks and the wheel only: crossterm's own switch also reports every movement
    stdout().write_all(b"\x1b[?1000h\x1b[?1006h")?;
    stdout().flush()
}

fn restore() {
    let _ = stdout().write_all(b"\x1b[?1006l\x1b[?1000l");
    let _ = execute!(stdout(), tty::LeaveAlternateScreen, cursor::Show);
    let _ = tty::disable_raw_mode();
}

#[unsafe(no_mangle)]
pub extern "C" fn scr_open() -> bool {
    let hook = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |p| {
        restore();
        hook(p);
    }));
    let Ok(term) = enter().and_then(|()| Terminal::new(CrosstermBackend::new(stdout()))) else {
        restore();
        return false;
    };
    SCREEN.set(Some(Screen { term: ManuallyDrop::new(term), buf: Buffer::default(), cursor: None, keys: VecDeque::new(), mouse: (0, 0) }));
    true
}

/// Gives the terminal to somebody else, such as the editor.
#[unsafe(no_mangle)]
pub extern "C" fn scr_leave() {
    restore();
}

/// Takes it back and shows the last frame again.
#[unsafe(no_mangle)]
pub extern "C" fn scr_back() {
    let _ = enter();
    scr_redraw();
}

#[unsafe(no_mangle)]
pub extern "C" fn scr_redraw() {
    with(|s| {
        // forgets the last picture, so that all of the next one is drawn. Terminal::clear would first ask the terminal
        // where the cursor is, and wait for an answer
        let _ = execute!(stdout(), tty::Clear(tty::ClearType::All));
        s.term.swap_buffers();
    });
    scr_end();
}

#[unsafe(no_mangle)]
pub extern "C" fn scr_begin(lines: &mut c_int, cols: &mut c_int) {
    with(|s| {
        let size = s.term.size().unwrap_or_default();
        s.buf.resize(Rect::new(0, 0, size.width, size.height));
        s.buf.reset();
        s.cursor = None;
        (*lines, *cols) = (size.height.into(), size.width.into());
    });
}

#[unsafe(no_mangle)]
pub extern "C" fn scr_end() {
    with(|s| {
        let (buf, cursor) = (&s.buf, s.cursor);
        let _ = s.term.draw(|f| {
            if f.area() == buf.area {   // else the window has just changed: the next frame fits again
                f.buffer_mut().clone_from(buf);
                if let Some(at) = cursor {
                    f.set_cursor_position(at);
                }
            }
        });
    });
}

/// Writes at most w columns and returns how many it used.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn scr_text(y: c_int, x: c_int, w: c_int, s: *const c_char, n: usize, ink: c_uint) -> c_int {
    let t = unsafe { text(s, n) };
    with(|s| {
        let r = rect(y, x, 1, w, &s.buf);
        if r.is_empty() || x < 0 {
            return 0;
        }
        (s.buf.set_stringn(r.x, r.y, t, r.width.into(), style(ink)).0 - r.x).into()
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn scr_width(s: *const c_char, n: usize) -> c_int {
    unsafe { text(s, n) }.as_ref().cell_width().into()
}

#[unsafe(no_mangle)]
pub extern "C" fn scr_fill(y: c_int, x: c_int, h: c_int, w: c_int, ink: c_uint) {
    with(|s| {
        let r = rect(y, x, h, w, &s.buf);
        Clear.render(r, &mut s.buf);
        s.buf.set_style(r, style(ink));
    });
}

/// A frame with a name at the left and a remark at the right of its upper edge.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn scr_box(y: c_int, x: c_int, h: c_int, w: c_int, name: *const c_char, note: *const c_char, ink: c_uint) {
    let get = |p: *const c_char| if p.is_null() { "".into() } else { unsafe { CStr::from_ptr(p) }.to_string_lossy() };
    let (name, note) = (get(name), get(note));
    with(|s| {
        let r = rect(y, x, h, w, &s.buf);
        let mut b = Block::bordered().border_type(BorderType::Rounded).border_style(style(ink));
        if !name.is_empty() {
            b = b.title_top(Line::styled(format!(" {name} "), Style::new().add_modifier(Modifier::BOLD)));
        }
        if !note.is_empty() && usize::from(name.as_ref().cell_width() + note.as_ref().cell_width()) + 8 < r.width.into() {
            b = b.title_top(Line::styled(format!(" {note} "), style(32)).alignment(Alignment::Right));
        }
        Clear.render(r, &mut s.buf);
        b.render(r, &mut s.buf);
    });
}

/// What is there already steps back, for a question in front of it.
#[unsafe(no_mangle)]
pub extern "C" fn scr_shade() {
    with(|s| {
        for c in &mut s.buf.content {
            c.modifier = (c.modifier - Modifier::BOLD - Modifier::REVERSED) | Modifier::DIM;
            c.fg = Color::Reset;
        }
    });
}

/// Where in something long we are, on the edge of its frame. Nothing when all of it is in sight.
#[unsafe(no_mangle)]
pub extern "C" fn scr_bar(y: c_int, x: c_int, h: c_int, top: c_int, all: c_int) {
    with(|s| {
        let r = rect(y, x, h, 1, &s.buf);
        if all <= h || r.is_empty() {
            return;
        }
        let mut at = ScrollbarState::new((all - h + 1) as usize).position(top.max(0) as usize).viewport_content_length(h as usize);
        Scrollbar::new(ScrollbarOrientation::VerticalRight).begin_symbol(None).end_symbol(None).track_symbol(None)
            .thumb_symbol("▐").thumb_style(style(6)).render(r, &mut s.buf, &mut at);
    });
}

#[unsafe(no_mangle)]
pub extern "C" fn scr_cursor(y: c_int, x: c_int) {
    with(|s| {
        let r = rect(y, x, 1, 1, &s.buf);
        s.cursor = (!r.is_empty()).then_some((r.x, r.y));
    });
}

fn code(k: event::KeyEvent, keys: &mut VecDeque<c_int>) {
    const SPECIAL: c_int = 0x1000000;   // as in screen.h
    let ctrl = k.modifiers.contains(KeyModifiers::CONTROL);
    let c = match k.code {
        KeyCode::Char(c) if ctrl && (c.is_ascii_alphabetic() || c == ' ') => c as c_int & 31,
        KeyCode::Char(c) => c as c_int,
        KeyCode::Enter => 10,
        KeyCode::Tab => 9,
        KeyCode::Esc => 27,
        KeyCode::Backspace => 127,
        KeyCode::BackTab => SPECIAL + 1,
        KeyCode::Up => SPECIAL + 2,
        KeyCode::Down => SPECIAL + 3,
        KeyCode::Left => SPECIAL + 4,
        KeyCode::Right => SPECIAL + 5,
        KeyCode::Home => SPECIAL + 6,
        KeyCode::End => SPECIAL + 7,
        KeyCode::PageUp => SPECIAL + 8,
        KeyCode::PageDown => SPECIAL + 9,
        KeyCode::Delete => SPECIAL + 10,
        _ => return,
    };
    if k.modifiers.contains(KeyModifiers::ALT) {
        keys.push_back(27);     // Esc and then a quick key look the same as Alt and that key
    }
    keys.push_back(c);
}

/// The next key that is there, or -1. After SCR_CLICK and the wheel, y and x say where.
#[unsafe(no_mangle)]
pub extern "C" fn scr_key(y: &mut c_int, x: &mut c_int) -> c_int {
    with(|s| {
        while s.keys.is_empty() && event::poll(Duration::ZERO).unwrap_or(false) {
            match event::read() {
                Ok(Event::Key(k)) if k.kind != event::KeyEventKind::Release => code(k, &mut s.keys),
                Ok(Event::Resize(..)) => s.keys.push_back(0x1000000 + 20),
                Ok(Event::Mouse(m)) => {
                    let k = match m.kind {
                        MouseEventKind::Down(MouseButton::Left) => 21,
                        MouseEventKind::ScrollUp => 22,
                        MouseEventKind::ScrollDown => 23,
                        _ => continue,
                    };
                    s.mouse = (m.row.into(), m.column.into());
                    s.keys.push_back(0x1000000 + k);
                }
                Err(_) => break,
                _ => {}
            }
        }
        (*y, *x) = s.mouse;
        Some(s.keys.pop_front().unwrap_or(-1))
    })
    .unwrap_or(-1)
}
