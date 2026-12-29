//! Takes the app's pictures, and gives each viewer what changed since they last got something.
//!
//! One thread owns all of it. A viewer has one message on its way at a time; until the page says it
//! drew that one, the squares that change are only noted. Then they go out as they look by then.

use crate::encode::{Encoder, Quality};
use crate::link::{Frame, Rect, Shared, ToApp};
use crate::picture::{Picture, cover};
use std::collections::HashMap;
use std::sync::mpsc::{Receiver, RecvTimeoutError};
use std::time::{Duration, Instant};
use tokio::sync::mpsc::Sender;
use tokio_tungstenite::tungstenite::{Bytes, Message};

pub enum Event {
    Buffers(Shared),
    Frame(Frame),
    BadFrame {
        buffer: u32,
        serial: u32,
    },
    /// The app has no picture; the fields of its message.
    Status(String),
    Join {
        id: u64,
        to_page: Sender<Message>,
    },
    Leave(u64),
    /// The page drew the message with this serial.
    Drawn {
        id: u64,
        serial: u32,
    },
}

/// Longest that a picture may sit in the app's buffer while nobody can take it.
const HOLD: Duration = Duration::from_millis(40);
/// No more than about 30 messages a second.
const PACE: Duration = Duration::from_millis(32);
/// A square that stood still this long gets its sharp version.
const STILL: Duration = Duration::from_millis(500);
const SHARP: Quality = Quality { level: 92, sharp: true };
const MAX_RECTS: usize = 8;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Tile {
    Sharp,
    /// The viewer has it, at low quality.
    Soft,
    /// The viewer doesn't have it.
    Old,
}

struct Viewer {
    to_page: Sender<Message>,
    tiles: Vec<Tile>,
    on_its_way: Option<Sent>,
    pace: Pacer,
}

struct Sent {
    serial: u32,
    at: Instant,
    bytes: usize,
    sharp: bool,
}

/// How much a viewer's connection takes, going by how soon the page has drawn things.
#[derive(Clone, Copy)]
struct Pacer {
    level: u8,
    /// Squares in one message of the sharp version, so that it never blocks movement for long.
    sharp_tiles: usize,
}

impl Pacer {
    fn new() -> Pacer {
        Pacer { level: 70, sharp_tiles: 240 }
    }

    fn drawn(&mut self, took: Duration, bytes: usize, sharp: bool) {
        let ms = took.as_millis();
        if sharp {
            if ms > 300 {
                self.sharp_tiles = (self.sharp_tiles / 2).max(40);
            } else if ms < 120 {
                self.sharp_tiles = (self.sharp_tiles * 2).min(1 << 16);
            }
            return;
        }
        self.level = match ms {
            300.. => self.level.saturating_sub(12),
            150..300 => self.level.saturating_sub(5),
            // A small message says little about a fast connection.
            0..90 if bytes > 12_000 => self.level + 2,
            _ => self.level,
        }
        .clamp(35, 82);
    }
}

struct Waiting {
    frame: Frame,
    since: Instant,
}

pub struct Video {
    encoder: Box<dyn Encoder>,
    to_app: ToApp,
    shared: Option<Shared>,
    /// The newest frame, still in the app's buffer.
    waiting: Option<Waiting>,
    picture: Option<Picture>,
    status: Option<String>,
    viewers: HashMap<u64, Viewer>,
    serial: u32,
    last: Instant,
    last_sharp: Instant,
}

impl Video {
    pub fn new(encoder: Box<dyn Encoder>, to_app: ToApp) -> Video {
        let past = Instant::now();
        Video {
            encoder,
            to_app,
            shared: None,
            waiting: None,
            picture: None,
            status: None,
            viewers: HashMap::new(),
            serial: 0,
            last: past,
            last_sharp: past,
        }
    }

    pub fn run(mut self, events: Receiver<Event>) {
        loop {
            let event = match self.next_deadline() {
                None => events.recv().map_err(|_| RecvTimeoutError::Disconnected),
                Some(at) => events.recv_timeout(at.saturating_duration_since(Instant::now())),
            };
            match event {
                Ok(e) => self.event(e, Instant::now()),
                Err(RecvTimeoutError::Timeout) => {}
                Err(RecvTimeoutError::Disconnected) => return,
            }
            while let Ok(e) = events.try_recv() {
                self.event(e, Instant::now());
            }
            self.work(Instant::now());
        }
    }

    fn event(&mut self, event: Event, now: Instant) {
        match event {
            Event::Buffers(shared) => {
                // What was in the old buffers is gone with them.
                self.waiting = None;
                self.shared = Some(shared);
            }
            Event::Frame(frame) => self.frame(frame, now),
            Event::BadFrame { buffer, serial } => self.done(buffer, serial),
            Event::Status(fields) => {
                self.drop_waiting();
                let text = format!("status\t{fields}");
                self.tell_all(&text);
                self.status = Some(text);
            }
            Event::Join { id, to_page } => {
                if let Some(status) = &self.status {
                    let _ = to_page.try_send(Message::text(status.clone()));
                }
                let tiles = self.picture.as_ref().map(|p| vec![Tile::Old; p.changed_at.len()]).unwrap_or_default();
                self.viewers.insert(id, Viewer { to_page, tiles, on_its_way: None, pace: Pacer::new() });
            }
            Event::Leave(id) => {
                self.viewers.remove(&id);
                if self.viewers.is_empty() {
                    // Nobody watches: give the memory back. The next viewer's first frame is taken whole.
                    self.drop_waiting();
                    self.picture = None;
                }
            }
            Event::Drawn { id, serial } => {
                if let Some(v) = self.viewers.get_mut(&id)
                    && let Some(sent) = v.on_its_way.take_if(|s| s.serial == serial)
                {
                    v.pace.drawn(now - sent.at, sent.bytes, sent.sharp);
                }
            }
        }
    }

    fn done(&self, buffer: u32, serial: u32) {
        if self.shared.as_ref().is_some_and(|s| s.has(buffer)) {
            self.to_app.send(format!("done\t{buffer}\t{serial}"));
        }
    }

    fn drop_waiting(&mut self) {
        if let Some(w) = self.waiting.take() {
            self.done(w.frame.buffer, w.frame.serial);
        }
    }

    fn frame(&mut self, mut frame: Frame, now: Instant) {
        if self.shared.as_ref().is_none_or(|s| s.get(&frame).is_none()) {
            return self.done(frame.buffer, frame.serial);
        }
        if self.status.take().is_some() {
            self.tell_all("picture");
        }
        if self.viewers.is_empty() {
            return self.done(frame.buffer, frame.serial);
        }
        let mut since = now;
        if let Some(old) = self.waiting.take() {
            // Never looked at: its changes are still to come, now from the newer one.
            if old.frame.shape == frame.shape {
                frame.changed =
                    if frame.changed.area() == 0 { old.frame.changed } else { frame.changed.around(&old.frame.changed) };
            }
            since = old.since;
            self.done(old.frame.buffer, old.frame.serial);
        }
        self.waiting = Some(Waiting { frame, since });
    }

    fn tell_all(&self, text: &str) {
        for v in self.viewers.values() {
            // A full queue means the page stopped reading; it is dropped by its own time limit.
            let _ = v.to_page.try_send(Message::text(text.to_string()));
        }
    }

    fn someone_ready(&self) -> bool {
        self.viewers.values().any(|v| v.on_its_way.is_none())
    }

    fn work(&mut self, now: Instant) {
        let paced = now >= self.last + PACE;
        if let Some(w) = &self.waiting
            && (now >= w.since + HOLD || (paced && self.someone_ready()))
        {
            self.take_in(now);
        }
        if paced && self.status.is_none() {
            self.send(now);
        }
    }

    /// Copy the waiting frame's changes to our picture and give the buffer back.
    fn take_in(&mut self, now: Instant) {
        let (Some(w), Some(shared)) = (self.waiting.take(), &self.shared) else { return };
        let frame = w.frame;
        let Some(src) = shared.get(&frame) else { return };
        let mut area = frame.changed;
        if self.picture.as_ref().is_none_or(|p| p.shape != frame.shape) {
            let p = Picture::new(frame.shape, now);
            for v in self.viewers.values_mut() {
                v.tiles = vec![Tile::Old; p.changed_at.len()];
            }
            area = p.whole();
            self.picture = Some(p);
        }
        let picture = self.picture.as_mut().expect("made above");
        // `get` checked that the whole picture lies inside the buffer.
        let changed = unsafe { picture.update(src, frame.stride as usize, area, now) };
        for v in self.viewers.values_mut() {
            for &i in &changed {
                v.tiles[i] = Tile::Old;
            }
        }
        self.done(frame.buffer, frame.serial);
    }

    /// One message, the same for everyone who is ready for one.
    fn send(&mut self, now: Instant) {
        let Some(picture) = &self.picture else { return };
        let count = picture.changed_at.len();
        let ready = || self.viewers.values().filter(|v| v.on_its_way.is_none());
        let still = |i: usize| now >= picture.changed_at[i] + STILL;
        let old = ready().any(|v| v.tiles.contains(&Tile::Old));

        let mut marked = vec![false; count];
        // The sharp version waits for movement to end, but not for ever.
        let mut sharp = !old || now >= self.last_sharp + STILL;
        if sharp {
            let mut left = ready().map(|v| v.pace.sharp_tiles).min().unwrap_or(0);
            for (i, m) in marked.iter_mut().enumerate() {
                if left > 0 && still(i) && ready().any(|v| v.tiles[i] == Tile::Soft) {
                    *m = true;
                    left -= 1;
                }
            }
            sharp = marked.contains(&true);
        }
        if !sharp {
            if !old {
                return;
            }
            for v in ready() {
                for (m, t) in marked.iter_mut().zip(&v.tiles) {
                    *m |= *t == Tile::Old;
                }
            }
        }
        let quality = if sharp {
            self.last_sharp = now;
            SHARP
        } else {
            Quality { level: ready().map(|v| v.pace.level).min().unwrap_or(70), sharp: false }
        };

        let rects = cover(&marked, picture.cols, MAX_RECTS);
        self.serial = self.serial.wrapping_add(1);
        let message = match message(&mut *self.encoder, picture, &rects, self.serial, quality) {
            Ok(m) => Bytes::from(m),
            Err(e) => {
                eprintln!("zerokvm-web: can't make a JPEG: {e}");
                crate::link::quit(1);
            }
        };
        let cols = picture.cols;
        let sent_at = Instant::now();
        for v in self.viewers.values_mut().filter(|v| v.on_its_way.is_none()) {
            // If this fails the page is gone or stuck, and will be dropped.
            let _ = v.to_page.try_send(Message::Binary(message.clone()));
            for r in &rects {
                for y in r.y..r.bottom() {
                    let row = (y * cols) as usize;
                    v.tiles[row + r.x as usize..row + r.right() as usize].fill(if sharp { Tile::Sharp } else { Tile::Soft });
                }
            }
            v.on_its_way = Some(Sent { serial: self.serial, at: sent_at, bytes: message.len(), sharp });
        }
        self.last = now;
    }

    /// When to look again if nothing happens. None: only when something does.
    fn next_deadline(&self) -> Option<Instant> {
        let mut at: Option<Instant> = None;
        let mut by = |t: Instant| at = Some(at.map_or(t, |a| a.min(t)));
        if let Some(w) = &self.waiting {
            by(w.since + HOLD);
            if self.someone_ready() {
                by(self.last + PACE);
            }
        }
        if let (Some(p), None) = (&self.picture, &self.status) {
            for v in self.viewers.values().filter(|v| v.on_its_way.is_none()) {
                for (t, changed) in v.tiles.iter().zip(&p.changed_at) {
                    match t {
                        Tile::Sharp => {}
                        Tile::Soft => by((*changed + STILL).max(self.last + PACE)),
                        Tile::Old => by(self.last + PACE),
                    }
                }
            }
        }
        at
    }
}

/// Numbers are little-endian. Head: u8 1, u8 how many pieces, u16 0, u32 serial, u16 width and height
/// of the whole picture. Each piece: u16 x, y, w, h, u32 bytes. Then the JPEGs, in order.
fn message(
    encoder: &mut dyn Encoder,
    picture: &Picture,
    rects: &[Rect],
    serial: u32,
    quality: Quality,
) -> Result<Vec<u8>, String> {
    let heads = 12 + 12 * rects.len();
    let mut out = Vec::with_capacity(64 << 10);
    out.extend([1, rects.len() as u8, 0, 0]);
    out.extend(serial.to_le_bytes());
    out.extend((picture.shape.w as u16).to_le_bytes());
    out.extend((picture.shape.h as u16).to_le_bytes());
    out.resize(heads, 0);
    for (i, r) in rects.iter().enumerate() {
        let r = picture.pixels(r);
        let start = out.len();
        encoder.encode(picture, r, quality, &mut out)?;
        let size = (out.len() - start) as u32;
        let head = &mut out[12 + 12 * i..24 + 12 * i];
        for (to, v) in head.as_chunks_mut::<2>().0.iter_mut().zip([r.x, r.y, r.w, r.h]) {
            to.copy_from_slice(&(v as u16).to_le_bytes());
        }
        head[8..].copy_from_slice(&size.to_le_bytes());
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::link::{Pixels, Shape};
    use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
    use tokio::sync::mpsc::{Receiver as PageRx, channel};

    /// Writes down what it was asked for.
    struct Fake;
    impl Encoder for Fake {
        fn encode(&mut self, _: &Picture, _: Rect, q: Quality, out: &mut Vec<u8>) -> Result<(), String> {
            out.push(q.sharp as u8);
            Ok(())
        }
    }

    const W: u32 = 128;
    const H: u32 = 64;
    const SIZE: usize = (W * H * 2) as usize;

    struct Rig {
        video: Video,
        app: std::sync::mpsc::Receiver<String>,
        fd: OwnedFd,
        now: Instant,
    }

    impl Rig {
        fn new() -> Rig {
            let (to_app, app) = ToApp::fake();
            let mut video = Video::new(Box::new(Fake), to_app);
            let fd = unsafe { OwnedFd::from_raw_fd(libc::memfd_create(c"t".as_ptr(), libc::MFD_ALLOW_SEALING)) };
            unsafe {
                libc::ftruncate(fd.as_raw_fd(), SIZE as i64 * 2);
                libc::fcntl(fd.as_raw_fd(), libc::F_ADD_SEALS, libc::F_SEAL_SHRINK);
            }
            let now = Instant::now() + Duration::from_secs(1);
            video.event(Event::Buffers(Shared::map(fd.try_clone().unwrap(), 2, SIZE).unwrap()), now);
            Rig { video, app, fd, now }
        }
        fn join(&mut self, id: u64) -> PageRx<Message> {
            let (to_page, rx) = channel(64);
            self.video.event(Event::Join { id, to_page }, self.now);
            rx
        }
        fn poke(&self, buffer: u32, x: u32, y: u32, value: u8) {
            let at = buffer as usize * SIZE + ((y * W + x) * 2) as usize;
            assert_eq!(unsafe { libc::pwrite(self.fd.as_raw_fd(), [value].as_ptr().cast(), 1, at as i64) }, 1);
        }
        fn frame(&mut self, buffer: u32, serial: u32, changed: Rect) {
            let shape = Shape { w: W, h: H, format: Pixels::Rgb565, bt709: false, full_range: false };
            self.video.event(Event::Frame(Frame { buffer, serial, shape, stride: W * 2, changed }), self.now);
        }
        fn after(&mut self, ms: u64) {
            self.now += Duration::from_millis(ms);
            self.video.work(self.now);
        }
        fn app_said(&self) -> Vec<String> {
            self.app.try_iter().collect()
        }
    }

    const ALL: Rect = Rect { x: 0, y: 0, w: W, h: H };

    /// Serial, sharp, and the pieces' places.
    fn got(rx: &mut PageRx<Message>) -> Option<(u32, bool, Vec<[u16; 4]>)> {
        let Ok(Message::Binary(b)) = rx.try_recv() else { return None };
        let n = b[1] as usize;
        let u16s = |at: usize| u16::from_le_bytes([b[at], b[at + 1]]);
        assert_eq!((u16s(8), u16s(10)), (W as u16, H as u16));
        let rects = (0..n).map(|i| [0, 2, 4, 6].map(|o| u16s(12 + 12 * i + o))).collect();
        Some((u32::from_le_bytes(b[4..8].try_into().unwrap()), b[12 + 12 * n] == 1, rects))
    }

    #[test]
    fn one_at_a_time_and_nothing_lost() {
        let mut r = Rig::new();
        let mut page = r.join(1);
        r.frame(0, 10, ALL);
        r.after(0);
        assert_eq!(r.app_said(), ["done\t0\t10"]);
        let (first, sharp, rects) = got(&mut page).unwrap();
        assert!(!sharp);
        assert_eq!(rects, [[0, 0, 128, 64]]);

        // Two changes while the first message is on its way.
        r.poke(1, 0, 0, 5);
        r.frame(1, 11, Rect { x: 0, y: 0, w: 1, h: 1 });
        r.after(50);
        assert_eq!(r.app_said(), ["done\t1\t11"], "given back though nobody was ready");
        r.poke(0, 0, 0, 5);
        r.poke(0, 100, 40, 6);
        r.frame(0, 12, Rect { x: 100, y: 40, w: 1, h: 1 });
        r.after(50);
        assert!(got(&mut page).is_none());

        r.video.event(Event::Drawn { id: 1, serial: first + 9 }, r.now);
        r.after(50);
        assert!(got(&mut page).is_none(), "the wrong serial frees nothing");
        r.video.event(Event::Drawn { id: 1, serial: first }, r.now);
        r.after(0);
        let (_, _, rects) = got(&mut page).unwrap();
        assert_eq!(rects.len(), 2);
        assert!(rects.contains(&[0, 0, 32, 32]) && rects.contains(&[96, 32, 32, 32]));
    }

    #[test]
    fn newer_replaces_older() {
        let mut r = Rig::new();
        let mut page = r.join(1);
        r.frame(0, 1, ALL);
        r.after(0);
        let (s, ..) = got(&mut page).unwrap();
        r.app_said();
        r.frame(1, 2, Rect { x: 0, y: 0, w: 1, h: 1 });
        r.poke(0, 0, 0, 7);
        r.frame(0, 3, Rect { x: 64, y: 0, w: 1, h: 1 });
        assert_eq!(r.app_said(), ["done\t1\t2"]);
        r.video.event(Event::Drawn { id: 1, serial: s }, r.now);
        r.after(33);
        let (_, _, rects) = got(&mut page).unwrap();
        assert_eq!(rects, [[0, 0, 32, 32]], "the older one's change, as the newer one has it");
    }

    #[test]
    fn sharp_when_still() {
        let mut r = Rig::new();
        let mut page = r.join(1);
        r.frame(0, 1, ALL);
        r.after(0);
        let (s, ..) = got(&mut page).unwrap();
        r.video.event(Event::Drawn { id: 1, serial: s }, r.now);
        r.after(400);
        assert!(got(&mut page).is_none());
        assert!(r.video.next_deadline().is_some());
        r.after(100);
        let (s, sharp, _) = got(&mut page).unwrap();
        assert!(sharp);
        r.video.event(Event::Drawn { id: 1, serial: s }, r.now);
        r.after(1000);
        assert!(got(&mut page).is_none());
        assert!(r.video.next_deadline().is_none(), "nothing left to do: sleep");

        // Someone new gets everything, and the first viewer nothing.
        let mut second = r.join(2);
        r.after(100);
        assert_eq!(got(&mut second).unwrap().2, [[0, 0, 128, 64]]);
    }

    #[test]
    fn status_and_nobody() {
        let mut r = Rig::new();
        r.frame(0, 1, ALL);
        assert_eq!(r.app_said(), ["done\t0\t1"], "nobody watches");
        r.video.event(Event::Status("waiting\tNo signal\t\t\t".into()), r.now);
        let mut page = r.join(1);
        assert_eq!(page.try_recv().unwrap().into_text().unwrap(), "status\twaiting\tNo signal\t\t\t");
        r.frame(0, 2, Rect { x: 0, y: 0, w: 0, h: 0 });
        assert_eq!(page.try_recv().unwrap().into_text().unwrap(), "picture");
        r.after(0);
        assert_eq!(got(&mut page).unwrap().2, [[0, 0, 128, 64]], "the first one is taken whole");
        r.app_said();
        r.frame(1, 3, ALL);
        r.video.event(Event::Leave(1), r.now);
        assert_eq!(r.app_said(), ["done\t1\t3"]);
        assert!(r.video.picture.is_none());
    }

    #[test]
    fn frames_outside_their_buffer() {
        let mut r = Rig::new();
        let _page = r.join(1);
        let shape = Shape { w: W, h: H * 2, format: Pixels::Rgb565, bt709: false, full_range: false };
        r.video.event(Event::Frame(Frame { buffer: 1, serial: 4, shape, stride: W * 2, changed: ALL }), r.now);
        r.after(100);
        assert_eq!(r.app_said(), ["done\t1\t4"]);
        r.frame(2, 5, ALL);
        r.after(100);
        assert!(r.app_said().is_empty() && r.video.picture.is_none());
    }

    #[test]
    fn pacing() {
        let mut p = Pacer::new();
        for _ in 0..20 {
            p.drawn(Duration::from_millis(400), 50_000, false);
        }
        assert_eq!(p.level, 35);
        for _ in 0..50 {
            p.drawn(Duration::from_millis(30), 50_000, false);
        }
        assert_eq!(p.level, 82);
        p.drawn(Duration::from_millis(500), 50_000, true);
        assert_eq!(p.sharp_tiles, 120);
    }
}
