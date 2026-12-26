//! Pure CPU pixel canvas and display-text sanitisation primitives shared by
//! the text stack and trusted overlay without pulling in layout or verification.

use super::font::{GLYPHS, GLYPH_W};

pub struct Canvas {
    pub w: usize,
    pub h: usize,
    pub rgba: Vec<u8>,
}

impl Canvas {
    pub fn new(w: usize, h: usize, fill: [u8; 4]) -> Self {
        Canvas {
            w,
            h,
            rgba: fill.iter().copied().cycle().take(w * h * 4).collect(),
        }
    }

    pub fn rect(&mut self, x: usize, y: usize, w: usize, h: usize, c: [u8; 4]) {
        for yy in y..(y + h).min(self.h) {
            for xx in x..(x + w).min(self.w) {
                self.rgba[(yy * self.w + xx) * 4..][..4].copy_from_slice(&c);
            }
        }
    }

    /// Draw `s` (already sanitised) at integer `scale`. Returns the x after it.
    pub fn text(&mut self, x: usize, y: usize, s: &str, scale: usize, c: [u8; 4]) -> usize {
        let mut cx = x;
        for ch in s.chars() {
            let g = &GLYPHS[(ch as usize).clamp(0x20, 0x7e) - 0x20];
            for (row, bits) in g.iter().enumerate() {
                for col in 0..GLYPH_W {
                    if bits & (0x80 >> col) != 0 {
                        self.rect(cx + col * scale, y + row * scale, scale, scale, c);
                    }
                }
            }
            cx += GLYPH_W * scale;
        }
        cx
    }
}

/// Make `s` safe to draw without making different strings look the same.
///
/// A request cannot smuggle layout in through text, so every control character
/// and every invisible formatting or bidi control is replaced. It is replaced by
/// a VISIBLE escape naming the code point, not by '?', because the point of this
/// line may be a path and the user's decision rests on telling two paths apart.
///
/// Everything else is kept, Unicode included. This used to reduce to printable
/// ASCII on the grounds that "the font cannot draw more", which was true of the
/// 8x16 bitmap font and has not been true since the text stack became
/// cosmic-text with fontdb fallback (`text.rs`). The cost of keeping it was that
/// every non-ASCII code point became '?', so `~/Музыка/трек.mp3` and
/// `~/Деньги/ключ.mp3` drew as the same line, and a user whose folders are named
/// in their own language could not read the dialog that grants access to them.
/// `to_ascii` is still there for the bitmap fallback, which really cannot draw
/// more.
///
/// Homoglyphs remain possible (`café` against a combining-accent spelling). That
/// is strictly better than the collapse it replaces: distinct names now differ
/// on screen, where before every one of them was identical.
pub fn clean(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for c in s.chars() {
        if c.is_control() || is_invisible_format(c) {
            out.push_str(&format!("<U+{:04X}>", c as u32));
        } else {
            out.push(c);
        }
    }
    out
}

/// Format and bidi controls that `char::is_control` does not cover: they are not
/// Cc, they draw as nothing, and several of them reorder what follows. A path is
/// the one string here whose exact spelling is the security decision, so none of
/// them may be invisible.
fn is_invisible_format(c: char) -> bool {
    matches!(c as u32,
        0x00AD                  // soft hyphen
        | 0x061C                // Arabic letter mark
        | 0x180E                // Mongolian vowel separator
        | 0x200B..=0x200F       // zero width space/non-joiner/joiner, LRM, RLM
        | 0x202A..=0x202E       // LRE, RLE, PDF, LRO, RLO
        | 0x2060..=0x2064       // word joiner, invisible operators
        | 0x2066..=0x2069       // LRI, RLI, FSI, PDI
        | 0xFEFF                // zero width no-break space / BOM
        | 0xFFF9..=0xFFFB       // interlinear annotation
    )
}

/// Printable ASCII only. The built-in 8x16 bitmap font has no other glyphs, so
/// this is what `text.rs` reduces to when no system font was found at all.
pub fn to_ascii(s: &str) -> String {
    s.chars()
        .map(|c| if (' '..='~').contains(&c) { c } else { '?' })
        .collect()
}
