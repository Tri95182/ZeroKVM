//! The socket to the app: docs/web-link.md, both ways.

use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::sync::mpsc::{Receiver, SyncSender, TrySendError, sync_channel};

pub const VERSION: u32 = 1;
const MAX_MESSAGE: usize = 4096;
const MAX_SIDE: u32 = 4096;
const MAX_BUFFERS: u32 = 16;
const MAX_SHARED: usize = 256 << 20;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Pixels {
    Uyvy,
    Rgb565,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Rect {
    pub x: u32,
    pub y: u32,
    pub w: u32,
    pub h: u32,
}

impl Rect {
    pub fn right(&self) -> u32 {
        self.x + self.w
    }
    pub fn bottom(&self) -> u32 {
        self.y + self.h
    }
    /// The smallest rectangle around both.
    pub fn around(&self, o: &Rect) -> Rect {
        let (x, y) = (self.x.min(o.x), self.y.min(o.y));
        Rect { x, y, w: self.right().max(o.right()) - x, h: self.bottom().max(o.bottom()) - y }
    }
    pub fn area(&self) -> u64 {
        self.w as u64 * self.h as u64
    }
}

/// What a picture's bytes mean.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Shape {
    pub w: u32,
    pub h: u32,
    pub format: Pixels,
    pub bt709: bool,
    pub full_range: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Frame {
    pub buffer: u32,
    pub serial: u32,
    pub shape: Shape,
    pub stride: u32,
    pub changed: Rect,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Who {
    Web,
    Device,
    None,
}

#[derive(Debug, PartialEq, Eq)]
pub enum FromApp {
    Hello(u32),
    Buffers {
        count: u32,
        size: usize,
    },
    Frame(Frame),
    /// A frame that makes no sense, but whose buffer can be given back.
    BadFrame {
        buffer: u32,
        serial: u32,
    },
    /// The fields after the word, still separated by tabs.
    Status(String),
    Keys(String),
    Control(Who),
    Password,
}

/// One message. None for one we don't know or that is malformed.
pub fn parse(text: &str) -> Option<FromApp> {
    let mut f = text.split('\t');
    let word = f.next()?;
    let f: Vec<&str> = f.collect();
    let num = |i: usize| -> Option<u32> { number(f.get(i)?) };
    Some(match word {
        "hello" => FromApp::Hello(num(0)?),
        "buffers" => {
            let (count, size) = (num(0)?, num(1)? as usize);
            let total = (count as usize).checked_mul(size)?;
            if count == 0 || count > MAX_BUFFERS || size == 0 || total > MAX_SHARED {
                return None;
            }
            FromApp::Buffers { count, size }
        }
        "frame" => {
            let (buffer, serial) = (num(0)?, num(1)?);
            match parse_frame(&f, buffer, serial) {
                Some(frame) => FromApp::Frame(frame),
                None => FromApp::BadFrame { buffer, serial },
            }
        }
        "status" if matches!(f.first(), Some(&("waiting" | "error"))) => FromApp::Status(fields(&f, 5)),
        "keys" if matches!(f.first(), Some(&("ready" | "asleep" | "off"))) => FromApp::Keys(fields(&f, 2)),
        "control" => FromApp::Control(match *f.first()? {
            "web" => Who::Web,
            "device" => Who::Device,
            "none" => Who::None,
            _ => return None,
        }),
        "password" => FromApp::Password,
        _ => return None,
    })
}

/// Exactly n fields: missing ones empty, extra ones dropped.
fn fields(f: &[&str], n: usize) -> String {
    let mut all: Vec<&str> = f.iter().take(n).copied().collect();
    all.resize(n, "");
    all.join("\t")
}

/// Decimal digits only: no sign, no spaces.
fn number(s: &str) -> Option<u32> {
    if s.bytes().all(|b| b.is_ascii_digit()) { s.parse().ok() } else { None }
}

fn parse_frame(f: &[&str], buffer: u32, serial: u32) -> Option<Frame> {
    let num = |i: usize| -> Option<u32> { number(f.get(i)?) };
    let flag = |i: usize| match f.get(i) {
        Some(&"0") => Some(false),
        Some(&"1") => Some(true),
        _ => None,
    };
    let (w, h, stride) = (num(2)?, num(3)?, num(4)?);
    let format = match *f.get(5)? {
        "uyvy" => Pixels::Uyvy,
        "rgb565" => Pixels::Rgb565,
        _ => return None,
    };
    if w == 0 || h == 0 || w > MAX_SIDE || h > MAX_SIDE || stride < w * 2 || stride > MAX_SIDE * 8 {
        return None;
    }
    if format == Pixels::Uyvy && !w.is_multiple_of(2) {
        return None;
    }
    let (x, y, cw, ch) = (num(8)?, num(9)?, num(10)?, num(11)?);
    if x.checked_add(cw)? > w || y.checked_add(ch)? > h {
        return None;
    }
    Some(Frame {
        buffer,
        serial,
        shape: Shape { w, h, format, bt709: flag(6)?, full_range: flag(7)? },
        stride,
        changed: Rect { x, y, w: cw, h: ch },
    })
}

impl Frame {
    /// Bytes the picture takes in its buffer.
    pub fn bytes(&self) -> usize {
        self.stride as usize * (self.shape.h as usize - 1) + self.shape.w as usize * 2
    }
}

/// The app's shared memory, read-only.
pub struct Shared {
    base: *const u8,
    len: usize,
    count: u32,
    size: usize,
}

// Only ever read, through the raw pointers `get` hands out.
unsafe impl Send for Shared {}

impl Shared {
    pub fn map(fd: OwnedFd, count: u32, size: usize) -> io::Result<Shared> {
        let bad = |why: &str| Err(io::Error::other(why.to_string()));
        let len = count as usize * size;
        let raw = fd.as_raw_fd();
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        if unsafe { libc::fstat(raw, &mut st) } < 0 {
            return Err(io::Error::last_os_error());
        }
        if st.st_mode & libc::S_IFMT != libc::S_IFREG || (st.st_size as u64) < len as u64 {
            return bad("the shared memory is smaller than it says");
        }
        // Without this seal the memory could shrink and reading it would kill us.
        let seals = unsafe { libc::fcntl(raw, libc::F_GET_SEALS) };
        if seals < 0 || seals & libc::F_SEAL_SHRINK == 0 {
            return bad("the shared memory isn't sealed");
        }
        let p = unsafe { libc::mmap(std::ptr::null_mut(), len, libc::PROT_READ, libc::MAP_SHARED, raw, 0) };
        if p == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        Ok(Shared { base: p as *const u8, len, count, size })
    }

    /// Where the frame's picture starts, if all of it lies inside its buffer.
    pub fn get(&self, frame: &Frame) -> Option<*const u8> {
        if frame.buffer >= self.count || frame.bytes() > self.size {
            return None;
        }
        Some(unsafe { self.base.add(frame.buffer as usize * self.size) })
    }

    pub fn has(&self, buffer: u32) -> bool {
        buffer < self.count
    }
}

impl Drop for Shared {
    fn drop(&mut self) {
        unsafe { libc::munmap(self.base as *mut _, self.len) };
    }
}

/// The app's end is gone, or we can't speak to it: without it there is nothing to do,
/// and the app lets go of every key when we end.
pub fn quit(code: i32) -> ! {
    std::process::exit(code)
}

/// Sends messages to the app, in order, without ever blocking the caller.
#[derive(Clone)]
pub struct ToApp(SyncSender<String>);

impl ToApp {
    pub fn send(&self, text: String) {
        match self.0.try_send(text) {
            Ok(()) => {}
            // Thousands of messages behind: the app hangs. Dropping one could leave a key down.
            Err(TrySendError::Full(_)) => quit(1),
            Err(TrySendError::Disconnected(_)) => quit(0),
        }
    }

    #[cfg(test)]
    pub fn fake() -> (ToApp, Receiver<String>) {
        let (tx, rx) = sync_channel(4096);
        (ToApp(tx), rx)
    }
}

pub struct Socket(OwnedFd);

impl Socket {
    /// File descriptor 3, if it is what the app gives us.
    pub fn from_app() -> io::Result<Socket> {
        let mut kind: libc::c_int = 0;
        let mut len = size_of::<libc::c_int>() as libc::socklen_t;
        let r = unsafe { libc::getsockopt(3, libc::SOL_SOCKET, libc::SO_TYPE, (&raw mut kind).cast(), &mut len) };
        if r < 0 || kind != libc::SOCK_SEQPACKET {
            return Err(io::Error::other("file descriptor 3 isn't the app's socket; the ZeroKVM app starts this program"));
        }
        unsafe { libc::fcntl(3, libc::F_SETFD, libc::FD_CLOEXEC) };
        Ok(Socket(unsafe { OwnedFd::from_raw_fd(3) }))
    }

    /// Start the thread that sends. The returned channel closes when it has sent all.
    pub fn sender(&self) -> io::Result<(ToApp, Receiver<()>)> {
        let fd = self.0.try_clone()?;
        let (tx, rx) = sync_channel::<String>(8192);
        let (done_tx, done_rx) = sync_channel(1);
        std::thread::Builder::new().name("to-app".into()).stack_size(64 << 10).spawn(move || {
            let _done = done_tx;
            for text in rx {
                loop {
                    let r = unsafe { libc::send(fd.as_raw_fd(), text.as_ptr().cast(), text.len(), libc::MSG_NOSIGNAL) };
                    if r >= 0 {
                        break;
                    }
                    if io::Error::last_os_error().kind() != io::ErrorKind::Interrupted {
                        quit(0);
                    }
                }
            }
        })?;
        Ok((ToApp(tx), done_rx))
    }

    /// Wait for a message. None when the app closed its end.
    pub fn receive(&self) -> Option<(String, Option<OwnedFd>)> {
        #[repr(align(8))]
        struct Control([u8; 128]);
        loop {
            let mut buf = [0u8; MAX_MESSAGE];
            let mut control = Control([0; 128]);
            let mut iov = libc::iovec { iov_base: buf.as_mut_ptr().cast(), iov_len: buf.len() };
            let mut msg: libc::msghdr = unsafe { std::mem::zeroed() };
            msg.msg_iov = &mut iov;
            msg.msg_iovlen = 1;
            msg.msg_control = control.0.as_mut_ptr().cast();
            msg.msg_controllen = control.0.len() as _;
            let n = unsafe { libc::recvmsg(self.0.as_raw_fd(), &mut msg, libc::MSG_CMSG_CLOEXEC) };
            if n < 0 && io::Error::last_os_error().kind() == io::ErrorKind::Interrupted {
                continue;
            }
            if n <= 0 {
                return None;
            }
            // Take every descriptor that came, so that none leaks; keep the first.
            let mut first = None;
            unsafe {
                let mut c = libc::CMSG_FIRSTHDR(&msg);
                while !c.is_null() {
                    if (*c).cmsg_level == libc::SOL_SOCKET && (*c).cmsg_type == libc::SCM_RIGHTS {
                        let bytes = (*c).cmsg_len as usize - libc::CMSG_LEN(0) as usize;
                        for i in 0..bytes / size_of::<libc::c_int>() {
                            let fd = libc::CMSG_DATA(c).cast::<libc::c_int>().add(i).read_unaligned();
                            let fd = OwnedFd::from_raw_fd(fd);
                            first.get_or_insert(fd);
                        }
                    }
                    c = libc::CMSG_NXTHDR(&msg, c);
                }
            }
            if msg.msg_flags & libc::MSG_TRUNC != 0 {
                continue;
            }
            if let Ok(text) = std::str::from_utf8(&buf[..n as usize]) {
                return Some((text.to_string(), first));
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ffi::CString;

    const GOOD: &str = "frame\t1\t77\t1280\t720\t2560\tuyvy\t1\t0\t10\t20\t30\t40";

    #[test]
    fn words() {
        assert_eq!(parse("hello\t1"), Some(FromApp::Hello(1)));
        assert_eq!(parse("hello\t1\tmore"), Some(FromApp::Hello(1)));
        assert_eq!(parse("password"), Some(FromApp::Password));
        assert_eq!(parse("control\tdevice"), Some(FromApp::Control(Who::Device)));
        assert_eq!(parse("buffers\t3\t1843200"), Some(FromApp::Buffers { count: 3, size: 1843200 }));
        assert_eq!(parse("status\twaiting\tNo signal"), Some(FromApp::Status("waiting\tNo signal\t\t\t".into())));
        assert_eq!(parse("keys\toff\tUnplugged\textra"), Some(FromApp::Keys("off\tUnplugged".into())));
    }

    #[test]
    fn nonsense() {
        for t in [
            "",
            "\t",
            "what",
            "hello",
            "hello\t",
            "hello\t-1",
            "hello\t+1",
            "hello\t 1",
            "hello\t99999999999",
            "control",
            "control\tme",
            "buffers\t0\t5",
            "buffers\t5",
            "buffers\t17\t10",
            "buffers\t16\t4294967295",
            "status\todd",
            "frame",
            "frame\t1",
            "frame\tx\t1",
        ] {
            assert_eq!(parse(t), None, "{t:?}");
        }
    }

    #[test]
    fn frames() {
        let Some(FromApp::Frame(f)) = parse(GOOD) else { panic!() };
        assert_eq!((f.buffer, f.serial, f.stride), (1, 77, 2560));
        assert_eq!(f.changed, Rect { x: 10, y: 20, w: 30, h: 40 });
        assert!(f.shape.bt709 && !f.shape.full_range);
        assert_eq!(f.bytes(), 2560 * 720);
        for (from, to) in [
            ("1280", "0"),
            ("1280", "1279"),
            ("1280", "5000"),
            ("2560", "2559"),
            ("uyvy", "nv12"),
            ("\t30\t", "\t1271\t"),
            ("\t30\t", "\t4294967295\t"),
            ("\t40", "\t701"),
            ("\t1\t0\t10", "\t2\t0\t10"),
        ] {
            assert_eq!(parse(&GOOD.replacen(from, to, 1)), Some(FromApp::BadFrame { buffer: 1, serial: 77 }), "{to}");
        }
    }

    fn memfd(size: i64, seals: i32) -> OwnedFd {
        let name = CString::new("t").unwrap();
        let fd = unsafe { libc::memfd_create(name.as_ptr(), libc::MFD_ALLOW_SEALING) };
        assert!(fd >= 0);
        unsafe {
            libc::ftruncate(fd, size);
            libc::fcntl(fd, libc::F_ADD_SEALS, seals);
            OwnedFd::from_raw_fd(fd)
        }
    }

    #[test]
    fn shared_memory() {
        let Some(FromApp::Frame(mut f)) = parse(GOOD) else { panic!() };
        let size = 2560 * 720;
        let both = libc::F_SEAL_SHRINK | libc::F_SEAL_GROW;
        assert!(Shared::map(memfd(size, both), 2, size as usize).is_err(), "too small");
        assert!(Shared::map(memfd(size * 2, 0), 2, size as usize).is_err(), "not sealed");
        let m = Shared::map(memfd(size * 2, both), 2, size as usize).unwrap();
        assert!(m.get(&f).is_some());
        f.buffer = 2;
        assert!(m.get(&f).is_none());
        f.buffer = 1;
        f.stride += 2;
        assert!(m.get(&f).is_none());
    }
}
