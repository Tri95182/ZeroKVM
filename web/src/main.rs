//! Lets a phone or laptop on the same Wi-Fi watch and control the computer.
//! The ZeroKVM app starts this; docs/web-link.md says how they talk.

mod auth;
mod control;
mod encode;
mod files;
mod http;
mod link;
mod picture;
mod tls;
mod video;

use link::{FromApp, Shared, Socket, ToApp};
use std::net::{Ipv4Addr, Ipv6Addr, SocketAddr};
use std::sync::{Arc, mpsc};
use std::time::Duration;
use tokio::net::{TcpListener, TcpSocket};
use video::Event;

const USAGE: &str = "usage: zerokvm-web [--port N]\nThe ZeroKVM app starts this program.";

fn main() {
    let port = match port(std::env::args().skip(1)) {
        Ok(p) => p,
        Err(()) => {
            eprintln!("{USAGE}");
            std::process::exit(2);
        }
    };
    let socket = Socket::from_app().unwrap_or_else(|e| {
        eprintln!("zerokvm-web: {e}\n{USAGE}");
        std::process::exit(2);
    });
    // Nothing we could start may gain rights we don't have.
    unsafe { libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) };
    let (to_app, all_sent) = match socket.sender() {
        Ok(s) => s,
        Err(e) => {
            eprintln!("zerokvm-web: {e}");
            std::process::exit(1);
        }
    };
    if let Err(why) = run(socket, to_app.clone(), port) {
        eprintln!("zerokvm-web: {why}");
        to_app.send(format!("failed\t{}", why.replace(['\t', '\n'], " ")));
        // The app only reads it if it leaves before we do.
        drop(to_app);
        let _ = all_sent.recv_timeout(Duration::from_millis(500));
        link::quit(1);
    }
}

fn port(mut args: impl Iterator<Item = String>) -> Result<u16, ()> {
    let mut port = 8443;
    while let Some(a) = args.next() {
        let value = match a.strip_prefix("--port") {
            Some("") => args.next().ok_or(())?,
            Some(v) => v.strip_prefix('=').ok_or(())?.to_string(),
            None => return Err(()),
        };
        port = value.parse().ok().filter(|p| *p != 0).ok_or(())?;
    }
    Ok(port)
}

fn run(socket: Socket, to_app: ToApp, port: u16) -> Result<(), String> {
    // Whatever the app says before its first message, or without one, can't be for us.
    match socket.receive().and_then(|(text, _)| link::parse(&text)) {
        Some(FromApp::Hello(link::VERSION)) => {}
        Some(FromApp::Hello(_)) => return Err("The app and its phone viewing part don't match. Install ZeroKVM again.".into()),
        _ => return Err("The app didn't say hello.".into()),
    }
    let files = files::Files::home().map_err(|e| format!("Can't keep files: {e}"))?;
    let certificate = tls::certificate(&files)?;
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .max_blocking_threads(4)
        .thread_stack_size(256 << 10)
        .build()
        .map_err(|e| e.to_string())?;
    let _inside = runtime.enter();
    let listener = listen(port).map_err(|e| match e.kind() {
        std::io::ErrorKind::AddrInUse => format!("Port {port} is already in use."),
        _ => format!("Can't use port {port}: {e}"),
    })?;

    let password = match files.read("password").and_then(|t| auth::Stored::from_text(&t)) {
        Some(p) => p,
        None => make_password(&files, &to_app)?,
    };

    let encoder = encode::Turbo::new()?;
    let (video_tx, video_rx) = mpsc::channel();
    let video = video::Video::new(Box::new(encoder), to_app.clone());
    start("video", 512 << 10, move || video.run(video_rx))?;

    let control = control::Control::new(to_app.clone());
    let server = Arc::new(http::Server::new(control, video_tx.clone(), password));
    {
        let (server, to_app) = (server.clone(), to_app.clone());
        start("from-app", 512 << 10, move || from_app(socket, server, video_tx, files, to_app))?;
    }

    let fingerprint = certificate.fingerprint;
    runtime.spawn(async move {
        let mut said = None;
        loop {
            // The device may join another network, or have none yet.
            let now = tls::best_address();
            if said != Some(now) {
                said = Some(now);
                let address = now.map(|ip| format!("https://{ip}:{port}")).unwrap_or_default();
                to_app.send(format!("ready\t{address}\t{fingerprint}"));
            }
            tokio::time::sleep(Duration::from_secs(10)).await;
        }
    });
    runtime.block_on(server.run(listener, certificate.config.into()));
    Ok(())
}

/// A thread the program can't do without.
fn start(name: &str, stack: usize, work: impl FnOnce() + Send + 'static) -> Result<(), String> {
    let thread = std::thread::Builder::new().name(name.into()).stack_size(stack);
    thread
        .spawn(move || {
            // Whether it ends or panics: without it we are no use, and ending lets go of every key.
            let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(work));
            link::quit(r.is_err() as i32)
        })
        .map(drop)
        .map_err(|e| e.to_string())
}

fn make_password(files: &files::Files, to_app: &ToApp) -> Result<auth::Stored, String> {
    let password = auth::new_password();
    let stored = auth::Stored::new(&password);
    files.write("password", &stored.to_text()).map_err(|e| format!("Can't store the password: {e}"))?;
    to_app.send(format!("password\t{password}"));
    Ok(stored)
}

fn from_app(socket: Socket, server: Arc<http::Server>, video: mpsc::Sender<Event>, files: files::Files, to_app: ToApp) {
    while let Some((text, fd)) = socket.receive() {
        let event = match link::parse(&text) {
            Some(FromApp::Frame(f)) => Event::Frame(f),
            Some(FromApp::BadFrame { buffer, serial }) => Event::BadFrame { buffer, serial },
            Some(FromApp::Status(fields)) => Event::Status(fields),
            Some(FromApp::Buffers { count, size }) => {
                let shared = fd.ok_or_else(|| std::io::Error::other("no memory came with it"));
                match shared.and_then(|fd| Shared::map(fd, count, size)) {
                    Ok(s) => Event::Buffers(s),
                    Err(e) => {
                        eprintln!("zerokvm-web: ignored the app's buffers: {e}");
                        continue;
                    }
                }
            }
            Some(FromApp::Control(who)) => {
                server.control.app_says(who);
                continue;
            }
            Some(FromApp::Keys(fields)) => {
                server.control.keys(&fields);
                continue;
            }
            Some(FromApp::Password) => {
                match make_password(&files, &to_app) {
                    Ok(p) => server.new_password(p),
                    Err(why) => eprintln!("zerokvm-web: {why}"),
                }
                continue;
            }
            Some(FromApp::Hello(_)) | None => continue,
        };
        if video.send(event).is_err() {
            return;
        }
    }
}

/// IPv6 and IPv4 on one socket, or only IPv4 where there is no IPv6.
fn listen(port: u16) -> std::io::Result<TcpListener> {
    let open = |socket: std::io::Result<TcpSocket>, at: SocketAddr| {
        let socket = socket?;
        socket.set_reuseaddr(true)?;
        socket.bind(at)?;
        socket.listen(64)
    };
    let six = || {
        let s = TcpSocket::new_v6()?;
        let off: libc::c_int = 0;
        let len = size_of::<libc::c_int>() as libc::socklen_t;
        let fd = std::os::fd::AsRawFd::as_raw_fd(&s);
        if unsafe { libc::setsockopt(fd, libc::IPPROTO_IPV6, libc::IPV6_V6ONLY, (&raw const off).cast(), len) } < 0 {
            return Err(std::io::Error::last_os_error());
        }
        Ok(s)
    };
    match open(six(), (Ipv6Addr::UNSPECIFIED, port).into()) {
        Err(e) if e.kind() != std::io::ErrorKind::AddrInUse => open(TcpSocket::new_v4(), (Ipv4Addr::UNSPECIFIED, port).into()),
        r => r,
    }
}

#[cfg(test)]
mod tests {
    use super::port;

    #[test]
    fn ports() {
        let p = |a: &[&str]| port(a.iter().map(|s| s.to_string()));
        assert_eq!(p(&[]), Ok(8443));
        assert_eq!(p(&["--port", "9000"]), Ok(9000));
        assert_eq!(p(&["--port=9000"]), Ok(9000));
        for a in [&["--port"][..], &["--port", "0"], &["--port", "70000"], &["x"], &["--ports"]] {
            assert_eq!(p(a), Err(()));
        }
    }
}
