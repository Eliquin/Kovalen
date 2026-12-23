//! The picture the game draws into: 0x00RRGGBB pixels, as softbuffer and
//! Kovalen's windows take them, with the few shapes the game needs - a
//! soft light added to what is there, a disc, a shadow that darkens,
//! text from the pixel font - and the scaling of the picture into a
//! window of any size.

use crate::font;

pub struct Canvas {
    pub width: usize,
    pub height: usize,
    pub pixels: Vec<u32>,
}

pub const fn rgb(r: u32, g: u32, b: u32) -> u32 {
    (r << 16) | (g << 8) | b
}

fn parts(c: u32) -> (u32, u32, u32) {
    ((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF)
}

impl Canvas {
    pub fn new(width: usize, height: usize) -> Canvas {
        Canvas { width, height, pixels: vec![0; width * height] }
    }

    /// A vertical gradient from `top` to `bottom`.
    pub fn gradient(&mut self, top: u32, bottom: u32) {
        let (tr, tg, tb) = parts(top);
        let (br, bg, bb) = parts(bottom);
        let h = self.height.max(2) as u32 - 1;
        for y in 0..self.height {
            let t = y as u32;
            let mix = |a: u32, b: u32| (a * (h - t) + b * t) / h;
            let c = rgb(mix(tr, br), mix(tg, bg), mix(tb, bb));
            self.pixels[y * self.width..(y + 1) * self.width].fill(c);
        }
    }

    /// The pixels of the disc around (cx, cy) of radius r, inside the
    /// picture: calls f(index, distance squared / r squared) for each.
    fn disc(&mut self, cx: f32, cy: f32, r: f32, mut f: impl FnMut(&mut u32, f32)) {
        if !(r > 0.0) || !cx.is_finite() || !cy.is_finite() {
            return;
        }
        let x0 = ((cx - r).floor().max(0.0)) as usize;
        let y0 = ((cy - r).floor().max(0.0)) as usize;
        let x1 = ((cx + r).ceil().min(self.width as f32 - 1.0)).max(-1.0);
        let y1 = ((cy + r).ceil().min(self.height as f32 - 1.0)).max(-1.0);
        if x1 < 0.0 || y1 < 0.0 {
            return;
        }
        let (x1, y1) = (x1 as usize, y1 as usize);
        let rr = r * r;
        for y in y0..=y1 {
            let dy = y as f32 + 0.5 - cy;
            for x in x0..=x1 {
                let dx = x as f32 + 0.5 - cx;
                let d = (dx * dx + dy * dy) / rr;
                if d < 1.0 {
                    f(&mut self.pixels[y * self.width + x], d);
                }
            }
        }
    }

    /// Light of colour `c` and strength `power` (0..1) added around
    /// (cx, cy), fading to nothing at radius r.
    pub fn glow(&mut self, cx: f32, cy: f32, r: f32, c: u32, power: f32) {
        let (lr, lg, lb) = parts(c);
        let power = power.clamp(0.0, 1.0);
        self.disc(cx, cy, r, |p, d| {
            let fall = (1.0 - d) * (1.0 - d) * power;
            let (pr, pg, pb) = parts(*p);
            let add = |base: u32, light: u32| (base + (light as f32 * fall) as u32).min(255);
            *p = rgb(add(pr, lr), add(pg, lg), add(pb, lb));
        });
    }

    /// A solid disc with a one-pixel soft edge.
    pub fn fill_circle(&mut self, cx: f32, cy: f32, r: f32, c: u32) {
        let (cr, cg, cb) = parts(c);
        let edge = if r > 1.0 { 1.0 - 2.0 / r } else { 0.0 };
        self.disc(cx, cy, r, |p, d| {
            if d <= edge {
                *p = c;
            } else {
                // Blend over the last ring: a smoother rim.
                let a = ((1.0 - d) / (1.0 - edge)).clamp(0.0, 1.0);
                let (pr, pg, pb) = parts(*p);
                let mix = |x: u32, y: u32| (x as f32 * (1.0 - a) + y as f32 * a) as u32;
                *p = rgb(mix(pr, cr), mix(pg, cg), mix(pb, cb));
            }
        });
    }

    /// Darken around (cx, cy): at the middle to `depth` (0 black .. 1
    /// unchanged), fading out at radius r. A shade's body.
    pub fn shadow(&mut self, cx: f32, cy: f32, r: f32, depth: f32, tint: u32) {
        let (tr, tg, tb) = parts(tint);
        self.disc(cx, cy, r, |p, d| {
            let k = depth + (1.0 - depth) * d * d;
            let (pr, pg, pb) = parts(*p);
            let mix = |x: u32, t: u32| ((x as f32 * k) + t as f32 * (1.0 - k) * 0.35) as u32;
            *p = rgb(mix(pr, tr).min(255), mix(pg, tg).min(255), mix(pb, tb).min(255));
        });
    }

    /// One pixel, if inside.
    pub fn plot(&mut self, x: i32, y: i32, c: u32) {
        if x >= 0 && y >= 0 && (x as usize) < self.width && (y as usize) < self.height {
            self.pixels[y as usize * self.width + x as usize] = c;
        }
    }

    pub fn rect(&mut self, x: i32, y: i32, w: i32, h: i32, c: u32) {
        for yy in y.max(0)..(y + h).min(self.height as i32) {
            for xx in x.max(0)..(x + w).min(self.width as i32) {
                self.pixels[yy as usize * self.width + xx as usize] = c;
            }
        }
    }

    /// Text at (x, y), each font pixel `scale` x `scale`.
    pub fn text(&mut self, x: i32, y: i32, scale: i32, text: &str, c: u32) {
        let mut cx = x;
        for ch in text.chars() {
            if let Some(rows) = font::glyph(ch) {
                for (row, bits) in rows.iter().enumerate() {
                    for col in 0..5 {
                        if bits & (0x10 >> col) != 0 {
                            self.rect(cx + col * scale, y + row as i32 * scale, scale, scale, c);
                        }
                    }
                }
            }
            cx += font::ADVANCE * scale;
        }
    }

    pub fn text_width(text: &str, scale: i32) -> i32 {
        let n = text.chars().count() as i32;
        if n == 0 {
            0
        } else {
            n * font::ADVANCE * scale - scale
        }
    }

    /// Text centred on x, with a darker copy one font pixel down-right.
    pub fn text_centred(&mut self, x: i32, y: i32, scale: i32, text: &str, c: u32) {
        let left = x - Canvas::text_width(text, scale) / 2;
        self.text(left + scale, y + scale, scale, text, rgb(8, 8, 20));
        self.text(left, y, scale, text, c);
    }

    /// The picture scaled into `out` (width x height, rows of `width`),
    /// as big as fits with its shape kept, centred, the rest `border`.
    /// Nearest pixel: the game's pixels stay crisp at any size.
    pub fn scale_into(&self, out: &mut [u32], width: usize, height: usize, border: u32) {
        if width == 0 || height == 0 || out.len() < width * height {
            return;
        }
        let scale = (width as f32 / self.width as f32).min(height as f32 / self.height as f32);
        let w = ((self.width as f32 * scale) as usize).clamp(1, width);
        let h = ((self.height as f32 * scale) as usize).clamp(1, height);
        let (left, top) = ((width - w) / 2, (height - h) / 2);
        // Which source column each picture column takes (once per frame).
        let columns: Vec<usize> = (0..w).map(|x| (x * self.width / w).min(self.width - 1)).collect();
        for y in 0..height {
            let row = &mut out[y * width..(y + 1) * width];
            if y < top || y >= top + h {
                row.fill(border);
                continue;
            }
            let sy = ((y - top) * self.height / h).min(self.height - 1);
            let src = &self.pixels[sy * self.width..(sy + 1) * self.width];
            row[..left].fill(border);
            for (o, &sx) in row[left..left + w].iter_mut().zip(&columns) {
                *o = src[sx];
            }
            row[left + w..].fill(border);
        }
    }
}
