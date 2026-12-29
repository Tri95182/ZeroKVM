//! Who controls the computer, and what they do.

use crate::link::{ToApp, Who};
use std::collections::HashMap;
use std::sync::{Mutex, MutexGuard};
use tokio::sync::mpsc::Sender;
use tokio_tungstenite::tungstenite::Message;

/// What a page sends. Fields are separated by tabs, like the messages to the app.
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub enum FromPage {
    /// Still here.
    Alive,
    /// That message is on the screen.
    Drawn(u32),
    Take,
    Leave,
    Input(Input),
}

#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub enum Input {
    Key { usage: u8, down: bool },
    Point { x: u16, y: u16, buttons: u8, wheel: i8 },
    Move { dx: i8, dy: i8, buttons: u8, wheel: i8 },
    Release,
}

impl FromPage {
    pub fn parse(text: &str) -> Option<FromPage> {
        let mut f = text.split('\t');
        let word = f.next()?;
        let mut num = |min: i64, max: i64| -> Option<i64> { f.next()?.parse().ok().filter(|v| (min..=max).contains(v)) };
        let m = match word {
            "alive" => FromPage::Alive,
            "drawn" => FromPage::Drawn(num(0, u32::MAX as i64)? as u32),
            "take" => FromPage::Take,
            "leave" => FromPage::Leave,
            "release" => FromPage::Input(Input::Release),
            "key" => {
                let usage = num(4, 231)? as u8;
                // Between them: reserved, or things no keyboard has.
                if (0xa5..0xe0).contains(&usage) {
                    return None;
                }
                FromPage::Input(Input::Key { usage, down: num(0, 1)? == 1 })
            }
            "point" => FromPage::Input(Input::Point {
                x: num(0, 32767)? as u16,
                y: num(0, 32767)? as u16,
                buttons: num(0, 7)? as u8,
                wheel: num(-127, 127)? as i8,
            }),
            "move" => FromPage::Input(Input::Move {
                dx: num(-127, 127)? as i8,
                dy: num(-127, 127)? as i8,
                buttons: num(0, 7)? as u8,
                wheel: num(-127, 127)? as i8,
            }),
            _ => return None,
        };
        // No more fields than there should be.
        f.next().is_none().then_some(m)
    }
}

impl Input {
    fn to_text(self) -> String {
        match self {
            Input::Key { usage, down } => format!("key\t{usage}\t{}", down as u8),
            Input::Point { x, y, buttons, wheel } => format!("point\t{x}\t{y}\t{buttons}\t{wheel}"),
            Input::Move { dx, dy, buttons, wheel } => format!("move\t{dx}\t{dy}\t{buttons}\t{wheel}"),
            Input::Release => "release".into(),
        }
    }
}

struct State {
    pages: HashMap<u64, Sender<Message>>,
    /// The viewer who asked last, and hasn't let go.
    owner: Option<u64>,
    /// `take`s the app hasn't answered.
    asked: u32,
    /// What the app said last.
    app: Who,
    keys: Option<String>,
}

pub struct Control {
    to_app: ToApp,
    state: Mutex<State>,
}

impl Control {
    pub fn new(to_app: ToApp) -> Control {
        let state = State { pages: HashMap::new(), owner: None, asked: 0, app: Who::None, keys: None };
        Control { to_app, state: Mutex::new(state) }
    }

    fn lock(&self) -> MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(|e| e.into_inner())
    }

    pub fn join(&self, id: u64, to_page: Sender<Message>) {
        let mut s = self.lock();
        if let Some(keys) = &s.keys {
            let _ = to_page.try_send(Message::text(keys.clone()));
        }
        s.pages.insert(id, to_page);
        self.to_app.send(format!("viewers\t{}", s.pages.len()));
        s.tell(id);
    }

    pub fn left(&self, id: u64) {
        let mut s = self.lock();
        if s.pages.remove(&id).is_none() {
            return;
        }
        self.let_go(&mut s, id);
        self.to_app.send(format!("viewers\t{}", s.pages.len()));
    }

    pub fn take(&self, id: u64) {
        let mut s = self.lock();
        if s.owner == Some(id) || !s.pages.contains_key(&id) {
            return;
        }
        if s.owner.replace(id).is_some() && s.app == Who::Web {
            // From one viewer to another: the app needn't know, but nothing may stay held down.
            self.to_app.send("release".into());
        } else {
            self.to_app.send("take".into());
            s.asked += 1;
        }
        s.tell_all();
    }

    /// The viewer lets go, or stopped answering. Does nothing if it isn't in control.
    pub fn leave(&self, id: u64) {
        self.let_go(&mut self.lock(), id);
    }

    fn let_go(&self, s: &mut State, id: u64) {
        if s.owner != Some(id) {
            return;
        }
        s.owner = None;
        self.to_app.send("release".into());
        self.to_app.send("leave".into());
        if s.app == Who::Web {
            s.app = Who::None;
        }
        s.tell_all();
    }

    pub fn input(&self, id: u64, input: Input) {
        let s = self.lock();
        if s.owner == Some(id) && s.app == Who::Web {
            self.to_app.send(input.to_text());
        }
    }

    pub fn app_says(&self, who: Who) {
        let mut s = self.lock();
        match who {
            Who::Web => {
                s.asked = s.asked.saturating_sub(1);
                if s.owner.is_none() && s.asked == 0 {
                    // Whoever asked has gone.
                    self.to_app.send("leave".into());
                    return;
                }
            }
            Who::Device => {
                s.asked = 0;
                s.owner = None;
            }
            // While a `take` is on its way this is about what was before it.
            Who::None if s.asked > 0 => {}
            Who::None => s.owner = None,
        }
        s.app = who;
        s.tell_all();
    }

    pub fn keys(&self, fields: &str) {
        let mut s = self.lock();
        let text = format!("keys\t{fields}");
        for page in s.pages.values() {
            let _ = page.try_send(Message::text(text.clone()));
        }
        s.keys = Some(text);
    }
}

impl State {
    fn tell(&self, id: u64) {
        let who = match (self.app, self.owner) {
            (Who::Device, _) => "device",
            (Who::Web, Some(o)) if o == id => "you",
            (_, Some(o)) if o != id => "other",
            _ => "none",
        };
        if let Some(page) = self.pages.get(&id) {
            let _ = page.try_send(Message::text(format!("control\t{who}")));
        }
    }

    fn tell_all(&self) {
        for &id in self.pages.keys() {
            self.tell(id);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::mpsc::Receiver as AppRx;
    use tokio::sync::mpsc::{Receiver, channel};

    #[test]
    fn page_messages() {
        use FromPage as P;
        let ok = |t: &str, p: P| assert_eq!(P::parse(t), Some(p), "{t:?}");
        ok("alive", P::Alive);
        ok("drawn\t4294967295", P::Drawn(u32::MAX));
        ok("take", P::Take);
        ok("key\t4\t1", P::Input(Input::Key { usage: 4, down: true }));
        ok("key\t231\t0", P::Input(Input::Key { usage: 231, down: false }));
        ok("point\t0\t32767\t7\t-127", P::Input(Input::Point { x: 0, y: 32767, buttons: 7, wheel: -127 }));
        ok("move\t-127\t127\t0\t0", P::Input(Input::Move { dx: -127, dy: 127, buttons: 0, wheel: 0 }));
        for t in [
            "",
            "x",
            "key",
            "key\t4",
            "key\t3\t1",
            "key\t232\t1",
            "key\t200\t1",
            "key\t4\t2",
            "key\t4\t1\t1",
            "key\ta\t1",
            "point\t-1\t0\t0\t0",
            "point\t32768\t0\t0\t0",
            "point\t0\t0\t8\t0",
            "point\t0\t0\t0\t128",
            "move\t-128\t0\t0\t0",
            "move\t0\t0\t0",
            "drawn\t-1",
            "drawn\t4294967296",
            "take\t1",
            "release\nkey\t4\t1",
            "point\t1.5\t0\t0\t0",
        ] {
            assert_eq!(P::parse(t), None, "{t:?}");
        }
    }

    struct Page(Receiver<Message>);
    impl Page {
        fn last(&mut self) -> String {
            let mut last = String::new();
            while let Ok(m) = self.0.try_recv() {
                last = m.into_text().unwrap().to_string();
            }
            last
        }
    }

    fn rig(pages: u64) -> (Control, AppRx<String>, Vec<Page>) {
        let (to_app, app) = ToApp::fake();
        let c = Control::new(to_app);
        let pages = (0..pages)
            .map(|id| {
                let (tx, rx) = channel(64);
                c.join(id, tx);
                Page(rx)
            })
            .collect();
        (c, app, pages)
    }

    fn said(app: &AppRx<String>) -> Vec<String> {
        app.try_iter().collect()
    }

    const A: Input = Input::Key { usage: 4, down: true };

    #[test]
    fn taking_and_leaving() {
        let (c, app, mut p) = rig(2);
        assert_eq!(said(&app), ["viewers\t1", "viewers\t2"]);
        c.input(0, A);
        c.take(0);
        c.input(0, A);
        assert_eq!(said(&app), ["take"], "no keys before the app agrees");
        assert_eq!((p[0].last(), p[1].last()), ("control\tnone".into(), "control\tother".into()));
        c.app_says(Who::Web);
        assert_eq!((p[0].last(), p[1].last()), ("control\tyou".into(), "control\tother".into()));
        c.input(0, A);
        c.input(1, A);
        assert_eq!(said(&app), ["key\t4\t1"]);
        c.take(1);
        assert_eq!(said(&app), ["release"]);
        c.input(0, A);
        c.leave(0);
        assert_eq!(said(&app), [""; 0]);
        assert_eq!((p[0].last(), p[1].last()), ("control\tother".into(), "control\tyou".into()));
        c.left(1);
        assert_eq!(said(&app), ["release", "leave", "viewers\t1"]);
        c.left(1);
        assert!(said(&app).is_empty());
        assert_eq!(p[0].last(), "control\tnone");
    }

    #[test]
    fn device_takes_over() {
        let (c, app, mut p) = rig(1);
        c.take(0);
        c.app_says(Who::Web);
        c.app_says(Who::Device);
        assert_eq!(p[0].last(), "control\tdevice");
        said(&app);
        c.input(0, A);
        assert!(said(&app).is_empty());
        c.take(0);
        c.app_says(Who::Device);
        assert_eq!(said(&app), ["take"]);
        assert_eq!(p[0].last(), "control\tdevice", "refused");
        c.app_says(Who::None);
        assert_eq!(p[0].last(), "control\tnone");
    }

    #[test]
    fn answers_that_come_late() {
        let (c, app, mut p) = rig(1);
        c.take(0);
        c.leave(0);
        c.take(0);
        // The app answers all three in turn.
        c.app_says(Who::Web);
        c.app_says(Who::None);
        c.app_says(Who::Web);
        assert_eq!(p[0].last(), "control\tyou");
        assert_eq!(said(&app), ["viewers\t1", "take", "release", "leave", "take"]);

        // The device took over as we asked; then the app agrees after all, but nobody wants it.
        let (c, app, _p) = rig(1);
        c.take(0);
        c.app_says(Who::Device);
        c.app_says(Who::Web);
        assert_eq!(said(&app).last().unwrap(), "leave");
    }
}
