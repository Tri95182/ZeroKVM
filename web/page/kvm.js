// The page: shows the computer's picture and sends it keys and the mouse. src/http.rs, src/video.rs
// and src/control.rs are the other end.
import * as K from './keys.js';

const $ = (id) => document.getElementById(id);
const stage = $('stage'), screen = $('screen'), typing = $('typing'), keys = $('keys');
const draw = screen.getContext('2d', { alpha: false });
const fingers = matchMedia('(any-pointer: coarse)');

/* ---- The connection ---- */

let ws = null;
let heard = 0; // when the ZeroKVM last said anything
let tries = 0;
let mine = false; // we control the computer
let who = 'none';
let wanted = false; // take control again after a lost connection
let fresh = true; // this connection has shown nothing yet
let full = false; // too many people are watching

function connect() {
  clearTimeout(connect.timer);
  hangUp();
  const s = new WebSocket(`wss://${location.host}/ws`);
  ws = s;
  s.binaryType = 'arraybuffer';
  fresh = true;
  heard = performance.now();
  s.onopen = () => { if (ws === s) heard = performance.now(); };
  s.onmessage = (e) => {
    if (ws !== s) return;
    heard = performance.now();
    if (typeof e.data === 'string') words(e.data.split('\t'));
    else picture(s, e.data);
  };
  s.onclose = (e) => {
    if (ws !== s) return;
    if (e.code === 4001) return location.replace('/');
    lost();
  };
}

function hangUp() {
  const s = ws;
  ws = null;
  if (s) s.close();
}

async function lost() {
  hangUp();
  setControl('none');
  if (document.hidden) return;
  if (!full) notice('waiting', 'Connection lost', 'Trying again…');
  // Is it the network, or is our login over?
  try {
    const r = await fetch('/session', { signal: AbortSignal.timeout?.(5000) });
    if (r.status === 401) return location.replace('/');
  } catch { /* the network */ }
  if (ws || document.hidden) return;
  connect.timer = setTimeout(connect, Math.min(500 * 2 ** tries++, 5000));
}

const say = (text) => { if (ws?.readyState === WebSocket.OPEN) ws.send(text); };

// Says that we are still here, and notices when the ZeroKVM isn't.
setInterval(() => {
  if (!ws) return;
  say('alive');
  if (performance.now() - heard > 6000) lost();
}, 1000);

// Out of sight there is nothing to see, and no key may stay down.
document.addEventListener('visibilitychange', () => {
  if (document.hidden) {
    release();
    clearTimeout(connect.timer);
    hangUp();
    setControl('none');
  } else {
    tries = 0;
    notice('waiting', 'Connecting…');
    connect();
    keepAwake();
  }
});
const keepAwake = () => navigator.wakeLock?.request('screen').catch(() => {});

function words([word, ...f]) {
  if (word === 'control') {
    if (fresh && !tries) notice('waiting', 'Waiting for the picture…');
    setControl(f[0]);
    if (f[0] === 'none' && wanted) take();
  } else if (word === 'status') {
    const [state, title, ...lines] = f;
    settled();
    notice(state, title, lines.filter(Boolean).join('\n'));
  } else if (word === 'picture') {
    notice();
  } else if (word === 'keys') {
    $('keys-off').hidden = f[0] === 'ready';
    $('keys-off').textContent = f[1] || 'Keys don’t reach the computer.';
  } else if (word === 'full') {
    full = true;
    notice('waiting', 'Too many people are watching', 'Close the page on another phone or laptop.');
  }
}

/** This connection works. */
function settled() {
  fresh = full = false;
  tries = 0;
}

/** Say something instead of the picture; with nothing to say, show the picture. */
function notice(state, title = '', text = '') {
  const n = $('notice');
  n.hidden = !state;
  n.className = state || '';
  $('title').textContent = title;
  $('words').textContent = text;
  showWho();
}

let toastTimer;
function toast(text) {
  $('toast').textContent = text;
  $('toast').classList.add('on');
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => $('toast').classList.remove('on'), 2500);
}

/* ---- The picture ---- */

// One message comes at a time; the next one only after we said that this one is drawn.
async function picture(s, data) {
  const v = new DataView(data);
  const count = v.getUint8(1), serial = v.getUint32(4, true);
  const w = v.getUint16(8, true), h = v.getUint16(10, true);
  const pieces = [];
  let at = 12 + 12 * count;
  for (let i = 0; i < count; i++) {
    const o = 12 + 12 * i, size = v.getUint32(o + 8, true);
    const jpeg = new Blob([new Uint8Array(data, at, size)], { type: 'image/jpeg' });
    pieces.push(createImageBitmap(jpeg).then((image) => [image, v.getUint16(o, true), v.getUint16(o + 2, true)]));
    at += size;
  }
  let images;
  try {
    images = await Promise.all(pieces);
  } catch {
    if (ws === s) lost(); // damaged; a new connection starts with a whole picture
    return;
  }
  if (ws !== s) return;
  if (screen.width !== w || screen.height !== h) {
    screen.width = w;
    screen.height = h;
    place();
  }
  for (const [image, x, y] of images) {
    draw.drawImage(image, x, y);
    image.close();
  }
  if (fresh) {
    settled();
    notice();
  }
  s.send(`drawn\t${serial}`);
}

/** Where the picture is on the stage: its corner, its scale, and how far zoomed in. */
const view = { x: 0, y: 0, scale: 1, zoom: 1 };

function place() {
  const W = stage.clientWidth, H = stage.clientHeight;
  const base = Math.min(W / screen.width, H / screen.height);
  view.zoom = Math.min(Math.max(view.zoom, 1), 8);
  view.scale = base * view.zoom;
  const fit = (at, room, size) => (size <= room ? (room - size) / 2 : Math.min(0, Math.max(room - size, at)));
  view.x = fit(view.x, W, screen.width * view.scale);
  view.y = fit(view.y, H, screen.height * view.scale);
  screen.style.transform = `translate(${view.x}px, ${view.y}px) scale(${view.scale})`;
  $('fit').hidden = view.zoom < 1.02;
}

/** Zoom so that the picture's point (px, py) is at (x, y) on the stage. */
function zoomTo(zoom, px, py, x, y) {
  view.zoom = zoom;
  place();
  view.x = x - px * view.scale;
  view.y = y - py * view.scale;
  place();
}

$('fit').addEventListener('click', () => { view.zoom = 1; place(); });

// A phone's keyboard covers the page. Use what is left.
const app = $('app');
let tallest = 0;
function resize() {
  const vv = window.visualViewport;
  const h = vv ? vv.height : innerHeight;
  app.style.height = h + 'px';
  app.style.top = (vv ? vv.offsetTop : 0) + 'px';
  scrollTo(0, 0);
  place();
  if (view.zoom > 1 && at) show(at.x / 32767 * screen.width * view.scale + view.x, at.y / 32767 * screen.height * view.scale + view.y, 1);
}
let width = 0;
function keyboardGone() {
  const h = window.visualViewport?.height ?? innerHeight;
  if (innerWidth !== width) { width = innerWidth; tallest = 0; keyboardGone.was = false; }
  tallest = Math.max(tallest, h);
  const open = h < tallest - 100;
  // Closed with the phone's own button: then our button must say so too.
  if (keyboardGone.was && !open) typing.blur();
  keyboardGone.was = open;
}
for (const target of [window, window.visualViewport].filter(Boolean)) target.addEventListener('resize', () => { keyboardGone(); resize(); });
window.visualViewport?.addEventListener('scroll', resize);
new ResizeObserver(place).observe(stage);

/** Move a zoomed picture so that a place near or past the stage's edge comes into view. */
function show(x, y, speed) {
  const M = 44, W = stage.clientWidth, H = stage.clientHeight;
  const over = (v, size) => (v < M ? M - v : v > size - M ? size - M - v : 0);
  const dx = over(x, W), dy = over(y, H);
  if (!dx && !dy) return;
  view.x += dx * speed;
  view.y += dy * speed;
  place();
}

/* ---- Control ---- */

function take() {
  wanted = true;
  say('take');
}

function setControl(now) {
  who = now;
  const was = mine;
  mine = now === 'you';
  if (was && !mine) forget();
  if (now === 'other' || now === 'device') wanted = false;
  if (mine && !was) {
    wanted = true;
    if (!localStorage.getItem('seen')) {
      localStorage.setItem('seen', '1');
      help();
    }
  }
  stage.classList.toggle('mine', mine);
  for (const b of document.querySelectorAll('#bar button:not(#b-more), .needs')) b.disabled = !mine;
  showWho();
}

function showWho() {
  $('watching').hidden = mine || !ws || full;
  $('who').textContent = {
    other: 'Someone else is in control.',
    device: 'The ZeroKVM itself is in control.',
  }[who] ?? 'You’re only watching.';
}

$('take').addEventListener('click', take);

// What goes to the computer, in order and with a short pause between, so that it notices each one.
// Movements that still wait are joined into one.
const line = [];
let pumping = false;
let lineButtons = 0;

function send(item) {
  if (!mine) return;
  const last = line.at(-1);
  if (item.kind !== 'key') {
    // Where a button goes down or up matters: nothing is joined to that one.
    item.fixed = item.buttons !== lineButtons || item.wheel !== 0;
    lineButtons = item.buttons;
  }
  const joins = last && item.kind !== 'key' && last.kind === item.kind && !last.fixed && !item.fixed;
  if (joins && item.kind === 'point') line[line.length - 1] = item;
  else if (joins && Math.abs(last.dx + item.dx) < 128 && Math.abs(last.dy + item.dy) < 128) {
    last.dx += item.dx;
    last.dy += item.dy;
  } else line.push(item);
  if (!pumping) pump();
}

function pump() {
  const m = line.shift();
  pumping = !!m;
  if (!m) return;
  if (m.kind === 'key') say(`key\t${m.usage}\t${m.down ? 1 : 0}`);
  else if (m.kind === 'point') say(`point\t${m.x}\t${m.y}\t${m.buttons}\t${m.wheel}`);
  else if (m.kind === 'move') say(`move\t${m.dx}\t${m.dy}\t${m.buttons}\t${m.wheel}`);
  setTimeout(pump, m.ms ?? 8);
}

/** Let go of everything, here and on the computer. */
function release() {
  if (mine) say('release');
  forget();
}
function forget() {
  line.length = lineButtons = 0;
  down.clear();
  buttons = 0;
  for (const b of sticky.values()) b.state = 0;
  showSticky();
  clearTimeout(gesture?.timer);
  gesture = null;
}

/* ---- Mouse ---- */

let trackpad = localStorage.getItem('trackpad') === '1';
let at = null; // where we put the pointer, 0 to 32767
let buttons = 0;

const point = (p, buttons = 0, wheel = 0) => { at = p; send({ kind: 'point', x: p.x, y: p.y, buttons, wheel }); };

function move(dx, dy, buttons = 0, wheel = 0) {
  // One message carries 127 at most.
  do {
    const x = Math.max(-127, Math.min(127, dx)), y = Math.max(-127, Math.min(127, dy));
    send({ kind: 'move', dx: x, dy: y, buttons, wheel });
    dx -= x; dy -= y; wheel = 0;
  } while (dx || dy);
}

/** The place on the computer's screen under a place on the page; null beside the picture unless clamped. */
function under(e, clamp) {
  const box = stage.getBoundingClientRect();
  let x = (e.clientX - box.left - view.x) / (screen.width * view.scale);
  let y = (e.clientY - box.top - view.y) / (screen.height * view.scale);
  if (!clamp && (x < 0 || y < 0 || x > 1 || y > 1)) return null;
  x = Math.min(1, Math.max(0, x));
  y = Math.min(1, Math.max(0, y));
  return { x: Math.round(x * 32767), y: Math.round(y * 32767) };
}

/** Press and let go. p is where; null: where the pointer is. */
function click(p, button) {
  const press = trackpad ? (b) => move(0, 0, b) : (b) => point(p, b);
  withSticky(() => {
    press(0);
    press(button);
    line.push({ kind: 'pause', ms: 30 }); // some programs miss a very short click
    press(0);
  });
}

let wheelRest = 0;
function wheel(steps, p) {
  wheelRest += steps;
  const whole = Math.trunc(wheelRest);
  if (!whole) return;
  wheelRest -= whole;
  const n = Math.max(-127, Math.min(127, whole));
  if (trackpad) move(0, 0, buttons, n);
  else if (p) point(p, buttons, n);
}

/* Fingers */

const SLOP = 10, LONG = 500, STEP = 24;
const touching = new Map(); // fingers on the stage
let gesture = null;
let lastTap = { t: 0, x: 0, y: 0 };
let dragMode = false;

function fingerDown(e) {
  touching.set(e.pointerId, { x: e.clientX, y: e.clientY });
  try { stage.setPointerCapture(e.pointerId); } catch { /* already gone */ }
  if (touching.size === 1) {
    const again = e.timeStamp - lastTap.t < 300 && Math.hypot(e.clientX - lastTap.x, e.clientY - lastTap.y) < 40;
    const g = { kind: 'press', x: e.clientX, y: e.clientY, lastX: e.clientX, lastY: e.clientY, held: 0, again };
    g.timer = setTimeout(() => {
      g.kind = 'over';
      const p = under({ clientX: g.x, clientY: g.y });
      if (!mine || (!p && !trackpad)) return;
      click(p, 2);
      ring(g.x, g.y);
      navigator.vibrate?.(15);
    }, LONG);
    gesture = g;
  } else if (touching.size === 2 && gesture) {
    clearTimeout(gesture.timer);
    drop(gesture);
    const m = middle();
    gesture = { kind: 'two', start: m, last: m };
  } else if (gesture) {
    drop(gesture);
    gesture.kind = 'over';
  }
}

/** Let go of the button that a one-finger drag holds. */
function drop(g) {
  cancelAnimationFrame(g.frame);
  if (!g.held) return;
  g.held = buttons = 0;
  if (trackpad) move(0, 0, 0);
  else if (at) point(at, 0);
}

function middle() {
  const [a, b] = [...touching.values()];
  return { x: (a.x + b.x) / 2, y: (a.y + b.y) / 2, apart: Math.max(1, Math.hypot(a.x - b.x, a.y - b.y)) };
}

function fingerMove(e) {
  const f = touching.get(e.pointerId), g = gesture;
  if (!f || !g) return;
  f.x = e.clientX;
  f.y = e.clientY;
  if (g.kind === 'press' && Math.hypot(f.x - g.x, f.y - g.y) > SLOP) {
    clearTimeout(g.timer);
    g.kind = mine ? 'drag' : 'over';
    if (mine && (dragMode || g.again)) {
      const p = under({ clientX: g.x, clientY: g.y }, true);
      if (!trackpad) point(p, 0);
      g.held = buttons = 1;
      if (trackpad) move(0, 0, 1);
      else point(p, 1);
    }
    if (mine && !trackpad && view.zoom > 1) follow(g, f);
  }
  if (g.kind === 'drag') {
    if (trackpad) {
      const dx = f.x - g.lastX, dy = f.y - g.lastY;
      // A quick stroke goes further, as on a laptop's trackpad.
      const speed = 1.2 + Math.min(2.5, Math.hypot(dx, dy) / 12);
      const x = Math.round(dx * speed), y = Math.round(dy * speed);
      if (!x && !y) return;
      move(x, y, buttons);
    } else {
      point(under(e, true), buttons);
    }
    g.lastX = f.x;
    g.lastY = f.y;
    return;
  }
  if (g.kind === 'over' || g.kind === 'press') return;

  const m = middle();
  if (g.kind === 'two') {
    const pinched = Math.abs(m.apart - g.start.apart), moved = Math.hypot(m.x - g.start.x, m.y - g.start.y);
    if (pinched > 24 && pinched > moved) {
      const box = stage.getBoundingClientRect();
      g.kind = 'pinch';
      g.zoom = view.zoom;
      g.start = m;
      g.px = (m.x - box.left - view.x) / view.scale;
      g.py = (m.y - box.top - view.y) / view.scale;
    } else if (moved > 12) {
      g.kind = mine ? 'scroll' : 'over';
      g.where = under({ clientX: g.start.x, clientY: g.start.y }, true);
      g.last = m;
      wheelRest = 0;
    }
  }
  if (g.kind === 'pinch') {
    const box = stage.getBoundingClientRect();
    zoomTo(g.zoom * m.apart / g.start.apart, g.px, g.py, m.x - box.left, m.y - box.top);
  } else if (g.kind === 'scroll') {
    wheel((m.y - g.last.y) / STEP, g.where);
    g.last = m;
  }
}

/** While a finger stays near the edge of a zoomed picture, move the picture along. */
function follow(g, f) {
  if (gesture !== g || g.kind !== 'drag') return;
  const box = stage.getBoundingClientRect(), x = view.x, y = view.y;
  show(f.x - box.left, f.y - box.top, 0.12);
  if (x !== view.x || y !== view.y) point(under({ clientX: f.x, clientY: f.y }, true), buttons);
  g.frame = requestAnimationFrame(() => follow(g, f));
}

function fingerUp(e) {
  if (!touching.delete(e.pointerId)) return;
  const g = gesture;
  if (!g) return;
  clearTimeout(g.timer);
  if (g.kind === 'press' && e.type === 'pointerup') {
    const p = under({ clientX: g.x, clientY: g.y });
    if (!mine && who === 'none' && ws) take();
    else if (mine && (p || trackpad)) {
      click(p, 1);
      ring(g.x, g.y);
      lastTap = { t: e.timeStamp, x: g.x, y: g.y };
    }
  }
  if (g.kind === 'drag') drop(g);
  if (g.kind !== 'press' || touching.size) g.kind = 'over';
  if (!touching.size) gesture = null;
}

function ring(x, y) {
  const box = stage.getBoundingClientRect();
  const to = `translate(${x - box.left}px, ${y - box.top}px)`;
  $('ring').animate?.([{ opacity: 1, transform: to + ' scale(.4)' }, { opacity: 0, transform: to }], { duration: 350, easing: 'ease-out' });
}

/* A laptop's mouse */

const locked = () => document.pointerLockElement === stage;

function mouse(e) {
  if (!mine) {
    if (e.type === 'pointerdown' && who === 'none' && ws) take();
    return;
  }
  const now = e.type === 'pointercancel' ? 0 : e.buttons & 7;
  if (trackpad) {
    if (!locked()) {
      if (e.type === 'pointerdown') {
        stage.requestPointerLock?.();
        toast('Press Esc to get your mouse back.');
      }
      return;
    }
    buttons = now;
    return move(Math.round(e.movementX), Math.round(e.movementY), buttons);
  }
  const p = under(e, buttons !== 0);
  if (!p) return;
  if (e.type === 'pointerdown') stage.setPointerCapture(e.pointerId);
  buttons = now;
  point(p, buttons);
}

for (const type of ['pointerdown', 'pointermove', 'pointerup', 'pointercancel']) {
  stage.addEventListener(type, (e) => {
    if (e.target.closest('button')) return;
    if (type === 'pointermove' ? false : e.pointerType !== 'touch') e.preventDefault();
    if (e.pointerType !== 'touch') return mouse(e);
    ({ pointerdown: fingerDown, pointermove: fingerMove })[type]?.(e);
    if (type === 'pointerup' || type === 'pointercancel') fingerUp(e);
  });
}
stage.addEventListener('wheel', (e) => {
  e.preventDefault();
  if (!mine || (trackpad && !locked())) return;
  const step = [100, 3, 0.3][e.deltaMode];
  wheel(-e.deltaY / step, under(e));
}, { passive: false });
stage.addEventListener('contextmenu', (e) => e.preventDefault());
// Keeps the keyboard open, and stops iOS from zooming, selecting and scrolling.
stage.addEventListener('touchstart', (e) => { if (!e.target.closest('button')) e.preventDefault(); }, { passive: false });
for (const t of ['gesturestart', 'gesturechange']) document.addEventListener(t, (e) => e.preventDefault(), { passive: false });
document.addEventListener('touchmove', (e) => { if (!e.target.closest?.('dialog, #bar')) e.preventDefault(); }, { passive: false });
document.addEventListener('dblclick', (e) => e.preventDefault());
document.addEventListener('pointerlockchange', () => { if (!locked() && trackpad && !fingers.matches) release(); });

/* ---- Keys ---- */

const key = (usage, down) => send({ kind: 'key', usage, down });

// Ctrl, Alt and the like: 1 is for the next key or click, 2 stays down until tapped again.
const sticky = new Map([[K.CTRL, 'Ctrl'], [K.ALT, 'Alt'], [K.SHIFT, 'Shift'], [K.WIN, 'Win']].map(([u, name]) => [u, { name, state: 0 }]));

function tapSticky(usage) {
  const s = sticky.get(usage);
  s.state = (s.state + 1) % 3;
  if (s.state === 2) key(usage, true);
  if (s.state === 0) key(usage, false);
  showSticky();
}

function showSticky() {
  for (const [usage, s] of sticky) {
    const b = keys.querySelector(`[data-usage="${usage}"]`);
    b?.setAttribute('aria-pressed', ['false', 'mixed', 'true'][s.state]);
    b?.setAttribute('aria-label', s.name + ['', ', for the next key', ', held down'][s.state]);
  }
}

/** Press the keys that wait for the next one. Returns what lets go of them. */
function armSticky(more = []) {
  const held = [...sticky].filter(([, s]) => s.state === 1).map(([u, s]) => { s.state = 0; return u; });
  for (const u of more) if (!held.includes(u) && sticky.get(u)?.state !== 2) held.push(u);
  showSticky();
  held.forEach((u) => key(u, true));
  return () => held.reverse().forEach((u) => key(u, false));
}
function withSticky(act, more) {
  const letGo = armSticky(more);
  act();
  letGo();
}
const stroke = (usage, shift) => withSticky(() => { key(usage, true); key(usage, false); }, shift ? [K.SHIFT] : []);

/* The phone's keyboard. It changes words as you type (suggestions, corrections), so we go by the text in
   a hidden field, not by its keys. The field always has something in it, or Backspace would do nothing. */

const FILL = ' '.repeat(24);
let text = FILL;

function refill() {
  typing.value = text = FILL;
  typing.setSelectionRange(FILL.length, FILL.length);
}

typing.addEventListener('input', (e) => {
  if (!mine) return refill();
  const { erase, type } = K.difference(text, typing.value);
  text = typing.value;
  for (let i = 0; i < erase; i++) stroke(K.BACKSPACE);
  for (const char of type) {
    const list = K.strokes(char);
    if (list) list.forEach(([usage, shift]) => stroke(usage, shift));
    else toast(`${char} isn’t on a US keyboard.`);
  }
  // Start afresh where the phone doesn't mind: at a new line, or once there is a lot.
  if (!e.isComposing && (type.includes('\n') || text.length < 8 || text.length > 300)) refill();
});
typing.addEventListener('focus', () => { refill(); showTyping(true); });
typing.addEventListener('blur', () => showTyping(false));

function showTyping(on) {
  $('b-type').setAttribute('aria-pressed', on);
  app.classList.toggle('typing', on);
  showKeys(on || keysWanted);
}

/* A real keyboard, by where the key is. */

const down = new Set();

function typed(e) {
  if (!mine || document.querySelector('dialog[open]')) return;
  const inField = e.target === typing;
  if (!inField && e.target.closest?.('button')) return;
  // In the hidden field the text tells what was typed; here only what isn't text.
  if (inField && !e.ctrlKey && !e.altKey && !e.metaKey
    && (e.isComposing || [...e.key].length === 1 || ['Enter', 'Backspace', 'Unidentified', 'Process', 'Dead', 'Shift', 'CapsLock'].includes(e.key))) return;
  const usage = K.CODES.get(e.code) ?? K.CODES.get(e.key);
  if (!usage) return;
  e.preventDefault();
  if (e.repeat) return; // the computer repeats keys itself
  if (down.has(usage)) return;
  down.add(usage);
  if (usage < 224) {
    const letGo = armSticky();
    key(usage, true);
    letGo();
  } else key(usage, true);
}
function untyped(e) {
  const usage = K.CODES.get(e.code) ?? K.CODES.get(e.key);
  // Macs don't say when a key goes up while Command is down.
  if (usage === K.WIN || usage === 231) for (const u of [...down]) if (u < 224) { down.delete(u); key(u, false); }
  if (down.delete(usage)) { e.preventDefault(); key(usage, false); }
}
addEventListener('keydown', typed);
addEventListener('keyup', untyped);
addEventListener('blur', release);
addEventListener('pagehide', release);

/* The keys a phone lacks */

const special = [
  // name, number, spoken name, page
  ['Esc', K.ESC], ['Tab', K.TAB], ['Ctrl', K.CTRL], ['Alt', K.ALT], ['Shift', K.SHIFT], ['Win', K.WIN], ['Del', K.DEL, 'Delete'],
  ['←', 80, 'Left'], ['↑', 82, 'Up'], ['↓', 81, 'Down'], ['→', 79, 'Right'], ['Enter', K.ENTER], ['Ctrl Alt Del', 'cad', 'Ctrl Alt Delete'], ['F1–12', 'page', 'F keys'],
  ...Array.from({ length: 12 }, (_, i) => ['F' + (i + 1), 58 + i, null, 2]),
  ['Home', 74, null, 2], ['End', 77, null, 2], ['PgUp', 75, 'Page up', 2], ['PgDn', 78, 'Page down', 2], ['Ins', 73, 'Insert', 2],
  ['Bksp', K.BACKSPACE, 'Backspace', 2], ['Back', 'page', 'Back to the other keys', 2],
];
for (const [name, usage, spoken, page = 1] of special) {
  const b = document.createElement('button');
  b.type = 'button';
  b.textContent = name;
  b.className = 'on-' + page;
  if (name.length > 5) b.classList.add('small');
  if (spoken) b.setAttribute('aria-label', spoken);
  if (sticky.has(usage)) {
    b.dataset.usage = usage;
    b.addEventListener('click', () => tapSticky(usage));
  } else if (usage === 'page') {
    b.addEventListener('click', () => keys.classList.toggle('second'));
  } else if (usage === 'cad') {
    b.addEventListener('click', ctrlAltDel);
  } else {
    // Down for as long as it is touched, so that arrows repeat.
    let letGo = null;
    b.addEventListener('pointerdown', () => {
      if (letGo || !mine) return;
      const mods = armSticky();
      key(usage, true);
      letGo = () => { key(usage, false); mods(); letGo = null; };
    });
    for (const t of ['pointerup', 'pointercancel', 'pointerleave']) b.addEventListener(t, () => letGo?.());
    // From a screen reader or a keyboard there is only a click.
    b.addEventListener('click', (e) => { if (e.detail === 0) stroke(usage); });
  }
  keys.append(b);
}
// Pressing one of our buttons must not take the focus: the phone would close its keyboard.
for (const area of [keys, $('bar'), $('fit'), $('take')]) area.addEventListener('mousedown', (e) => e.preventDefault());
showSticky();

function ctrlAltDel() {
  for (const u of [K.CTRL, K.ALT, K.DEL]) key(u, true);
  for (const u of [K.DEL, K.ALT, K.CTRL]) key(u, false);
}

/* ---- Buttons ---- */

let keysWanted = false;
function showKeys(on) {
  keys.hidden = !on;
  $('b-keys').setAttribute('aria-pressed', on);
  place();
}
$('b-keys').addEventListener('click', () => { keysWanted = keys.hidden; showKeys(keysWanted); });
$('b-type').addEventListener('click', () => { if (document.activeElement === typing) typing.blur(); else typing.focus({ preventScroll: true }); });
$('b-drag').addEventListener('click', () => {
  dragMode = !dragMode;
  $('b-drag').setAttribute('aria-pressed', dragMode);
  toast(dragMode ? 'Moving a finger now drags with the button held.' : 'Moving a finger moves the pointer again.');
});

function showMode() {
  const b = $('b-mode');
  b.querySelector('span').textContent = trackpad ? 'Trackpad' : fingers.matches ? 'Touch' : 'Mouse';
  b.querySelector('use').setAttribute('href', trackpad ? '#i-pad' : '#i-touch');
  b.setAttribute('aria-label', trackpad ? 'Trackpad. Switch to pointing directly' : 'Pointing directly. Switch to trackpad');
}
$('b-mode').addEventListener('click', () => {
  trackpad = !trackpad;
  localStorage.setItem('trackpad', trackpad ? '1' : '0');
  if (locked()) document.exitPointerLock();
  showMode();
  if (!fingers.matches) toast(trackpad ? 'Click the picture to use your mouse on the computer.' : 'The pointer goes where your mouse is.');
  else toast(trackpad ? 'The screen is now a trackpad: move a finger to move the pointer.' : 'Tap where you want to click.');
});
showMode();

const more = $('more'), helpBox = $('help');
$('b-more').addEventListener('click', () => { typing.blur(); more.showModal(); });

function help() {
  const list = fingers.matches
    ? [['Tap', 'Click'], ['Hold a finger still', 'Right-click'], ['Move a finger', 'Move the pointer'], ['Tap, then move', 'Drag. Or turn on Drag below'],
      ['Move two fingers', 'Scroll'], ['Pinch', 'Zoom the picture'], ['Touch', 'Tap it to change to a trackpad, if clicks land in the wrong place']]
    : [['Mouse and keyboard', 'Go to the computer while this window is in front'], ['Mouse', 'Click it to change to a trackpad, if clicks land in the wrong place'],
      ['Full screen', 'Lets more shortcuts through']];
  $('gestures').replaceChildren(...list.flatMap(([a, b]) => {
    const dt = document.createElement('dt'), dd = document.createElement('dd');
    dt.textContent = a;
    dd.textContent = b;
    return [dt, dd];
  }));
  helpBox.showModal();
}

const actions = {
  cad: ctrlAltDel,
  win: () => stroke(K.WIN),
  help,
  leave() { wanted = false; release(); say('leave'); },
  close() {},
  async full() {
    if (document.fullscreenElement) return document.exitFullscreen();
    await document.documentElement.requestFullscreen({ navigationUI: 'hide' }).catch(() => {});
    navigator.keyboard?.lock?.().catch(() => {});
  },
  async logout() {
    release();
    await fetch('/logout', { method: 'POST' }).catch(() => {});
    location.replace('/');
  },
};
for (const d of [more, helpBox]) {
  d.addEventListener('click', (e) => {
    const act = e.target.dataset?.do;
    if (act || e.target === d) d.close();
    if (act) actions[act]();
  });
}
document.querySelector('[data-do="full"]').hidden = !document.documentElement.requestFullscreen;

/* ---- Start ---- */

setControl('none');
notice('waiting', 'Connecting…');
keyboardGone();
resize();
connect();
keepAwake();
