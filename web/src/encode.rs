//! Picture to JPEG.

use crate::link::Rect;
use crate::picture::{Chroma, Picture, Planes};

/// How good a piece of the picture must look.
#[derive(Clone, Copy, Debug)]
pub struct Quality {
    /// 1 to 100, as JPEG programs count it.
    pub level: u8,
    /// Keep all the colour detail there is: for a picture that stands still.
    pub sharp: bool,
}

/// Anything that turns a part of the picture into a baseline JPEG. `area` starts on a multiple of
/// 32 pixels both ways, and reaches one or the picture's edge. The JPEG is added to `out`.
pub trait Encoder: Send {
    fn encode(&mut self, picture: &Picture, area: Rect, quality: Quality, out: &mut Vec<u8>) -> Result<(), String>;
}

/// libjpeg-turbo, on the processor.
pub struct Turbo {
    jpeg: turbojpeg::Compressor,
    planes: Planes,
}

impl Turbo {
    pub fn new() -> Result<Turbo, String> {
        Ok(Turbo { jpeg: turbojpeg::Compressor::new().map_err(|e| e.to_string())?, planes: Planes::default() })
    }
}

impl Encoder for Turbo {
    fn encode(&mut self, picture: &Picture, area: Rect, quality: Quality, out: &mut Vec<u8>) -> Result<(), String> {
        let fail = |e: turbojpeg::Error| e.to_string();
        let p = &mut self.planes;
        p.fill(picture, area, quality.sharp);
        self.jpeg.set_quality(quality.level.clamp(1, 100) as i32).map_err(fail)?;
        let subsamp = match p.kind {
            Chroma::Quarter => turbojpeg::Subsamp::Sub2x2,
            Chroma::Half => turbojpeg::Subsamp::Sub2x1,
            Chroma::Full => turbojpeg::Subsamp::None,
        };
        let image = turbojpeg::YuvPlanesImage {
            y_plane: &p.y[..],
            u_plane: &p.cb[..],
            v_plane: &p.cr[..],
            width: area.w as usize,
            height: area.h as usize,
            y_stride: p.y_stride,
            u_stride: p.c_stride,
            v_stride: p.c_stride,
            subsamp,
        };
        // The library's worst case is several times what a JPEG takes, so it uses its own buffer.
        let jpeg = self.jpeg.compress_yuv_planes_to_owned(&image).map_err(fail)?;
        out.extend_from_slice(&jpeg);
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::link::{Pixels, Shape};
    use std::time::Instant;

    #[test]
    fn every_size_gives_a_jpeg() {
        let mut e = Turbo::new().unwrap();
        for (w, h, format) in
            [(2, 1, Pixels::Uyvy), (1, 1, Pixels::Rgb565), (799, 601, Pixels::Rgb565), (1366, 768, Pixels::Uyvy)]
        {
            let p = Picture::new(Shape { w, h, format, bt709: true, full_range: false }, Instant::now());
            for sharp in [false, true] {
                let mut out = Vec::new();
                e.encode(&p, p.whole(), Quality { level: 80, sharp }, &mut out).unwrap();
                let head = turbojpeg::read_header(&out).unwrap();
                assert_eq!((head.width as u32, head.height as u32), (w, h));
            }
        }
    }

    /// `cargo test --release speed -- --ignored --nocapture`
    #[test]
    #[ignore]
    fn speed() {
        let mut e = Turbo::new().unwrap();
        for format in [Pixels::Uyvy, Pixels::Rgb565] {
            let mut p = Picture::new(Shape { w: 1280, h: 720, format, bt709: true, full_range: false }, Instant::now());
            for (i, b) in p.data.iter_mut().enumerate() {
                *b = if (i / 14 + i / 2560 / 9) % 3 == 0 { 60 } else { 200 };
            }
            for quality in [Quality { level: 70, sharp: false }, Quality { level: 92, sharp: true }] {
                let mut out = Vec::new();
                let t = Instant::now();
                for _ in 0..20 {
                    out.clear();
                    e.encode(&p, p.whole(), quality, &mut out).unwrap();
                }
                println!("{format:?} {quality:?}: {:?} a picture, {} KB", t.elapsed() / 20, out.len() / 1024);
            }
        }
    }
}
