//! Our own copy of the picture, and which parts of it changed.

use crate::link::{Pixels, Rect, Shape};
use std::time::Instant;

/// Changes are tracked in squares this wide. A multiple of the 16 pixels a JPEG block covers, so
/// that pieces fit together without seams.
pub const TILE: u32 = 32;

pub struct Picture {
    pub shape: Shape,
    /// Rows of w × 2 bytes, nothing between them.
    pub data: Vec<u8>,
    pub cols: u32,
    /// When each square last changed.
    pub changed_at: Vec<Instant>,
}

impl Picture {
    pub fn new(shape: Shape, now: Instant) -> Picture {
        let (cols, rows) = (shape.w.div_ceil(TILE), shape.h.div_ceil(TILE));
        Picture {
            shape,
            data: vec![0; shape.w as usize * 2 * shape.h as usize],
            cols,
            changed_at: vec![now; (cols * rows) as usize],
        }
    }

    pub fn whole(&self) -> Rect {
        Rect { x: 0, y: 0, w: self.shape.w, h: self.shape.h }
    }

    /// Copy the squares inside `area` that differ, and list them. The app may not know what changed
    /// and say "everything", so we look.
    ///
    /// # Safety
    /// `src` must have `shape.h` rows of `shape.w` × 2 bytes, `stride` apart. They may change while
    /// we read; then the picture is torn, no more.
    pub unsafe fn update(&mut self, src: *const u8, stride: usize, area: Rect, now: Instant) -> Vec<usize> {
        let mut dirty = Vec::new();
        if area.w == 0 || area.h == 0 {
            return dirty;
        }
        let row = self.shape.w as usize * 2;
        for r in area.y / TILE..=(area.bottom() - 1) / TILE {
            for c in area.x / TILE..=(area.right() - 1) / TILE {
                let (x, y) = (c * TILE, r * TILE);
                let bytes = TILE.min(self.shape.w - x) as usize * 2;
                let lines = TILE.min(self.shape.h - y) as usize;
                let from = y as usize;
                let differs = (from..from + lines).find(|&l| unsafe {
                    let theirs = src.add(l * stride + x as usize * 2);
                    let ours = self.data.as_ptr().add(l * row + x as usize * 2);
                    libc::memcmp(theirs.cast(), ours.cast(), bytes) != 0
                });
                let Some(first) = differs else { continue };
                for l in first..from + lines {
                    unsafe {
                        let theirs = src.add(l * stride + x as usize * 2);
                        let ours = self.data.as_mut_ptr().add(l * row + x as usize * 2);
                        std::ptr::copy_nonoverlapping(theirs, ours, bytes);
                    }
                }
                let i = (r * self.cols + c) as usize;
                self.changed_at[i] = now;
                dirty.push(i);
            }
        }
        dirty
    }

    /// A rectangle of squares as pixels.
    pub fn pixels(&self, t: &Rect) -> Rect {
        let (x, y) = (t.x * TILE, t.y * TILE);
        Rect { x, y, w: (t.w * TILE).min(self.shape.w - x), h: (t.h * TILE).min(self.shape.h - y) }
    }
}

/// Cover the marked squares with a few rectangles. They may take in unmarked squares and overlap.
pub fn cover(marked: &[bool], cols: u32, max: usize) -> Vec<Rect> {
    let mut out: Vec<Rect> = Vec::new();
    let tidy = |out: &mut Vec<Rect>, max| merge(out, max);
    for (y, line) in marked.chunks(cols as usize).enumerate() {
        let y = y as u32;
        let mut x = 0;
        while x < line.len() {
            if !line[x] {
                x += 1;
                continue;
            }
            let start = x;
            while x < line.len() && line[x] {
                x += 1;
            }
            let run = Rect { x: start as u32, y, w: (x - start) as u32, h: 1 };
            match out.iter_mut().find(|r| r.bottom() == y && r.x == run.x && r.w == run.w) {
                Some(above) => above.h += 1,
                None => out.push(run),
            }
        }
        // Keeps a checkerboard of changes from taking long.
        if out.len() > max * 4 {
            tidy(&mut out, max * 2);
        }
    }
    tidy(&mut out, max);
    out
}

/// Join rectangles while there are too many, or while joining costs less than another JPEG's header.
fn merge(rects: &mut Vec<Rect>, max: usize) {
    const HEADER: i64 = 3; // squares
    loop {
        let mut best: Option<(i64, usize, usize)> = None;
        for i in 0..rects.len() {
            for j in i + 1..rects.len() {
                let (a, b) = (&rects[i], &rects[j]);
                let extra = a.around(b).area() as i64 - a.area() as i64 - b.area() as i64;
                if best.is_none_or(|(e, ..)| extra < e) {
                    best = Some((extra, i, j));
                }
            }
        }
        match best {
            Some((extra, i, j)) if extra <= HEADER || rects.len() > max => {
                let b = rects.swap_remove(j);
                rects[i] = rects[i].around(&b);
            }
            _ => return,
        }
    }
}

/// Planes as JPEG wants them: BT.601, full range.
#[derive(Default)]
pub struct Planes {
    pub y: Vec<u8>,
    pub cb: Vec<u8>,
    pub cr: Vec<u8>,
    pub y_stride: usize,
    pub c_stride: usize,
    pub kind: Chroma,
    tmp: Vec<u8>,
}

/// How much colour detail is kept.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Chroma {
    /// A quarter: for movement.
    #[default]
    Quarter,
    /// Half: all that UYVY has.
    Half,
    /// All: RGB565 as it is, for coloured text.
    Full,
}

impl Planes {
    /// Convert part of the picture. `area` starts on a square's corner.
    pub fn fill(&mut self, pic: &Picture, area: Rect, sharp: bool) {
        let (w, h) = (area.w as usize, area.h as usize);
        let even = w.next_multiple_of(2);
        self.kind = match (sharp, pic.shape.format) {
            (false, _) => Chroma::Quarter,
            (true, Pixels::Uyvy) => Chroma::Half,
            (true, Pixels::Rgb565) => Chroma::Full,
        };
        self.y_stride = even;
        self.c_stride = if self.kind == Chroma::Full { even } else { even / 2 };
        let c_rows = if self.kind == Chroma::Quarter { h.div_ceil(2) } else { h };
        // No clearing: every byte is written below, so what a longer picture left is fine.
        // The library wants an even number of rows when colour is halved both ways.
        let y_rows = if self.kind == Chroma::Quarter { h.next_multiple_of(2) } else { h };
        self.y.resize(even * y_rows, 0);
        self.cb.resize(self.c_stride * c_rows, 0);
        self.cr.resize(self.c_stride * c_rows, 0);
        let row = pic.shape.w as usize * 2;
        let line = |l: usize| {
            let at = (area.y as usize + l) * row + area.x as usize * 2;
            &pic.data[at..at + w * 2]
        };
        match pic.shape.format {
            Pixels::Uyvy => self.fill_uyvy(line, h, &Matrix::new(pic.shape.bt709, pic.shape.full_range)),
            Pixels::Rgb565 => self.fill_rgb565(line, w, h),
        }
        if y_rows > h {
            self.y.copy_within((h - 1) * even..h * even, h * even);
        }
    }

    fn fill_uyvy<'a>(&mut self, line: impl Fn(usize) -> &'a [u8], h: usize, m: &Matrix) {
        let (ys, cs) = (self.y_stride, self.c_stride);
        if self.kind == Chroma::Half {
            for l in 0..h {
                let c = l * cs..(l + 1) * cs;
                m.row(line(l), &mut self.y[l * ys..(l + 1) * ys], &mut self.cb[c.clone()], &mut self.cr[c]);
            }
            return;
        }
        self.tmp.resize(cs * 2, 0);
        let (tb, tr) = self.tmp.split_at_mut(cs);
        for l in 0..h {
            let y = &mut self.y[l * ys..(l + 1) * ys];
            let c = l / 2 * cs..(l / 2 + 1) * cs;
            if l % 2 == 0 {
                m.row(line(l), y, &mut self.cb[c.clone()], &mut self.cr[c]);
            } else {
                m.row(line(l), y, tb, tr);
                average(&mut self.cb[c.clone()], tb);
                average(&mut self.cr[c], tr);
            }
        }
    }

    fn fill_rgb565<'a>(&mut self, line: impl Fn(usize) -> &'a [u8], w: usize, h: usize) {
        let (ys, cs) = (self.y_stride, self.c_stride);
        if self.kind == Chroma::Full {
            for l in 0..h {
                let r = l * ys..(l + 1) * ys;
                rgb565_row(line(l), &mut self.y[r.clone()], &mut self.cb[r.clone()], &mut self.cr[r], w);
            }
            return;
        }
        self.tmp.resize(ys * 4, 0);
        let (b, r) = self.tmp.split_at_mut(ys * 2);
        for l in 0..h {
            let half = if l % 2 == 0 { 0..ys } else { ys..ys * 2 };
            rgb565_row(line(l), &mut self.y[l * ys..(l + 1) * ys], &mut b[half.clone()], &mut r[half], w);
            if l % 2 == 0 && l + 1 < h {
                continue;
            }
            if l % 2 == 0 {
                b.copy_within(0..ys, ys);
                r.copy_within(0..ys, ys);
            }
            let c = l / 2 * cs..(l / 2 + 1) * cs;
            quarter(&mut self.cb[c.clone()], b);
            quarter(&mut self.cr[c], r);
        }
    }
}

fn average(to: &mut [u8], other: &[u8]) {
    for (a, b) in to.iter_mut().zip(other) {
        *a = ((*a as u16 + *b as u16 + 1) >> 1) as u8;
    }
}

/// Two rows, one after the other, to half as wide and high.
fn quarter(to: &mut [u8], rows: &[u8]) {
    let (a, b) = rows.split_at(rows.len() / 2);
    for ((t, a), b) in to.iter_mut().zip(a.as_chunks::<2>().0).zip(b.as_chunks::<2>().0) {
        *t = ((a[0] as u16 + a[1] as u16 + b[0] as u16 + b[1] as u16 + 2) >> 2) as u8;
    }
}

fn rgb565_row(src: &[u8], y: &mut [u8], cb: &mut [u8], cr: &mut [u8], w: usize) {
    for (((p, y), cb), cr) in src.as_chunks::<2>().0.iter().zip(y.iter_mut()).zip(cb.iter_mut()).zip(cr.iter_mut()) {
        let v = u16::from_le_bytes(*p) as i32;
        let (r, g, b) = (v >> 11, v >> 5 & 63, v & 31);
        let (r, g, b) = (r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2);
        *y = ((19595 * r + 38470 * g + 7471 * b + 32768) >> 16) as u8;
        *cb = ((-11059 * r - 21709 * g + 32768 * b + (128 << 16) + 32767) >> 16) as u8;
        *cr = ((32768 * r - 27439 * g - 5329 * b + (128 << 16) + 32767) >> 16) as u8;
    }
    // One more pixel when the width is odd.
    if w < y.len() {
        for p in [y, cb, cr] {
            p[w] = p[w - 1];
        }
    }
}

/// From the picture's YCbCr to JPEG's, without going through RGB.
struct Matrix {
    /// Rows Y, Cb, Cr; 14 bits after the point. The first column of Cb and Cr is zero: grey stays grey.
    y: [i32; 3],
    cb: [i32; 2],
    cr: [i32; 2],
    black: i32,
    same: bool,
}

impl Matrix {
    fn new(bt709: bool, full: bool) -> Matrix {
        let (kr, kb) = if bt709 { (0.2126, 0.0722) } else { (0.299, 0.114) };
        let kg = 1.0 - kr - kb;
        let (ys, cs) = if full { (1.0, 1.0) } else { (255.0 / 219.0, 255.0 / 224.0) };
        // Change of R, G and B for a step of Cb and of Cr.
        let by_cb = [0.0, -2.0 * (1.0 - kb) * kb / kg * cs, 2.0 * (1.0 - kb) * cs];
        let by_cr = [2.0 * (1.0 - kr) * cs, -2.0 * (1.0 - kr) * kr / kg * cs, 0.0];
        let y = |c: [f64; 3]| 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2];
        let cb = |c: [f64; 3]| (c[2] - y(c)) / 1.772;
        let cr = |c: [f64; 3]| (c[0] - y(c)) / 1.402;
        let fix = |v: f64| (v * 16384.0).round() as i32;
        Matrix {
            y: [fix(ys), fix(y(by_cb)), fix(y(by_cr))],
            cb: [fix(cb(by_cb)), fix(cb(by_cr))],
            cr: [fix(cr(by_cb)), fix(cr(by_cr))],
            black: if full { 0 } else { 16 },
            same: full && !bt709,
        }
    }

    fn row(&self, src: &[u8], y: &mut [u8], cb: &mut [u8], cr: &mut [u8]) {
        let all = src.as_chunks::<4>().0.iter().zip(y.as_chunks_mut::<2>().0).zip(cb.iter_mut()).zip(cr.iter_mut());
        if self.same {
            for (((s, y), cb), cr) in all {
                (*cb, y[0], *cr, y[1]) = (s[0], s[1], s[2], s[3]);
            }
            return;
        }
        let at = |v: i32| ((v + 8192) >> 14).clamp(0, 255) as u8;
        for (((s, y), cb), cr) in all {
            let (u, v) = (s[0] as i32 - 128, s[2] as i32 - 128);
            let colour = self.y[1] * u + self.y[2] * v;
            y[0] = at(self.y[0] * (s[1] as i32 - self.black) + colour);
            y[1] = at(self.y[0] * (s[3] as i32 - self.black) + colour);
            *cb = at(self.cb[0] * u + self.cb[1] * v + (128 << 14));
            *cr = at(self.cr[0] * u + self.cr[1] * v + (128 << 14));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn shape(w: u32, h: u32, format: Pixels) -> Shape {
        Shape { w, h, format, bt709: true, full_range: false }
    }

    #[test]
    fn finds_changes() {
        let now = Instant::now();
        let mut p = Picture::new(shape(100, 70, Pixels::Rgb565), now);
        assert_eq!((p.cols, p.changed_at.len()), (4, 12));
        let stride = 208;
        let mut src = vec![0u8; stride * 70];
        let all = p.whole();
        assert!(unsafe { p.update(src.as_ptr(), stride, all, now) }.is_empty());
        src[69 * stride + 199] = 1; // the last pixel
        src[33 * stride + 64] = 2; // x 32, y 33
        src[200] = 9; // past the end of a row: not ours
        assert_eq!(unsafe { p.update(src.as_ptr(), stride, all, now) }, [5, 11]);
        assert_eq!(p.data[69 * 200 + 199], 1);
        assert_eq!(p.data[33 * 200 + 64], 2);
        src[0] = 1;
        src[50 * stride] = 1;
        let top = Rect { x: 0, y: 0, w: 1, h: 1 };
        assert_eq!(unsafe { p.update(src.as_ptr(), stride, top, now) }, [0]);
        let none = Rect { x: 0, y: 0, w: 0, h: 0 };
        assert!(unsafe { p.update(src.as_ptr(), stride, none, now) }.is_empty());
        assert_eq!(p.pixels(&Rect { x: 2, y: 1, w: 2, h: 2 }), Rect { x: 64, y: 32, w: 36, h: 38 });
    }

    #[test]
    fn covers_every_mark() {
        let cols = 40;
        let mut seed = 1u32;
        for density in [0, 1, 5, 20, 50, 90, 100] {
            for _ in 0..20 {
                let marked: Vec<bool> = (0..cols * 23)
                    .map(|_| {
                        seed = seed.wrapping_mul(1103515245).wrapping_add(12345);
                        (seed >> 16) % 100 < density
                    })
                    .collect();
                let rects = cover(&marked, cols, 8);
                assert!(rects.len() <= 8);
                for r in &rects {
                    assert!(r.right() <= cols && r.bottom() <= 23);
                }
                for (i, _) in marked.iter().enumerate().filter(|(_, m)| **m) {
                    let (x, y) = (i as u32 % cols, i as u32 / cols);
                    assert!(rects.iter().any(|r| r.x <= x && x < r.right() && r.y <= y && y < r.bottom()));
                }
            }
        }
    }

    #[test]
    fn far_apart_stays_apart() {
        let mut marked = vec![false; 40 * 23];
        marked[0] = true;
        marked[40 * 23 - 1] = true;
        assert_eq!(cover(&marked, 40, 8).len(), 2);
        assert_eq!(cover(&[true; 40 * 23], 40, 8), [Rect { x: 0, y: 0, w: 40, h: 23 }]);
    }

    /// Fill a small picture with one colour and read its planes back as RGB.
    fn round_trip(format: Pixels, bt709: bool, full: bool, bytes: [u8; 4], sharp: bool) -> [i32; 3] {
        let mut p = Picture::new(Shape { w: 34, h: 33, format, bt709, full_range: full }, Instant::now());
        p.data.as_chunks_mut::<4>().0.iter_mut().for_each(|c| c.copy_from_slice(&bytes));
        let mut out = Planes::default();
        out.fill(&p, p.whole(), sharp);
        for plane in [&out.y, &out.cb, &out.cr] {
            assert!(plane.iter().all(|v| v == &plane[0]));
        }
        let (y, cb, cr) = (out.y[0] as f64, out.cb[0] as f64 - 128.0, out.cr[0] as f64 - 128.0);
        let r = [y + 1.402 * cr, y - 0.344136 * cb - 0.714136 * cr, y + 1.772 * cb];
        r.map(|v| v.round().clamp(0.0, 255.0) as i32)
    }

    fn near(a: [i32; 3], b: [i32; 3], by: i32) {
        assert!(a.iter().zip(b).all(|(a, b)| (a - b).abs() <= by), "{a:?} is not {b:?}");
    }

    #[test]
    fn colours() {
        for sharp in [false, true] {
            // Red, white and black as BT.709 and BT.601, studio and full range (U Y V Y).
            near(round_trip(Pixels::Uyvy, true, false, [102, 63, 240, 63], sharp), [255, 0, 0], 3);
            near(round_trip(Pixels::Uyvy, false, false, [90, 81, 240, 81], sharp), [255, 0, 0], 3);
            near(round_trip(Pixels::Uyvy, true, false, [128, 235, 128, 235], sharp), [255, 255, 255], 0);
            near(round_trip(Pixels::Uyvy, true, false, [128, 16, 128, 16], sharp), [0, 0, 0], 0);
            near(round_trip(Pixels::Uyvy, false, true, [128, 200, 128, 200], sharp), [200, 200, 200], 0);
            near(round_trip(Pixels::Uyvy, true, true, [99, 54, 255, 54], sharp), [255, 0, 0], 3);
            for (v, rgb) in
                [(0xf800u16, [255, 0, 0]), (0x07e0, [0, 255, 0]), (0x001f, [0, 0, 255]), (0xffff, [255; 3]), (0, [0; 3])]
            {
                let [a, b] = v.to_le_bytes();
                near(round_trip(Pixels::Rgb565, false, true, [a, b, a, b], sharp), rgb, 2);
            }
        }
    }

    #[test]
    fn odd_sizes() {
        let mut p = Picture::new(shape(33, 1, Pixels::Rgb565), Instant::now());
        p.data.fill(0xff);
        let mut out = Planes::default();
        for sharp in [false, true] {
            out.fill(&p, p.whole(), sharp);
            assert!(out.y.len() == if sharp { 34 } else { 68 });
            assert!(out.y.iter().all(|v| *v == 255));
        }
    }
}
