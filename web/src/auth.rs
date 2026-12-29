//! Who may come in: the password, slowing down guesses, and sessions.

use argon2::{Algorithm, Argon2, Params, Version};
use ring::rand::{SecureRandom, SystemRandom};
use std::collections::HashMap;
use std::net::IpAddr;
use std::sync::Mutex;
use std::time::{Duration, Instant};
use tokio::sync::watch;

use crate::files;

/// Small letters only, so a phone's keyboard never has to switch, and none that look alike (i l o).
const LETTERS: &[u8; 23] = b"abcdefghjkmnpqrstuvwxyz";
/// 23^12 is 54 bits.
const LENGTH: usize = 12;

pub fn random<const N: usize>() -> [u8; N] {
    let mut b = [0; N];
    // The kernel's source doesn't fail; without it nothing here would be safe.
    SystemRandom::new().fill(&mut b).expect("random numbers");
    b
}

/// Like "wkcm-tbha-pzxe".
pub fn new_password() -> String {
    let mut out = String::new();
    let mut letters = 0;
    while letters < LENGTH {
        let [b] = random::<1>();
        // 253 is 11 × 23: every letter is as likely.
        if b >= 253 {
            continue;
        }
        if letters > 0 && letters % 4 == 0 {
            out.push('-');
        }
        out.push(LETTERS[b as usize % 23] as char);
        letters += 1;
    }
    out
}

/// As people type it: capitals, spaces and dashes don't matter.
fn plain(typed: &str) -> String {
    typed.chars().filter(char::is_ascii_alphanumeric).map(|c| c.to_ascii_lowercase()).collect()
}

/// Argon2id with 19 MiB and two passes, OWASP's smallest advice: this device has 512 MB.
fn stretch(password: &str, salt: &[u8]) -> [u8; 32] {
    let params = Params::new(19 * 1024, 2, 1, Some(32)).expect("good parameters");
    let mut out = [0; 32];
    Argon2::new(Algorithm::Argon2id, Version::V0x13, params)
        .hash_password_into(plain(password).as_bytes(), salt, &mut out)
        .expect("good lengths");
    out
}

/// What is stored: salt and hash, and nothing the password could be read from.
#[derive(Clone, PartialEq, Debug)]
pub struct Stored {
    salt: [u8; 16],
    hash: [u8; 32],
}

impl Stored {
    pub fn new(password: &str) -> Stored {
        let salt = random();
        Stored { salt, hash: stretch(password, &salt) }
    }

    /// Takes a good part of a second and 19 MiB.
    pub fn matches(&self, typed: &str) -> bool {
        let hash = stretch(typed, &self.salt);
        // Compare all of it, whatever differs.
        hash.iter().zip(&self.hash).fold(0, |d, (a, b)| d | (a ^ b)) == 0
    }

    pub fn to_text(&self) -> String {
        format!("argon2id 19456 2 {} {}\n", files::hex(&self.salt), files::hex(&self.hash))
    }

    pub fn from_text(text: &str) -> Option<Stored> {
        let rest = text.strip_prefix("argon2id 19456 2 ")?;
        let (salt, hash) = rest.trim_end().split_once(' ')?;
        Some(Stored { salt: files::unhex(salt)?.try_into().ok()?, hash: files::unhex(hash)?.try_into().ok()? })
    }
}

/// Slows guessing down. An address that guesses wrong waits longer and longer, a minute at most.
/// When wrong guesses come from many addresses, everyone's are spaced out, except from addresses
/// that logged in before. Nobody is locked out for good, and who is logged in notices nothing.
pub struct Throttle {
    places: HashMap<IpAddr, Place>,
    /// Wrong guesses lately, from everyone. One is forgotten every 6 seconds.
    level: f32,
    level_at: Instant,
    next_slot: Instant,
    queued: u32,
}

struct Place {
    wrong: u32,
    not_before: Instant,
    seen: Instant,
    trying: bool,
    known: bool,
}

const FREE_TRIES: u32 = 4;
const FORGET: Duration = Duration::from_secs(15 * 60);
const BUSY: f32 = 10.0;
const SLOT: Duration = Duration::from_secs(1);
const MAX_QUEUED: u32 = 8;
const MAX_PLACES: usize = 1000;

/// IPv6 addresses in one /64 can all be the same device.
fn place(ip: IpAddr) -> IpAddr {
    match ip.to_canonical() {
        IpAddr::V6(v) => {
            let s = v.segments();
            IpAddr::V6(std::net::Ipv6Addr::new(s[0], s[1], s[2], s[3], 0, 0, 0, 0))
        }
        v4 => v4,
    }
}

impl Throttle {
    pub fn new(now: Instant) -> Throttle {
        Throttle { places: HashMap::new(), level: 0.0, level_at: now, next_slot: now, queued: 0 }
    }

    fn cool(&mut self, now: Instant) {
        self.level = (self.level - (now - self.level_at).as_secs_f32() / 6.0).max(0.0);
        self.level_at = now;
    }

    /// May this address try now? Ok says how long to wait first; Err, how long until it may ask again.
    /// After Ok, `end` must follow.
    pub fn begin(&mut self, ip: IpAddr, now: Instant) -> Result<Duration, Duration> {
        self.cool(now);
        let key = place(ip);
        if self.places.len() >= MAX_PLACES && !self.places.contains_key(&key) {
            self.places.retain(|_, p| p.trying || p.known || now < p.seen + FORGET);
            if self.places.len() >= MAX_PLACES {
                let oldest = self.places.iter().filter(|(_, p)| !p.trying && !p.known).min_by_key(|(_, p)| p.seen);
                if let Some(k) = oldest.map(|(k, _)| *k) {
                    self.places.remove(&k);
                }
            }
        }
        let p = self.places.entry(key).or_insert(Place { wrong: 0, not_before: now, seen: now, trying: false, known: false });
        if p.trying {
            return Err(SLOT);
        }
        if now < p.not_before {
            return Err(p.not_before - now);
        }
        if now >= p.seen + FORGET {
            p.wrong = 0;
        }
        let mut wait = Duration::ZERO;
        if self.level >= BUSY && !p.known {
            if self.queued >= MAX_QUEUED {
                return Err(SLOT * 2);
            }
            let slot = self.next_slot.max(now);
            self.next_slot = slot + SLOT;
            wait = slot - now;
        }
        self.queued += 1;
        p.trying = true;
        p.seen = now;
        Ok(wait)
    }

    pub fn end(&mut self, ip: IpAddr, right: bool, now: Instant) {
        self.cool(now);
        self.queued = self.queued.saturating_sub(1);
        let Some(p) = self.places.get_mut(&place(ip)) else { return };
        p.trying = false;
        p.seen = now;
        if right {
            p.wrong = 0;
            p.known = true;
            return;
        }
        self.level = (self.level + 1.0).min(BUSY * 2.0);
        p.wrong += 1;
        if p.wrong >= FREE_TRIES {
            let secs = 2u64 << (p.wrong - FREE_TRIES).min(5);
            p.not_before = now + Duration::from_secs(secs.min(60));
        }
    }
}

const IDLE: Duration = Duration::from_secs(12 * 3600);
const LONGEST: Duration = Duration::from_secs(7 * 24 * 3600);
const MAX_SESSIONS: usize = 16;

struct Session {
    since: Instant,
    used: Instant,
    /// Dropped with the session: whoever waits on the other end knows that it is over.
    over: watch::Sender<()>,
}

/// Who is logged in. Only hashes of the cookies, only in memory.
#[derive(Default)]
pub struct Sessions(Mutex<HashMap<[u8; 32], Session>>);

fn hash(token: &str) -> [u8; 32] {
    ring::digest::digest(&ring::digest::SHA256, token.as_bytes()).as_ref().try_into().expect("32 bytes")
}

impl Sessions {
    fn all(&self) -> std::sync::MutexGuard<'_, HashMap<[u8; 32], Session>> {
        self.0.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// A new session; the cookie's value.
    pub fn start(&self, now: Instant) -> String {
        let token = files::hex(&random::<32>());
        let mut all = self.all();
        if all.len() >= MAX_SESSIONS
            && let Some(k) = all.iter().min_by_key(|(_, s)| s.used).map(|(k, _)| *k)
        {
            all.remove(&k);
        }
        all.insert(hash(&token), Session { since: now, used: now, over: watch::channel(()).0 });
        token
    }

    /// Is it good? Counts as using it. The receiver fails once the session is over.
    pub fn check(&self, token: &str, now: Instant) -> Option<watch::Receiver<()>> {
        let mut all = self.all();
        all.retain(|_, s| now < s.used + IDLE && now < s.since + LONGEST);
        let s = all.get_mut(&hash(token))?;
        s.used = now;
        Some(s.over.subscribe())
    }

    pub fn end(&self, token: &str) {
        self.all().remove(&hash(token));
    }

    pub fn end_all(&self) {
        self.all().clear();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const S: Duration = Duration::from_secs(1);

    fn ip(n: u32) -> IpAddr {
        IpAddr::V4((0x0a00_0000 + n).into())
    }

    #[test]
    fn passwords() {
        let p = new_password();
        assert_eq!(p.len(), 14);
        assert!(p.split('-').all(|g| g.len() == 4 && g.bytes().all(|b| LETTERS.contains(&b))));
        assert_ne!(p, new_password());
        assert!((23f64).powi(LENGTH as i32).log2() > 50.0);
        let s = Stored::new("wkcm-tbha-pzxe");
        assert!(s.matches("wkcm-tbha-pzxe") && s.matches("WKCM tbhapzxe "));
        assert!(!s.matches("wkcm-tbha-pzxf") && !s.matches(""));
        assert!(!s.to_text().contains("wkcm"));
        assert_eq!(Stored::from_text(&s.to_text()), Some(s));
        for t in ["", "argon2id 19456 2 00 00", "argon2id 19456 2 zz", "é"] {
            assert_eq!(Stored::from_text(t), None);
        }
    }

    #[test]
    fn one_address_slows_down() {
        let t0 = Instant::now();
        let mut t = Throttle::new(t0);
        for _ in 0..FREE_TRIES {
            assert_eq!(t.begin(ip(1), t0), Ok(Duration::ZERO));
            assert!(t.begin(ip(1), t0).is_err(), "one at a time");
            t.end(ip(1), false, t0);
        }
        assert_eq!(t.begin(ip(1), t0), Err(2 * S));
        assert_eq!(t.begin(ip(2), t0), Ok(Duration::ZERO), "others don't wait");
        t.end(ip(2), true, t0);
        let mut now = t0;
        for _ in 0..20 {
            now += 60 * S;
            assert!(t.begin(ip(1), now).is_ok(), "never more than a minute");
            t.end(ip(1), false, now);
        }
        assert_eq!(t.begin(ip(1), now), Err(60 * S));
        now += 60 * S;
        assert!(t.begin(ip(1), now).is_ok());
        t.end(ip(1), true, now);
        assert!(t.begin(ip(1), now).is_ok(), "the right password clears it");
    }

    #[test]
    fn many_addresses() {
        let t0 = Instant::now();
        let mut t = Throttle::new(t0);
        t.begin(ip(1), t0).unwrap();
        t.end(ip(1), true, t0);
        for n in 100..120 {
            if t.begin(ip(n), t0).is_ok() {
                t.end(ip(n), false, t0);
            }
        }
        let waits: Vec<_> = (200..220).map(|n| t.begin(ip(n), t0)).collect();
        assert_eq!(waits.iter().filter(|w| w.is_ok()).count(), MAX_QUEUED as usize);
        assert!(waits.iter().flatten().max().unwrap() >= &(7 * S));
        assert_eq!(t.begin(ip(1), t0), Ok(Duration::ZERO), "who logged in before goes straight in");
        for n in 200..208 {
            t.end(ip(n), false, t0);
        }
        assert_eq!(t.begin(ip(300), t0 + 200 * S), Ok(Duration::ZERO), "it passes");
        for n in 0..5000 {
            if t.begin(ip(1000 + n), t0 + 200 * S).is_ok() {
                t.end(ip(1000 + n), false, t0 + 200 * S);
            }
        }
        assert!(t.places.len() <= MAX_PLACES);
    }

    #[test]
    fn addresses() {
        let a = |s: &str| place(s.parse().unwrap());
        assert_eq!(a("2001:db8::1"), a("2001:db8::ffff:2"));
        assert_ne!(a("2001:db8::1"), a("2001:db8:0:1::1"));
        assert_eq!(a("::ffff:10.0.0.1"), ip(1));
    }

    #[test]
    fn sessions() {
        let t0 = Instant::now();
        let s = Sessions::default();
        let a = s.start(t0);
        assert_eq!(a.len(), 64);
        assert!(s.check(&a, t0).is_some() && s.check("x", t0).is_none());
        assert!(!s.all().contains_key(a.as_bytes().first_chunk().unwrap()), "only the hash is kept");
        let over = s.check(&a, t0).unwrap();
        assert!(over.has_changed().is_ok());
        s.end(&a);
        assert!(over.has_changed().is_err() && s.check(&a, t0).is_none());

        let b = s.start(t0);
        assert!(s.check(&b, t0 + IDLE).is_none(), "unused");
        let c = s.start(t0);
        let mut now = t0;
        while now < t0 + LONGEST - 3600 * S {
            assert!(s.check(&c, now).is_some());
            now += 3600 * S;
        }
        assert!(s.check(&c, t0 + LONGEST).is_none(), "too old, though used");
        for _ in 0..40 {
            s.start(t0);
        }
        assert_eq!(s.all().len(), MAX_SESSIONS);
        s.end_all();
        assert!(s.all().is_empty());
    }
}
