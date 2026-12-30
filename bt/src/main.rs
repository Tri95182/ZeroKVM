//! ZeroKVM's Bluetooth keyboard and mouse. The app starts it and talks to it over file
//! descriptor 3: docs/bt-link.md. One thread, one poll loop.

mod ble;
mod gatt;
mod map;

use ble::Ble;
use std::os::fd::RawFd;
use std::path::PathBuf;
use std::time::{Duration, Instant};

const LINK: RawFd = 3;
/// A host that hasn't asked for keys by then gets a nudge: see `Ble::nudge`.
const UNHEARD: Duration = Duration::from_secs(10);
/// Turning the radio on takes a moment.
const POWER: Duration = Duration::from_secs(4);
const BATTERY: Duration = Duration::from_secs(60);
/// Movement goes out no quicker than most hosts fetch it; what comes sooner is added up.
const PACE: Duration = Duration::from_millis(12);

/// A Bluetooth device BlueZ knows.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Device {
    /// BlueZ's object path, `/org/bluez/hci0/dev_..`.
    pub path: String,
    pub address: String,
    pub name: String,
    pub icon: String,
    pub modalias: String,
    pub paired: bool,
    pub connected: bool,
}

/// What a pairing host asks of the user.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Ask {
    /// Both show this code: do they match?
    Confirm(u32),
    /// Type this code on the host.
    Show(u32),
    /// Type the code the host shows, here.
    Enter,
    /// No code: pair with this host?
    Allow,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Event {
    Ready,
    Power(bool),
    Devices,
    Connected(String),
    Disconnected(String),
    Listening(bool),
    Leds(u8),
    Pairing { device: String, ask: Ask },
    Paired(String),
    Moved(String, String),
    PairCancelled,
    AdvertEnded,
    Failed(String),
}

#[derive(Clone, Debug, PartialEq)]
struct Host {
    address: String,
    name: String,
}

/// Movement that waits for its turn.
#[derive(Clone, Copy, Debug, PartialEq)]
enum Motion {
    Moved { buttons: u8, dx: i32, dy: i32 },
    Place([u8; 6]),
}

struct App {
    ble: Ble,
    file: Option<PathBuf>,
    /// The one used last comes first.
    hosts: Vec<Host>,
    pairing: bool,
    ready: bool,
    asked: bool,
    turned_on: bool,
    /// The time the radio has to come on.
    power_by: Option<Instant>,
    unheard_by: Option<Instant>,
    battery_by: Instant,
    motion: Option<Motion>,
    buttons: u8,
    sent: Instant,
    said: String,
}

fn say(text: &str) {
    // SAFETY: the pointer and length are of a live string. A full socket or a gone app is fine.
    unsafe { libc::send(LINK, text.as_ptr().cast(), text.len(), libc::MSG_NOSIGNAL) };
}

/// Names come from outside: no tabs or control characters, and not too long.
fn clean(name: &str) -> String {
    name.chars().filter(|c| !c.is_control()).take(40).collect()
}

fn load(file: Option<&PathBuf>) -> Vec<Host> {
    let text = file.and_then(|f| std::fs::read_to_string(f).ok()).unwrap_or_default();
    let host = |l: &str| l.split_once('\t').map(|(a, n)| Host { address: a.into(), name: clean(n) });
    text.lines().filter_map(host).collect()
}

impl App {
    fn new(ble: Ble, file: Option<PathBuf>) -> App {
        let hosts = load(file.as_ref());
        let now = Instant::now();
        App {
            ble,
            file,
            hosts,
            pairing: false,
            ready: false,
            asked: false,
            turned_on: false,
            power_by: None,
            unheard_by: None,
            battery_by: now,
            motion: None,
            buttons: 0,
            sent: now - PACE,
            said: String::new(),
        }
    }

    fn save(&self) {
        let Some(file) = &self.file else { return };
        let text: String = self.hosts.iter().map(|h| format!("{}\t{}\n", h.address, h.name)).collect();
        let new = file.with_extension("new");
        let done = std::fs::create_dir_all(file.parent().unwrap_or(file))
            .and_then(|()| std::fs::write(&new, text))
            .and_then(|()| std::fs::rename(&new, file));
        if let Err(e) = done {
            eprintln!("zerokvm-bt: can't keep the list of computers: {e}");
        }
    }

    /// Tell the link which of BlueZ's devices are ours.
    fn sync_hosts(&mut self) {
        let ours = |a: &str| self.hosts.iter().any(|h| h.address == a);
        let paths = self.ble.devices().iter().filter(|d| d.paired && ours(&d.address)).map(|d| d.path.clone()).collect();
        self.ble.set_hosts(paths);
    }

    fn device(&self, path: &str) -> Option<Device> {
        self.ble.devices().iter().find(|d| d.path == path).cloned()
    }

    fn known(&self) -> bool {
        self.ble.devices().iter().any(|d| d.paired && self.hosts.iter().any(|h| h.address == d.address))
    }

    fn event(&mut self, e: Event) {
        match e {
            Event::Ready => {
                self.ready = true;
                self.sync_hosts();
                self.invite();
            }
            Event::Power(on) => {
                if on {
                    self.power_by = None;
                    self.sync_hosts();
                    self.invite();
                } else if !self.turned_on && !self.ready {
                    // Only at the start: later on it was the user, somewhere else.
                    self.turned_on = true;
                    self.power_by = Some(Instant::now() + POWER);
                    self.ble.power(true);
                }
            }
            Event::Devices => self.sync_hosts(),
            Event::Connected(path) => {
                if let Some(d) = self.device(&path)
                    && let Some(i) = self.hosts.iter().position(|h| h.address == d.address)
                {
                    self.hosts[..=i].rotate_right(1);
                    self.hosts[0].name = clean(&d.name);
                    self.save();
                    self.battery_by = Instant::now();
                }
            }
            Event::Disconnected(_) => {
                self.motion = None;
                self.buttons = 0;
                self.ask(None);
                self.invite();
            }
            Event::Pairing { device, ask } => {
                let name = self.device(&device).map(|d| if d.name.is_empty() { d.address } else { d.name });
                self.ask(Some((ask, clean(&name.unwrap_or_default()))));
            }
            Event::Paired(path) => {
                let Some(d) = self.device(&path) else { return };
                self.ble.trust(&path);
                self.hosts.retain(|h| h.address != d.address);
                self.hosts.insert(0, Host { address: d.address, name: clean(&d.name) });
                self.save();
                self.sync_hosts();
                self.pair(false);
            }
            Event::Moved(from, to) => {
                if let Some(h) = self.hosts.iter_mut().find(|h| h.address == from) {
                    h.address = to;
                    self.save();
                    self.sync_hosts();
                }
            }
            Event::PairCancelled => self.ask(None),
            Event::AdvertEnded => {
                if self.pairing {
                    self.pair(false);
                } else {
                    self.invite();
                }
            }
            Event::Failed(why) => {
                say(&format!("failed\t{why}"));
                std::process::exit(1);
            }
            Event::Listening(_) | Event::Leds(_) => {}
        }
    }

    fn ask(&mut self, what: Option<(Ask, String)>) {
        if what.is_none() && !self.asked {
            return;
        }
        self.asked = what.is_some();
        say(&match what {
            None => "ask\tnone".to_string(),
            Some((Ask::Confirm(c), n)) => format!("ask\tconfirm\t{c:06}\t{n}"),
            Some((Ask::Show(c), n)) => format!("ask\tshow\t{c:06}\t{n}"),
            Some((Ask::Enter, n)) => format!("ask\tenter\t\t{n}"),
            Some((Ask::Allow, n)) => format!("ask\tallow\t\t{n}"),
        });
    }

    /// Let a paired computer come back.
    fn invite(&mut self) {
        if !self.pairing && self.known() && self.ble.connected().is_none() {
            self.ble.reconnect(true);
        }
    }

    fn pair(&mut self, on: bool) {
        self.pairing = on;
        if on && let Some(p) = self.ble.connected().map(String::from) {
            self.ble.disconnect(&p);
        }
        self.ble.pair(on);
        if !on {
            self.ask(None);
            self.invite();
        }
    }

    fn forget(&mut self) {
        self.pair(false);
        self.ble.reconnect(false);
        for d in self.ble.devices().to_vec() {
            if self.hosts.iter().any(|h| h.address == d.address) {
                self.ble.forget(&d.path);
            }
        }
        self.hosts.clear();
        self.save();
        self.sync_hosts();
    }

    /// A message from the app.
    fn told(&mut self, text: &str) {
        let f: Vec<&str> = text.split('\t').collect();
        let on = f.get(1) == Some(&"1");
        match f[0] {
            "pair" => self.pair(on),
            "answer" => {
                self.ble.answer(on);
                self.ask(None);
            }
            "code" => {
                if let Some(c) = f.get(1).and_then(|c| c.parse().ok()).filter(|c| *c < 1_000_000) {
                    self.ble.passkey(c);
                    self.ask(None);
                }
            }
            "forget" => self.forget(),
            "report" => {
                if let (Some(kind), Some(b)) = (f.get(1), f.get(2).and_then(|h| bytes(h))) {
                    self.report(kind, &b);
                }
            }
            _ => {}
        }
    }

    fn report(&mut self, kind: &str, b: &[u8]) {
        match (kind, b.len()) {
            ("K", 8) => {
                self.flush_motion();
                self.ble.send(gatt::KEYBOARD, b);
            }
            ("R", 4) => {
                let (dx, dy) = (b[1] as i8 as i32, b[2] as i8 as i32);
                if b[0] != self.buttons || b[3] != 0 {
                    self.flush_motion();
                    self.now(gatt::MOUSE, b);
                    return;
                }
                match &mut self.motion {
                    Some(Motion::Moved { dx: x, dy: y, .. }) => {
                        *x += dx;
                        *y += dy;
                    }
                    _ => {
                        self.flush_motion();
                        self.motion = Some(Motion::Moved { buttons: b[0], dx, dy });
                    }
                }
            }
            ("M", 6) => {
                if b[0] != self.buttons || b[5] != 0 {
                    // Its place is in this one too.
                    if !matches!(self.motion, Some(Motion::Place(_))) {
                        self.flush_motion();
                    }
                    self.motion = None;
                    self.now(gatt::POINT, b);
                    return;
                }
                if !matches!(self.motion, Some(Motion::Place(_))) {
                    self.flush_motion();
                }
                self.motion = b.try_into().ok().map(Motion::Place);
            }
            _ => {}
        }
        self.step();
    }

    fn now(&mut self, path: &str, b: &[u8]) {
        self.buttons = b[0];
        self.sent = Instant::now();
        self.ble.send(path, b);
    }

    fn flush_motion(&mut self) {
        while self.motion.is_some() {
            self.send_motion();
        }
    }

    /// Send what moved, as much of it as one report takes.
    fn send_motion(&mut self) {
        match self.motion.take() {
            Some(Motion::Moved { buttons, dx, dy }) => {
                let (x, y) = (dx.clamp(-127, 127), dy.clamp(-127, 127));
                self.now(gatt::MOUSE, &[buttons, x as u8, y as u8, 0]);
                if (dx, dy) != (x, y) {
                    self.motion = Some(Motion::Moved { buttons, dx: dx - x, dy: dy - y });
                }
            }
            Some(Motion::Place(b)) => self.now(gatt::POINT, &b),
            None => {}
        }
    }

    fn step(&mut self) {
        if self.motion.is_some() && self.sent.elapsed() >= PACE {
            self.send_motion();
        }
    }

    /// Timed work, and the state if it changed. Returns when to come back.
    fn tick(&mut self) -> Option<Duration> {
        let now = Instant::now();
        self.step();
        if self.power_by.is_some_and(|t| now >= t) {
            self.power_by = None;
        }
        match (self.ble.unheard(), self.unheard_by) {
            (true, None) => self.unheard_by = Some(now + UNHEARD),
            (true, Some(t)) if now >= t => {
                self.unheard_by = None;
                self.ble.nudge();
            }
            (false, Some(_)) => self.unheard_by = None,
            _ => {}
        }
        let here = self.ble.connected().is_some();
        if here && now >= self.battery_by {
            self.battery_by = now + BATTERY;
            if let Some(p) = battery() {
                self.ble.battery(p);
            }
        }
        self.say_state();
        [
            self.motion.map(|_| self.sent + PACE),
            self.power_by,
            self.unheard_by.or(self.ble.unheard().then_some(now + UNHEARD)),
            here.then_some(self.battery_by),
        ]
        .into_iter()
        .flatten()
        .min()
        .map(|t| t.saturating_duration_since(now) + Duration::from_millis(1))
    }

    fn say_state(&mut self) {
        let last = self.hosts.first().map(|h| h.name.clone()).unwrap_or_default();
        let s = if !self.ble.powered() {
            if self.power_by.is_some() || !self.ready {
                return; // still coming up
            }
            "state\toff\t".to_string()
        } else if !self.ready {
            return;
        } else if self.pairing {
            format!("state\tpairing\t{}", clean(self.ble.name()))
        } else if self.ble.connected().is_some() {
            format!("state\t{}\t{last}", if self.ble.reaches() { "ready" } else { "connected" })
        } else if self.known() {
            format!("state\twaiting\t{last}")
        } else {
            "state\tidle\t".to_string()
        };
        if s != self.said {
            say(&s);
            self.said = s;
        }
    }

    fn stop(&mut self) {
        // Nothing stays pressed on the computer.
        self.ble.send(gatt::KEYBOARD, &[0; 8]);
        if self.buttons != 0 {
            self.ble.send(gatt::MOUSE, &[0; 4]);
        }
        if let Some(p) = self.ble.connected().map(String::from) {
            self.ble.disconnect(&p);
        }
        self.ble.stop();
        if self.turned_on && self.ble.powered() {
            self.ble.power(false);
        }
        for _ in 0..50 {
            if !self.ble.wants_write() {
                break;
            }
            std::thread::sleep(Duration::from_millis(10));
            self.ble.flush();
        }
    }
}

fn bytes(hex: &str) -> Option<Vec<u8>> {
    if !hex.is_ascii() || !hex.len().is_multiple_of(2) || hex.len() > 16 {
        return None;
    }
    (0..hex.len()).step_by(2).map(|i| u8::from_str_radix(&hex[i..i + 2], 16).ok()).collect()
}

/// This device's own charge.
fn battery() -> Option<u8> {
    std::fs::read_dir("/sys/class/power_supply").ok()?.flatten().find_map(|e| {
        let read = |n| std::fs::read_to_string(e.path().join(n)).ok();
        (read("type")?.trim() == "Battery").then(|| read("capacity")?.trim().parse().ok())?
    })
}

/// The next message from the app: None if there is none now, an error once it is gone.
fn receive() -> Result<Option<String>, ()> {
    let mut b = [0u8; 256];
    // SAFETY: the buffer is ours and its size is right.
    let n = unsafe { libc::recv(LINK, b.as_mut_ptr().cast(), b.len(), libc::MSG_DONTWAIT) };
    if n > 0 {
        return Ok(Some(String::from_utf8_lossy(&b[..n as usize]).into_owned()));
    }
    let again = matches!(std::io::Error::last_os_error().raw_os_error(), Some(libc::EAGAIN | libc::EINTR));
    if n < 0 && again { Ok(None) } else { Err(()) }
}

fn main() {
    // SAFETY: a plain query about a descriptor.
    if unsafe { libc::fcntl(LINK, libc::F_GETFD) } < 0 {
        eprintln!("The ZeroKVM app starts this program.");
        std::process::exit(2);
    }
    // SAFETY: only sets a flag, so nothing started from here could keep the link open.
    unsafe { libc::fcntl(LINK, libc::F_SETFD, libc::FD_CLOEXEC) };
    let ble = match Ble::system() {
        Ok(b) => b,
        Err(why) => {
            say(&format!("failed\t{why}"));
            std::process::exit(1);
        }
    };
    let file = std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".config/zerokvm/bluetooth"));
    let mut app = App::new(ble, file);
    loop {
        let wait = app.tick().map_or(-1, |d| d.as_millis().min(60_000) as i32);
        let out = if app.ble.wants_write() { libc::POLLOUT } else { 0 };
        let mut p = [
            libc::pollfd { fd: LINK, events: libc::POLLIN, revents: 0 },
            libc::pollfd { fd: app.ble.fd(), events: libc::POLLIN | out, revents: 0 },
        ];
        // SAFETY: two valid entries.
        unsafe { libc::poll(p.as_mut_ptr(), 2, wait) };
        if p[1].revents != 0 || app.ble.dead() {
            app.ble.flush();
            let mut events = Vec::new();
            app.ble.ready(&mut events);
            if app.ble.dead() && events.is_empty() {
                events.push(Event::Failed("Bluetooth stopped".into()));
            }
            for e in events {
                app.event(e);
            }
        }
        if p[0].revents != 0 {
            loop {
                match receive() {
                    Ok(Some(text)) => app.told(&text),
                    Ok(None) => break,
                    Err(()) => {
                        app.stop();
                        return;
                    }
                }
            }
        }
    }
}
