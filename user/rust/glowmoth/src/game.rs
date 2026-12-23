//! Glowmoth's rules and its picture, apart from any window: a moth in the
//! night keeps lanterns from going out by flying through them, and keeps
//! away from the shades that drift in the dark. Every lantern left to burn
//! out lets one more shade in. The game runs in fixed steps of STEP
//! seconds from a seeded random generator, so the same seed and the same
//! inputs give the same picture - the self-test's golden pictures rely on
//! that.

use crate::canvas::{rgb, Canvas};

/// The game's own picture size; the window shows it scaled.
pub const WIDTH: usize = 640;
pub const HEIGHT: usize = 400;
/// One step of the game, in seconds (the window runs as many as the time
/// that passed needs).
pub const STEP: f32 = 1.0 / 60.0;

const MOTH_R: f32 = 7.0;
const LANTERN_R: f32 = 9.0;
const MAX_SPEED: f32 = 260.0;
const ACCEL: f32 = 950.0;
const DRAG: f32 = 2.6;
const LIVES: u32 = 3;
const SAFE_TIME: f32 = 2.0;
const MAX_SHADES: usize = 9;

/// xorshift64*: small, fast, and the same everywhere.
pub struct Rng(u64);

impl Rng {
    pub fn new(seed: u64) -> Rng {
        Rng(seed.max(1))
    }
    pub fn next(&mut self) -> u64 {
        self.0 ^= self.0 >> 12;
        self.0 ^= self.0 << 25;
        self.0 ^= self.0 >> 27;
        self.0.wrapping_mul(0x2545_F491_4F6C_DD1D)
    }
    /// A number in [0, 1).
    pub fn unit(&mut self) -> f32 {
        (self.next() >> 40) as f32 / (1u64 << 24) as f32
    }
    pub fn range(&mut self, lo: f32, hi: f32) -> f32 {
        lo + (hi - lo) * self.unit()
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Phase {
    Title,
    Playing,
    Paused,
    Over,
}

/// What the player holds or points at, in the game's picture.
#[derive(Clone, Copy, Default)]
pub struct Controls {
    pub left: bool,
    pub right: bool,
    pub up: bool,
    pub down: bool,
    /// Where the pointer is, while the moth follows it.
    pub pointer: Option<(f32, f32)>,
}

pub struct Lantern {
    pub x: f32,
    pub y: f32,
    pub fuel: f32,
    pub full: f32,
    flicker: f32,
}

pub struct Shade {
    pub x: f32,
    pub y: f32,
    vx: f32,
    vy: f32,
    pub r: f32,
    wobble: f32,
}

struct Spark {
    x: f32,
    y: f32,
    vx: f32,
    vy: f32,
    life: f32,
    warm: bool,
}

pub struct Game {
    rng: Rng,
    pub phase: Phase,
    pub x: f32,
    pub y: f32,
    vx: f32,
    vy: f32,
    pub safe: f32,
    trail: [(f32, f32); 10],
    pub lanterns: Vec<Lantern>,
    pub shades: Vec<Shade>,
    sparks: Vec<Spark>,
    stars: Vec<(u16, u16, f32)>,
    pub score: u32,
    pub best: u32,
    pub lives: u32,
    pub level: u32,
    pub time: f32,
    pub collected: u32,
}

impl Game {
    pub fn new(seed: u64) -> Game {
        let mut rng = Rng::new(seed);
        let stars = (0..90)
            .map(|_| {
                let x = (rng.unit() * WIDTH as f32) as u16;
                let y = (rng.unit() * HEIGHT as f32 * 0.8) as u16;
                (x, y, rng.unit() * 6.28)
            })
            .collect();
        let mut g = Game {
            rng,
            phase: Phase::Title,
            x: WIDTH as f32 / 2.0,
            y: HEIGHT as f32 / 2.0,
            vx: 0.0,
            vy: 0.0,
            safe: 0.0,
            trail: [(WIDTH as f32 / 2.0, HEIGHT as f32 / 2.0); 10],
            lanterns: Vec::new(),
            shades: Vec::new(),
            sparks: Vec::new(),
            stars,
            score: 0,
            best: 0,
            lives: LIVES,
            level: 1,
            time: 0.0,
            collected: 0,
        };
        g.reset_round();
        g
    }

    fn reset_round(&mut self) {
        self.x = WIDTH as f32 / 2.0;
        self.y = HEIGHT as f32 / 2.0;
        self.vx = 0.0;
        self.vy = 0.0;
        self.trail = [(self.x, self.y); 10];
        self.score = 0;
        self.lives = LIVES;
        self.level = 1;
        self.collected = 0;
        self.safe = SAFE_TIME;
        self.lanterns.clear();
        self.shades.clear();
        self.sparks.clear();
        self.add_lantern();
        for _ in 0..2 {
            self.add_shade();
        }
    }

    /// Start (from the title or after the end), or go on after a pause.
    pub fn start(&mut self) {
        match self.phase {
            Phase::Title | Phase::Over => {
                self.reset_round();
                self.phase = Phase::Playing;
            },
            Phase::Paused => self.phase = Phase::Playing,
            Phase::Playing => {},
        }
    }

    pub fn toggle_pause(&mut self) {
        self.phase = match self.phase {
            Phase::Playing => Phase::Paused,
            Phase::Paused => Phase::Playing,
            other => other,
        };
    }

    fn lantern_count(&self) -> usize {
        (1 + self.level as usize / 2).min(4)
    }

    fn burn_time(&self) -> f32 {
        (7.5 - 0.45 * self.level as f32).max(3.0)
    }

    /// A point at least `gap` from the moth, inside the margins.
    fn free_spot(&mut self, gap: f32) -> (f32, f32) {
        let mut best = (40.0, 40.0);
        for _ in 0..16 {
            let x = self.rng.range(30.0, WIDTH as f32 - 30.0);
            let y = self.rng.range(50.0, HEIGHT as f32 - 30.0);
            best = (x, y);
            if (x - self.x).hypot(y - self.y) >= gap {
                break;
            }
        }
        best
    }

    fn add_lantern(&mut self) {
        let (x, y) = self.free_spot(90.0);
        let full = self.burn_time();
        let flicker = self.rng.unit() * 6.28;
        self.lanterns.push(Lantern { x, y, fuel: full, full, flicker });
    }

    fn add_shade(&mut self) {
        if self.shades.len() >= MAX_SHADES {
            return;
        }
        // From an edge, away from the moth.
        let (x, y) = self.free_spot(160.0);
        let (x, y) = if self.rng.unit() < 0.5 {
            (if x < WIDTH as f32 / 2.0 { -20.0 } else { WIDTH as f32 + 20.0 }, y)
        } else {
            (x, if y < HEIGHT as f32 / 2.0 { -20.0 } else { HEIGHT as f32 + 20.0 })
        };
        let speed = 38.0 + 7.0 * self.level as f32 + self.rng.range(0.0, 20.0);
        let angle = self.rng.unit() * 6.2832;
        let r = self.rng.range(14.0, 22.0);
        let wobble = self.rng.unit() * 6.28;
        self.shades.push(Shade { x, y, vx: angle.cos() * speed, vy: angle.sin() * speed, r, wobble });
    }

    /// Put a lantern exactly there (the self-test's checks).
    pub fn place_lantern(&mut self, x: f32, y: f32) {
        let full = self.burn_time();
        self.lanterns.push(Lantern { x, y, fuel: full, full, flicker: 0.0 });
    }

    /// Put a shade exactly there, standing still (the self-test's checks).
    pub fn place_shade(&mut self, x: f32, y: f32) {
        self.shades.push(Shade { x, y, vx: 0.0, vy: 0.0, r: 18.0, wobble: 0.0 });
    }

    fn burst(&mut self, x: f32, y: f32, n: usize, warm: bool) {
        for _ in 0..n {
            let a = self.rng.unit() * 6.2832;
            let s = self.rng.range(40.0, 160.0);
            let life = self.rng.range(0.4, 0.9);
            self.sparks.push(Spark { x, y, vx: a.cos() * s, vy: a.sin() * s, life, warm });
        }
    }

    /// One step of STEP seconds.
    pub fn step(&mut self, c: &Controls) {
        let dt = STEP;
        self.time += dt;
        for s in &mut self.sparks {
            s.x += s.vx * dt;
            s.y += s.vy * dt;
            s.vx *= 1.0 - 2.0 * dt;
            s.vy = s.vy * (1.0 - 2.0 * dt) + 40.0 * dt;
            s.life -= dt;
        }
        self.sparks.retain(|s| s.life > 0.0);
        if self.phase != Phase::Playing {
            return;
        }

        // The moth: keys push it; the pointer pulls it.
        let (mut ax, mut ay) = (0.0f32, 0.0f32);
        if c.left {
            ax -= 1.0;
        }
        if c.right {
            ax += 1.0;
        }
        if c.up {
            ay -= 1.0;
        }
        if c.down {
            ay += 1.0;
        }
        if ax == 0.0 && ay == 0.0 {
            if let Some((px, py)) = c.pointer {
                let (dx, dy) = (px - self.x, py - self.y);
                let d = dx.hypot(dy);
                if d > 2.0 {
                    let pull = (d / 60.0).min(1.0);
                    ax = dx / d * pull;
                    ay = dy / d * pull;
                }
            }
        }
        let len = ax.hypot(ay);
        if len > 1.0 {
            ax /= len;
            ay /= len;
        }
        self.vx += (ax * ACCEL - self.vx * DRAG) * dt;
        self.vy += (ay * ACCEL - self.vy * DRAG) * dt;
        let speed = self.vx.hypot(self.vy);
        if speed > MAX_SPEED {
            self.vx *= MAX_SPEED / speed;
            self.vy *= MAX_SPEED / speed;
        }
        self.x = (self.x + self.vx * dt).clamp(MOTH_R, WIDTH as f32 - MOTH_R);
        self.y = (self.y + self.vy * dt).clamp(24.0 + MOTH_R, HEIGHT as f32 - MOTH_R);
        self.trail.rotate_right(1);
        self.trail[0] = (self.x, self.y);
        self.safe = (self.safe - dt).max(0.0);

        // Lanterns: reached ones are kept alight (and score); burnt-out ones
        // let a shade in.
        let mut reached = Vec::new();
        let mut burnt = 0;
        for (i, l) in self.lanterns.iter_mut().enumerate() {
            l.fuel -= dt;
            l.flicker += dt * 9.0;
            if (l.x - self.x).hypot(l.y - self.y) < MOTH_R + LANTERN_R {
                reached.push(i);
            } else if l.fuel <= 0.0 {
                burnt += 1;
            }
        }
        for &i in reached.iter().rev() {
            let l = self.lanterns.remove(i);
            self.score += 10 + (l.fuel.max(0.0) * 3.0) as u32;
            self.collected += 1;
            self.burst(l.x, l.y, 14, true);
        }
        let dark: Vec<(f32, f32)> =
            self.lanterns.iter().filter(|l| l.fuel <= 0.0).map(|l| (l.x, l.y)).collect();
        self.lanterns.retain(|l| l.fuel > 0.0);
        for (x, y) in dark {
            self.burst(x, y, 6, false);
        }
        for _ in 0..burnt {
            self.add_shade();
        }
        self.level = 1 + self.score / 150;
        while self.lanterns.len() < self.lantern_count() {
            self.add_lantern();
        }

        // Shades drift, sway and turn back at the edges.
        for s in &mut self.shades {
            s.wobble += dt * 1.7;
            let sway = s.wobble.sin() * 18.0;
            s.x += (s.vx + sway * s.vy.signum() * 0.3) * dt;
            s.y += (s.vy + sway * 0.4) * dt;
            if (s.x < s.r && s.vx < 0.0) || (s.x > WIDTH as f32 - s.r && s.vx > 0.0) {
                s.vx = -s.vx;
            }
            if (s.y < 24.0 + s.r && s.vy < 0.0) || (s.y > HEIGHT as f32 - s.r && s.vy > 0.0) {
                s.vy = -s.vy;
            }
        }
        if self.safe == 0.0 {
            let hit = self
                .shades
                .iter()
                .any(|s| (s.x - self.x).hypot(s.y - self.y) < s.r * 0.8 + MOTH_R);
            if hit {
                self.lives = self.lives.saturating_sub(1);
                self.safe = SAFE_TIME;
                let (x, y) = (self.x, self.y);
                self.burst(x, y, 20, false);
                if self.lives == 0 {
                    self.best = self.best.max(self.score);
                    self.phase = Phase::Over;
                }
            }
        }
    }

    /// The picture of the game now.
    pub fn draw(&self, c: &mut Canvas) {
        c.gradient(rgb(4, 6, 22), rgb(16, 18, 46));
        for &(x, y, phase) in &self.stars {
            let twinkle = ((self.time * 1.3 + phase).sin() * 0.5 + 0.5) * 120.0 + 60.0;
            let v = twinkle as u32;
            c.plot(x as i32, y as i32, rgb(v, v, (v + 40).min(255)));
        }
        // A low hill line, for depth.
        for x in 0..WIDTH as i32 {
            let h = 18.0 + (x as f32 * 0.021).sin() * 7.0 + (x as f32 * 0.057).sin() * 3.0;
            c.rect(x, HEIGHT as i32 - h as i32, 1, h as i32, rgb(7, 9, 24));
        }
        for l in &self.lanterns {
            let left = (l.fuel / l.full).clamp(0.0, 1.0);
            let flick = 0.85 + 0.15 * l.flicker.sin();
            c.glow(l.x, l.y, 30.0 + 50.0 * left, rgb(255, 170, 60), 0.75 * flick * (0.3 + 0.7 * left));
            c.fill_circle(l.x, l.y, LANTERN_R * (0.6 + 0.4 * left), rgb(255, 214, 120));
            c.fill_circle(l.x, l.y, 3.0, rgb(255, 250, 225));
            // The fuel left: dots around it.
            let dots = (left * 12.0).ceil() as i32;
            for i in 0..dots {
                let a = i as f32 / 12.0 * 6.2832 - 1.5708;
                c.plot((l.x + a.cos() * 15.0) as i32, (l.y + a.sin() * 15.0) as i32, rgb(255, 200, 110));
            }
        }
        let moth_light = if self.phase == Phase::Title { 0.55 } else { 0.45 };
        c.glow(self.x, self.y, 75.0, rgb(150, 160, 255), moth_light);
        for s in &self.shades {
            let r = s.r * (1.0 + 0.08 * (s.wobble * 2.0).sin());
            c.shadow(s.x, s.y, r * 1.6, 0.05, rgb(60, 10, 80));
            c.fill_circle(s.x - r * 0.3, s.y - r * 0.15, 2.0, rgb(150, 40, 70));
            c.fill_circle(s.x + r * 0.3, s.y - r * 0.15, 2.0, rgb(150, 40, 70));
        }
        for s in &self.sparks {
            let a = (s.life * 1.4).min(1.0);
            let col = if s.warm { rgb(255, 190, 90) } else { rgb(140, 120, 255) };
            c.glow(s.x, s.y, 6.0, col, a);
        }
        // The moth: a trail, wings beating, a pale body. It blinks while safe.
        let visible = self.safe == 0.0 || ((self.safe * 10.0) as i32) % 2 == 0;
        if visible {
            for (i, &(tx, ty)) in self.trail.iter().enumerate().skip(1) {
                let f = 1.0 - i as f32 / self.trail.len() as f32;
                c.glow(tx, ty, 6.0 * f + 2.0, rgb(120, 130, 255), 0.25 * f);
            }
            let beat = (self.time * 22.0).sin().abs();
            let span = 5.0 + 5.0 * beat;
            c.fill_circle(self.x - span, self.y - 2.0, 5.0, rgb(200, 190, 240));
            c.fill_circle(self.x + span, self.y - 2.0, 5.0, rgb(200, 190, 240));
            c.fill_circle(self.x - span * 0.7, self.y + 4.0, 3.5, rgb(170, 160, 220));
            c.fill_circle(self.x + span * 0.7, self.y + 4.0, 3.5, rgb(170, 160, 220));
            c.fill_circle(self.x, self.y, 4.0, rgb(250, 245, 230));
        }
        self.draw_words(c);
    }

    fn draw_words(&self, c: &mut Canvas) {
        let mid = WIDTH as i32 / 2;
        match self.phase {
            Phase::Title => {
                c.text_centred(mid, 110, 6, "GLOWMOTH", rgb(255, 214, 130));
                c.text_centred(mid, 170, 2, "KEEP THE LANTERNS BURNING.", rgb(210, 210, 240));
                c.text_centred(mid, 188, 2, "STAY OUT OF THE SHADES.", rgb(210, 210, 240));
                c.text_centred(mid, 250, 2, "ENTER OR CLICK TO FLY", rgb(255, 250, 225));
                c.text_centred(mid, 276, 1, "ARROWS, WASD OR THE POINTER MOVE - SPACE PAUSES - ESC QUITS", rgb(150, 150, 190));
            },
            _ => {
                c.rect(0, 0, WIDTH as i32, 22, rgb(6, 8, 26));
                c.text(10, 5, 2, &format!("SCORE {}", self.score), rgb(255, 214, 130));
                c.text_centred(mid, 5, 2, &format!("LEVEL {}", self.level), rgb(190, 190, 230));
                let lives = format!("LIVES {}", self.lives);
                let w = Canvas::text_width(&lives, 2);
                c.text(WIDTH as i32 - 10 - w, 5, 2, &lives, rgb(200, 190, 240));
            },
        }
        match self.phase {
            Phase::Paused => {
                c.text_centred(mid, 170, 4, "PAUSED", rgb(255, 250, 225));
                c.text_centred(mid, 214, 2, "SPACE TO GO ON", rgb(200, 200, 230));
            },
            Phase::Over => {
                c.text_centred(mid, 140, 4, "THE NIGHT WINS", rgb(255, 170, 120));
                c.text_centred(mid, 190, 2, &format!("SCORE {}   BEST {}", self.score, self.best), rgb(255, 214, 130));
                c.text_centred(mid, 240, 2, "ENTER OR CLICK TO FLY AGAIN", rgb(255, 250, 225));
            },
            _ => {},
        }
    }
}
