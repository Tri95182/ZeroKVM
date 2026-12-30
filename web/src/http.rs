//! The web server: TLS, the page's files, login, and the viewer's WebSocket.

use crate::auth::{Sessions, Stored, Throttle};
use crate::control::{Control, FromPage};
use crate::video::Event;
use futures_util::{SinkExt, StreamExt};
use http_body_util::{BodyExt, Full, Limited};
use hyper::body::{Bytes, Incoming};
use hyper::header::{self, HeaderMap, HeaderValue};
use hyper::{Method, Request, Response, StatusCode};
use hyper_util::rt::{TokioIo, TokioTimer};
use std::collections::HashMap;
use std::net::{IpAddr, SocketAddr};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::mpsc::Sender;
use std::sync::{Arc, Mutex, RwLock};
use std::time::{Duration, Instant};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{Semaphore, watch};
use tokio::time::timeout;
use tokio_rustls::TlsAcceptor;
use tokio_tungstenite::WebSocketStream;
use tokio_tungstenite::tungstenite::protocol::{CloseFrame, Role, WebSocketConfig};
use tokio_tungstenite::tungstenite::{Message, Utf8Bytes};

const MAX_CONNECTIONS: usize = 64;
const MAX_FROM_ONE: usize = 10;
const MAX_VIEWERS: usize = 8;
const HANDSHAKE: Duration = Duration::from_secs(10);
/// A connection that isn't a viewer's lives no longer than this.
const LIFETIME: Duration = Duration::from_secs(60);
/// The page says it is there every second. A controller that stops may hold keys down.
const CONTROLLER_SILENT: Duration = Duration::from_secs(3);
const VIEWER_SILENT: Duration = Duration::from_secs(10);
const COOKIE: &str = "__Host-zerokvm";
/// Close code for "your login is over".
const LOGGED_OUT: u16 = 4001;

pub struct Server {
    pub control: Control,
    pub video: Sender<Event>,
    pub sessions: Sessions,
    pub password: RwLock<Stored>,
    pub throttle: Mutex<Throttle>,
    /// One password check at a time: each takes 19 MiB.
    pub checking: Arc<Semaphore>,
    pub viewers: Semaphore,
    next_id: AtomicU64,
    from: Mutex<HashMap<IpAddr, usize>>,
}

type Reply = Response<Full<Bytes>>;

impl Server {
    pub fn new(control: Control, video: Sender<Event>, password: Stored) -> Server {
        Server {
            control,
            video,
            sessions: Sessions::default(),
            password: RwLock::new(password),
            throttle: Mutex::new(Throttle::new(Instant::now())),
            checking: Arc::new(Semaphore::new(1)),
            viewers: Semaphore::new(MAX_VIEWERS),
            next_id: AtomicU64::new(1),
            from: Mutex::new(HashMap::new()),
        }
    }

    pub async fn run(self: Arc<Server>, listener: TcpListener, tls: TlsAcceptor) {
        let slots = Arc::new(Semaphore::new(MAX_CONNECTIONS));
        loop {
            let (tcp, peer) = match listener.accept().await {
                Ok(c) => c,
                Err(_) => {
                    // Out of file descriptors, most likely. Some will come free.
                    tokio::time::sleep(Duration::from_millis(200)).await;
                    continue;
                }
            };
            let Ok(slot) = slots.clone().try_acquire_owned() else { continue };
            let Some(count) = Count::new(&self, peer.ip().to_canonical()) else { continue };
            let (server, tls) = (self.clone(), tls.clone());
            tokio::spawn(async move {
                let guard = (slot, count);
                server.connection(tcp, peer, tls, guard).await;
            });
        }
    }

    async fn connection<G: Send + 'static>(self: Arc<Server>, mut tcp: TcpStream, peer: SocketAddr, tls: TlsAcceptor, guard: G) {
        let _ = tcp.set_nodelay(true);
        let mut first = [0u8; 1];
        match timeout(HANDSHAKE, tcp.peek(&mut first)).await {
            Ok(Ok(1)) => {}
            _ => return,
        }
        // Not a TLS handshake: someone typed the address without https.
        if first[0] != 0x16 {
            let _ = timeout(HANDSHAKE, send_to_https(&mut tcp)).await;
            return;
        }
        let Ok(Ok(stream)) = timeout(HANDSHAKE, tls.accept(tcp)).await else { return };
        // Moves on to the viewer's task, so that a viewer counts as a connection too.
        let guard = Arc::new(Mutex::new(Some(guard)));
        let service = hyper::service::service_fn(|req| {
            let (server, guard) = (self.clone(), guard.clone());
            async move { Ok::<_, std::convert::Infallible>(server.answer(req, peer.ip(), guard).await) }
        });
        let connection = hyper::server::conn::http1::Builder::new()
            .timer(TokioTimer::new())
            .header_read_timeout(HANDSHAKE)
            .max_buf_size(16 << 10)
            .serve_connection(TokioIo::new(stream), service)
            .with_upgrades();
        let _ = timeout(LIFETIME, connection).await;
    }

    async fn answer<G: Send + 'static>(
        self: Arc<Server>,
        mut req: Request<Incoming>,
        ip: IpAddr,
        guard: Arc<Mutex<Option<G>>>,
    ) -> Reply {
        let host = host(req.headers()).unwrap_or_default();
        let token = cookie(req.headers()).map(str::to_string);
        let session = token.as_deref().and_then(|t| self.sessions.check(t, Instant::now()));
        let get = req.method() == Method::GET;
        let mut reply = match req.uri().path() {
            "/" if get && session.is_some() => file("text/html; charset=utf-8", include_bytes!("../page/kvm.html")),
            "/" if get => file("text/html; charset=utf-8", include_bytes!("../page/login.html")),
            "/login.js" if get => file("text/javascript", include_bytes!("../page/login.js")),
            "/style.css" if get => file("text/css", include_bytes!("../page/style.css")),
            "/icon.svg" if get => file("image/svg+xml", include_bytes!("../page/icon.svg")),
            "/login" | "/logout" if req.method() == Method::POST => {
                if !same_origin(req.headers()) {
                    empty(StatusCode::FORBIDDEN)
                } else if req.uri().path() == "/logout" {
                    if let Some(t) = &token {
                        self.sessions.end(t);
                    }
                    set_cookie(empty(StatusCode::NO_CONTENT), "", "; Max-Age=0")
                } else {
                    self.login(req, ip).await
                }
            }
            _ if session.is_none() => empty(StatusCode::UNAUTHORIZED),
            "/session" if get => empty(StatusCode::NO_CONTENT),
            "/kvm.js" if get => file("text/javascript", include_bytes!("../page/kvm.js")),
            "/keys.js" if get => file("text/javascript", include_bytes!("../page/keys.js")),
            "/ws" if get => match session {
                Some(over) => self.websocket(&mut req, token.unwrap_or_default(), over, guard),
                None => empty(StatusCode::UNAUTHORIZED),
            },
            _ => empty(StatusCode::NOT_FOUND),
        };
        secure(reply.headers_mut(), &host);
        reply
    }

    async fn login(&self, req: Request<Incoming>, ip: IpAddr) -> Reply {
        let body = timeout(Duration::from_secs(5), Limited::new(req.into_body(), 256).collect()).await;
        let Ok(Ok(body)) = body else { return empty(StatusCode::BAD_REQUEST) };
        let Ok(typed) = String::from_utf8(body.to_bytes().to_vec()) else { return empty(StatusCode::BAD_REQUEST) };
        let begin = self.throttle().begin(ip, Instant::now());
        let wait = match begin {
            Ok(w) => w,
            Err(again) => {
                let mut r = empty(StatusCode::TOO_MANY_REQUESTS);
                r.headers_mut().insert(header::RETRY_AFTER, HeaderValue::from(again.as_secs() + 1));
                return r;
            }
        };
        // If the browser goes away, this future is dropped at an await; that counts as wrong.
        let mut outcome = Outcome { server: self, ip, right: false };
        tokio::time::sleep(wait).await;
        let Ok(one) = self.checking.clone().acquire_owned().await else { return empty(StatusCode::SERVICE_UNAVAILABLE) };
        let stored = self.password.read().unwrap_or_else(|e| e.into_inner()).clone();
        let checked = stored.clone();
        // The check goes on if the browser leaves, so it takes the permit along.
        let check = move || {
            let _one = one;
            checked.matches(&typed)
        };
        outcome.right = tokio::task::spawn_blocking(check).await.unwrap_or(false);
        // Not if the password was changed meanwhile.
        let password = self.password.read().unwrap_or_else(|e| e.into_inner());
        if !outcome.right || *password != stored {
            return empty(StatusCode::FORBIDDEN);
        }
        let token = self.sessions.start(Instant::now());
        set_cookie(empty(StatusCode::NO_CONTENT), &token, "")
    }

    fn throttle(&self) -> std::sync::MutexGuard<'_, Throttle> {
        self.throttle.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Everyone out, and a new password in. The password is set first, so that nobody gets in between.
    pub fn new_password(&self, password: Stored) {
        *self.password.write().unwrap_or_else(|e| e.into_inner()) = password;
        self.sessions.end_all();
    }

    fn websocket<G: Send + 'static>(
        self: &Arc<Server>,
        req: &mut Request<Incoming>,
        token: String,
        over: watch::Receiver<()>,
        guard: Arc<Mutex<Option<G>>>,
    ) -> Reply {
        let h = req.headers();
        if !same_origin(h) {
            return empty(StatusCode::FORBIDDEN);
        }
        let is = |name: header::HeaderName, want: &str| {
            h.get(name).and_then(|v| v.to_str().ok()).is_some_and(|v| v.split(',').any(|p| p.trim().eq_ignore_ascii_case(want)))
        };
        let key = h.get(header::SEC_WEBSOCKET_KEY).filter(|k| k.len() == 24);
        let (true, true, true, Some(key)) =
            (is(header::UPGRADE, "websocket"), is(header::CONNECTION, "upgrade"), is(header::SEC_WEBSOCKET_VERSION, "13"), key)
        else {
            return empty(StatusCode::BAD_REQUEST);
        };
        let accept = accept_key(key.as_bytes());
        let upgrade = hyper::upgrade::on(req);
        let server = self.clone();
        let guard = guard.lock().unwrap_or_else(|e| e.into_inner()).take();
        tokio::spawn(async move {
            let _guard = guard;
            if let Ok(Ok(io)) = timeout(HANDSHAKE, upgrade).await {
                server.viewer(TokioIo::new(io), token, over).await;
            }
        });
        let mut r = empty(StatusCode::SWITCHING_PROTOCOLS);
        r.headers_mut().insert(header::UPGRADE, HeaderValue::from_static("websocket"));
        r.headers_mut().insert(header::CONNECTION, HeaderValue::from_static("upgrade"));
        if let Ok(v) = HeaderValue::from_str(&accept) {
            r.headers_mut().insert(header::SEC_WEBSOCKET_ACCEPT, v);
        }
        r
    }

    async fn viewer<S>(self: Arc<Server>, io: S, token: String, mut over: watch::Receiver<()>)
    where
        S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin,
    {
        let config = WebSocketConfig::default()
            .read_buffer_size(4 << 10)
            .write_buffer_size(0)
            .max_message_size(Some(1024))
            .max_frame_size(Some(1024));
        let ws = WebSocketStream::from_raw_socket(io, Role::Server, Some(config)).await;
        let (mut out, mut inn) = ws.split();
        let Ok(_place) = self.viewers.try_acquire() else {
            let _ = timeout(HANDSHAKE, out.send(Message::text("full"))).await;
            return;
        };
        let id = self.next_id.fetch_add(1, Ordering::Relaxed);
        // One picture at a time, and few words: a queue this long means the page is stuck.
        let (to_page, mut queue) = tokio::sync::mpsc::channel(64);
        let _joined = Joined::new(&self, id, to_page.clone());

        let write = async {
            while let Some(m) = queue.recv().await {
                if out.send(m).await.is_err() {
                    break;
                }
            }
        };
        let read = async {
            let mut heard = Instant::now();
            let mut budget = Budget::new(heard);
            let mut touched = heard;
            let mut letting_go = false;
            loop {
                let limit = heard + if letting_go { VIEWER_SILENT } else { CONTROLLER_SILENT };
                let text = match tokio::time::timeout_at(limit.into(), inn.next()).await {
                    Err(_) if letting_go => return,
                    Err(_) => {
                        self.control.leave(id);
                        letting_go = true;
                        continue;
                    }
                    Ok(Some(Ok(Message::Text(t)))) => t,
                    Ok(Some(Ok(Message::Close(_)))) | Ok(None) | Ok(Some(Err(_))) => return,
                    Ok(Some(Ok(_))) => continue,
                };
                heard = Instant::now();
                letting_go = false;
                if !budget.take(heard) {
                    // Far more than a hand can do. Slow it down rather than drop a key's release.
                    tokio::time::sleep(Duration::from_millis(5)).await;
                }
                if heard > touched + Duration::from_secs(60) {
                    touched = heard;
                    if self.sessions.check(&token, heard).is_none() {
                        return;
                    }
                }
                match FromPage::parse(&text) {
                    Some(FromPage::Drawn(serial)) => {
                        let _ = self.video.send(Event::Drawn { id, serial });
                    }
                    Some(FromPage::Take) => self.control.take(id),
                    Some(FromPage::Leave) => self.control.leave(id),
                    Some(FromPage::Input(i)) => self.control.input(id, i),
                    // The page wants to know that we are, too.
                    Some(FromPage::Alive) => drop(to_page.try_send(Message::text("alive"))),
                    None => {}
                }
            }
        };
        let ended = tokio::select! {
            _ = write => false,
            _ = read => false,
            _ = async { while over.changed().await.is_ok() {} } => true,
        };
        // Keys go up now, not after saying goodbye.
        drop(_joined);
        if ended {
            let bye = CloseFrame { code: LOGGED_OUT.into(), reason: Utf8Bytes::from_static("logged out") };
            let _ = timeout(Duration::from_secs(1), out.send(Message::Close(Some(bye)))).await;
        }
    }
}

/// The viewer is known to the rest of the program for as long as this lives, whatever ends it.
struct Joined<'a> {
    server: &'a Server,
    id: u64,
}

impl<'a> Joined<'a> {
    fn new(server: &'a Server, id: u64, to_page: tokio::sync::mpsc::Sender<Message>) -> Joined<'a> {
        let _ = server.video.send(Event::Join { id, to_page: to_page.clone() });
        server.control.join(id, to_page);
        Joined { server, id }
    }
}

impl Drop for Joined<'_> {
    fn drop(&mut self) {
        self.server.control.left(self.id);
        let _ = self.server.video.send(Event::Leave(self.id));
    }
}

struct Outcome<'a> {
    server: &'a Server,
    ip: IpAddr,
    right: bool,
}

impl Drop for Outcome<'_> {
    fn drop(&mut self) {
        self.server.throttle().end(self.ip, self.right, Instant::now());
    }
}

/// Connections from one address, so that one device can't take them all.
struct Count {
    server: Arc<Server>,
    ip: IpAddr,
}

impl Count {
    fn new(server: &Arc<Server>, ip: IpAddr) -> Option<Count> {
        let mut from = server.from.lock().unwrap_or_else(|e| e.into_inner());
        let n = from.entry(ip).or_insert(0);
        if *n >= MAX_FROM_ONE {
            return None;
        }
        *n += 1;
        Some(Count { server: server.clone(), ip })
    }
}

impl Drop for Count {
    fn drop(&mut self) {
        let mut from = self.server.from.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(n) = from.get_mut(&self.ip) {
            *n -= 1;
            if *n == 0 {
                from.remove(&self.ip);
            }
        }
    }
}

/// 600 messages a second on average, 600 at once.
struct Budget {
    left: f32,
    at: Instant,
}

impl Budget {
    fn new(at: Instant) -> Budget {
        Budget { left: 600.0, at }
    }
    fn take(&mut self, now: Instant) -> bool {
        self.left = (self.left + (now - self.at).as_secs_f32() * 600.0).min(600.0) - 1.0;
        self.at = now;
        if self.left < 0.0 {
            self.left = 0.0;
            return false;
        }
        true
    }
}

/// What a WebSocket's answer must contain (RFC 6455).
fn accept_key(key: &[u8]) -> String {
    let all = [key, b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"].concat();
    let sha = ring::digest::digest(&ring::digest::SHA1_FOR_LEGACY_USE_ONLY, &all);
    const BASE64: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::new();
    for c in sha.as_ref().chunks(3) {
        let v = c.iter().fold(0, |v, b| v << 8 | *b as usize) << (8 * (3 - c.len()));
        for i in 0..4 {
            out.push(if i <= c.len() { BASE64[v >> (18 - 6 * i) & 63] as char } else { '=' });
        }
    }
    out
}

/// Answer plain HTTP by sending the browser to the same address with https.
async fn send_to_https(tcp: &mut TcpStream) -> std::io::Result<()> {
    let to = SocketAddr::new(tcp.local_addr()?.ip().to_canonical(), tcp.local_addr()?.port());
    // Read the request first: closing with it unread would throw our answer away.
    let mut buf = [0u8; 2048];
    let _ = timeout(Duration::from_secs(1), tcp.read(&mut buf)).await;
    let text = format!(
        "HTTP/1.1 307 Temporary Redirect\r\nLocation: https://{to}/\r\nCache-Control: no-store\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
    );
    tcp.write_all(text.as_bytes()).await?;
    tcp.shutdown().await
}

/// The Host header, if it is one that can go into other headers.
fn host(h: &HeaderMap) -> Option<String> {
    let host = h.get(header::HOST)?.to_str().ok()?;
    let good = |c: char| c.is_ascii_alphanumeric() || ".-:[]".contains(c);
    (!host.is_empty() && host.len() < 256 && host.chars().all(good)).then(|| host.to_ascii_lowercase())
}

/// Did our own page send this? Browsers always say so for POST and WebSocket.
fn same_origin(h: &HeaderMap) -> bool {
    let Some(host) = host(h) else { return false };
    let mut origins = h.get_all(header::ORIGIN).iter();
    let one = origins.next().and_then(|o| o.to_str().ok());
    origins.next().is_none() && one.is_some_and(|o| o.eq_ignore_ascii_case(&format!("https://{host}")))
}

fn cookie(h: &HeaderMap) -> Option<&str> {
    let all = h.get_all(header::COOKIE).iter().filter_map(|v| v.to_str().ok());
    all.flat_map(|v| v.split(';')).find_map(|c| c.trim().strip_prefix(COOKIE)?.strip_prefix('='))
}

fn set_cookie(mut r: Reply, value: &str, more: &str) -> Reply {
    let text = format!("{COOKIE}={value}; Path=/; Secure; HttpOnly; SameSite=Strict{more}");
    if let Ok(v) = HeaderValue::from_str(&text) {
        r.headers_mut().insert(header::SET_COOKIE, v);
    }
    r
}

fn empty(status: StatusCode) -> Reply {
    let mut r = Response::new(Full::default());
    *r.status_mut() = status;
    r
}

fn file(kind: &'static str, bytes: &'static [u8]) -> Reply {
    let mut r = Response::new(Full::new(Bytes::from_static(bytes)));
    r.headers_mut().insert(header::CONTENT_TYPE, HeaderValue::from_static(kind));
    r
}

fn secure(h: &mut HeaderMap, host: &str) {
    // Older Safari doesn't take 'self' to include wss.
    let wss = if host.is_empty() { String::new() } else { format!(" wss://{host}") };
    let csp = format!(
        "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self'; connect-src 'self'{wss}; \
         base-uri 'none'; form-action 'self'; frame-ancestors 'none'"
    );
    if let Ok(v) = HeaderValue::from_str(&csp) {
        h.insert(header::CONTENT_SECURITY_POLICY, v);
    }
    for (name, value) in [
        ("x-content-type-options", "nosniff"),
        ("x-frame-options", "DENY"),
        ("referrer-policy", "no-referrer"),
        ("cache-control", "no-store"),
        ("cross-origin-opener-policy", "same-origin"),
        ("cross-origin-resource-policy", "same-origin"),
        ("permissions-policy", "camera=(), microphone=(), geolocation=()"),
    ] {
        h.insert(name, HeaderValue::from_static(value));
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn headers(list: &[(&'static str, &str)]) -> HeaderMap {
        let mut h = HeaderMap::new();
        for (k, v) in list {
            h.append(*k, HeaderValue::from_str(v).unwrap());
        }
        h
    }

    #[test]
    fn accepts() {
        // The example in RFC 6455.
        assert_eq!(accept_key(b"dGhlIHNhbXBsZSBub25jZQ=="), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    }

    #[test]
    fn origins() {
        let ok = |list: &[(&'static str, &str)]| same_origin(&headers(list));
        assert!(ok(&[("host", "10.0.0.5:8443"), ("origin", "https://10.0.0.5:8443")]));
        assert!(ok(&[("host", "[fe80::1]:8443"), ("origin", "https://[fe80::1]:8443")]));
        assert!(!ok(&[("host", "10.0.0.5:8443")]));
        assert!(!ok(&[("host", "10.0.0.5:8443"), ("origin", "http://10.0.0.5:8443")]));
        assert!(!ok(&[("host", "10.0.0.5:8443"), ("origin", "https://10.0.0.5")]));
        assert!(!ok(&[("host", "10.0.0.5:8443"), ("origin", "null")]));
        assert!(!ok(&[("host", "a"), ("origin", "https://a"), ("origin", "https://b")]));
        assert!(!ok(&[("host", "a; script-src *"), ("origin", "https://a; script-src *")]));
    }

    #[test]
    fn cookies() {
        assert_eq!(cookie(&headers(&[("cookie", "a=b; __Host-zerokvm=x1")])), Some("x1"));
        assert_eq!(cookie(&headers(&[("cookie", "a=b"), ("cookie", "__Host-zerokvm=x1; c=d")])), Some("x1"));
        assert_eq!(cookie(&headers(&[("cookie", "x__Host-zerokvm=x1; __Host-zerokvm2=3")])), None);
    }

    #[test]
    fn budget() {
        let t = Instant::now();
        let mut b = Budget::new(t);
        assert_eq!((0..1000).filter(|_| b.take(t)).count(), 600);
        assert!(b.take(t + Duration::from_secs(1)));
    }
}
