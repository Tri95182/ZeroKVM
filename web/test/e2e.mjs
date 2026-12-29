// The page in a real browser, against the stand-in app. Needs Playwright with Chromium.
//   node web/test/e2e.mjs            (web/target/release/zerokvm-web must be built)
import assert from 'node:assert/strict';
import { createRequire } from 'node:module';
import { mkdirSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { startApp, startRelay, raw, sleep } from './rig.mjs';

const require = createRequire(import.meta.url);
const { chromium, devices } = require('playwright');
const shots = join(dirname(fileURLToPath(import.meta.url)), '../shots');
mkdirSync(shots, { recursive: true });

const app = await startApp({ args: ['--still'] });
const password = await app.password();
await app.ready();
const browser = await chromium.launch();
const errors = [];
const only = process.argv[2];

async function open(options) {
  const context = await browser.newContext({ ignoreHTTPSErrors: true, ...options });
  const page = await context.newPage();
  page.on('pageerror', (e) => errors.push(e));
  page.on('console', (m) => { if (m.type() === 'error' && !/40[13]|429|ERR_/.test(m.text())) errors.push(m.text()); });
  await page.goto(app.url);
  return page;
}
async function login(page) {
  await page.fill('#password', password.toUpperCase().replaceAll('-', ' '));
  await page.click('#go');
  await page.waitForSelector('#screen');
  await app.heard(/viewers\t[1-9]/);
}
async function control(page) {
  await page.click('#take');
  const heard = app.heard(/take|release/);
  await page.waitForSelector('#stage.mine');
  await heard;
  if (await page.locator('#help').isVisible()) await page.click('#help .main');
  await app.forget();
}
const pixel = (page, x, y) => page.evaluate(([x, y]) => [...document.querySelector('canvas').getContext('2d').getImageData(x, y, 1, 1).data].slice(0, 3), [x, y]);
async function same(page, where, by) {
  for (const [x, y, ...rgb] of where) {
    const got = await pixel(page, x, y);
    assert.ok(got.every((v, i) => Math.abs(v - rgb[i]) <= by), `at ${x},${y}: ${got}, not ${rgb}`);
  }
}
const CORNERS = [[4, 4, 255, 0, 0], [1275, 4, 0, 255, 0], [4, 715, 0, 0, 255], [1275, 715, 255, 255, 0], [200, 140, 244, 246, 248]];
const place = (page, fx, fy) => page.evaluate(([fx, fy]) => {
  const r = document.querySelector('canvas').getBoundingClientRect();
  return [r.left + r.width * fx, r.top + r.height * fy];
}, [fx, fy]);

const steps = {
  async 'login and the picture, on a phone'() {
    const page = this.phone = await open(devices['Pixel 7']);
    assert.equal(await page.title(), 'ZeroKVM');
    await page.fill('#password', 'aaaa-bbbb-cccc');
    await page.click('#go');
    await page.waitForFunction(() => /not the password/.test(document.querySelector('#problem').textContent));
    assert.equal((await page.context().cookies()).length, 0);
    await page.screenshot({ path: join(shots, 'login-wrong.png'), scale: 'device' });
    await page.reload();
    await page.screenshot({ path: join(shots, 'login.png'), scale: 'device' });
    await login(page);
    const [c] = await page.context().cookies();
    assert.ok(c.httpOnly && c.secure && c.sameSite === 'Strict');
    await page.waitForFunction(() => document.querySelector('canvas').width === 1280);
    await sleep(1000); // the sharp version follows
    await same(page, CORNERS, 6);
    await page.screenshot({ path: join(shots, 'watching.png'), scale: 'device' });
  },

  async 'the picture follows changes'() {
    const page = this.phone;
    app.tell('moving');
    await sleep(700);
    app.tell('still');
    await sleep(900);
    // The orange square is somewhere once, and left no trail: the window's text line is whole.
    const orange = await page.evaluate(() => {
      const d = document.querySelector('canvas').getContext('2d').getImageData(0, 0, 1280, 720).data;
      let n = 0;
      for (let i = 0; i < d.length; i += 4) if (d[i] > 235 && Math.abs(d[i + 1] - 120) < 25 && d[i + 2] < 40) n++;
      return n;
    });
    assert.ok(Math.abs(orange - 4096) < 200, `${orange} orange pixels`);
    app.tell('format rgb565');
    await sleep(900);
    await same(page, CORNERS, 8);
    app.tell('format uyvy');
    await sleep(900);
    await same(page, CORNERS, 6);
  },

  async 'tapping, holding, dragging'() {
    const page = this.phone;
    await control(page);
    await page.screenshot({ path: join(shots, 'portrait.png'), scale: 'device' });
    const [x, y] = await place(page, 0.25, 0.75);
    await page.touchscreen.tap(x, y);
    const near = (text, wanted) => {
      const [px, py, b, w] = text.split('\t').slice(1).map(Number);
      assert.ok(Math.abs(px - 8192) < 90 && Math.abs(py - 24575) < 160, text);
      assert.deepEqual([b, w], wanted);
    };
    near(await app.heard(/point/), [0, 0]);
    near(await app.heard(/point/), [1, 0]);
    near(await app.heard(/point/), [0, 0]);

    const cdp = this.cdp = await page.context().newCDPSession(page);
    this.touch = (type, ...points) => cdp.send('Input.dispatchTouchEvent', { type, touchPoints: points.map(([x, y], id) => ({ x, y, id })) });
    await app.forget();
    await this.touch('touchStart', [x, y]);
    await sleep(650);
    near(await app.heard(/point/), [0, 0]);
    near(await app.heard(/point/), [2, 0]);
    near(await app.heard(/point/), [0, 0]);
    await this.touch('touchEnd');
    assert.deepEqual(await app.forget(), []);

    // Moving a finger moves the pointer; with Drag on, it holds the button.
    const drag = async () => {
      await this.touch('touchStart', [x, y]);
      for (let i = 1; i <= 8; i++) { await this.touch('touchMove', [x + i * 8, y]); await sleep(15); }
      await this.touch('touchEnd');
      return (await app.forget()).map((l) => l.split('\t').map(Number).slice(1));
    };
    await sleep(400);
    let moves = await drag();
    assert.ok(moves.length >= 4 && moves.every((m) => m[2] === 0));
    assert.ok(moves.at(-1)[0] > moves[0][0]);
    await page.click('#b-drag');
    moves = await drag();
    assert.deepEqual([moves[0][2], moves.at(-1)[2]], [0, 0]);
    assert.ok(moves.slice(1, -1).every((m) => m[2] === 1));
    assert.ok(Math.abs(moves[1][0] - 8192) < 90, 'pressed where the finger went down');
    await page.click('#b-drag');
  },

  async 'two fingers'() {
    const page = this.phone;
    await sleep(400);
    const [x, y] = await place(page, 0.5, 0.5);
    await this.touch('touchStart', [x - 30, y], [x + 30, y]);
    for (let i = 1; i <= 10; i++) { await this.touch('touchMove', [x - 30, y - i * 10], [x + 30, y - i * 10]); await sleep(10); }
    await this.touch('touchEnd');
    const scroll = (await app.forget()).map((l) => l.split('\t').map(Number));
    const sum = scroll.reduce((n, m) => n + m[4], 0);
    assert.ok(sum <= -3 && sum >= -5 && scroll.every((m) => m[3] === 0), `scrolled ${sum}`);

    await this.touch('touchStart', [x - 30, y], [x + 30, y]);
    for (let i = 1; i <= 10; i++) { await this.touch('touchMove', [x - 30 - i * 6, y], [x + 30 + i * 6, y]); await sleep(10); }
    await this.touch('touchEnd');
    assert.deepEqual(await app.forget(), [], 'zooming sends nothing');
    const wide = await page.evaluate(() => document.querySelector('canvas').getBoundingClientRect().width / document.querySelector('#stage').clientWidth);
    assert.ok(wide > 1.4 && wide < 3.2, `zoomed ${wide}`);
    await page.screenshot({ path: join(shots, 'zoomed.png'), scale: 'device' });
    // A tap still lands on the spot under the finger.
    await page.touchscreen.tap(x, y);
    const p = (await app.heard(/point/)).split('\t').map(Number);
    assert.ok(Math.abs(p[1] - 16384) < 700 && Math.abs(p[2] - 16384) < 700, p.join());
    await page.click('#fit');
    await app.forget();
  },

  async 'typing with the phone’s keyboard'() {
    const page = this.phone;
    await page.click('#b-type');
    assert.ok(await page.evaluate(() => document.activeElement.id === 'typing'));
    const keysOf = (list) => list.filter((l) => l.startsWith('key')).map((l) => l.split('\t').slice(1).map(Number));
    await this.cdp.send('Input.insertText', { text: 'aB' });
    assert.deepEqual(keysOf(await app.forget()), [[4, 1], [4, 0], [225, 1], [5, 1], [5, 0], [225, 0]]);
    // As Android does it: a word grows, then a suggestion replaces it.
    for (const text of ['t', 'te', 'teh']) await this.cdp.send('Input.imeSetComposition', { text, selectionStart: text.length, selectionEnd: text.length });
    await this.cdp.send('Input.insertText', { text: 'the ' });
    const down = keysOf(await app.forget()).filter((k) => k[1]).map((k) => k[0]);
    assert.deepEqual(down, [23, 8, 11, 42, 42, 11, 8, 44]);
    await page.keyboard.press('Backspace');
    await page.keyboard.press('Enter');
    assert.deepEqual(keysOf(await app.forget()), [[42, 1], [42, 0], [40, 1], [40, 0]]);

    // Ctrl for one key, then held.
    await page.click('#keys button:text-is("Ctrl")');
    assert.ok(await page.evaluate(() => document.activeElement.id === 'typing'), 'the keyboard stays open');
    await page.setViewportSize({ width: 412, height: 520 });
    await sleep(150);
    await page.screenshot({ path: join(shots, 'keyboard-portrait.png'), scale: 'device' });
    await this.cdp.send('Input.insertText', { text: 'c' });
    await this.cdp.send('Input.insertText', { text: 'v' });
    assert.deepEqual(keysOf(await app.forget()), [[224, 1], [6, 1], [6, 0], [224, 0], [25, 1], [25, 0]]);
    await page.click('#keys button:text-is("Alt")');
    await page.click('#keys button:text-is("Alt")');
    await page.click('#keys button:text-is("Tab")');
    await page.click('#keys button:text-is("Alt")');
    assert.deepEqual(keysOf(await app.forget()), [[226, 1], [43, 1], [43, 0], [226, 0]]);
    await page.click('#keys button:text-is("Ctrl Alt Del")');
    assert.deepEqual(keysOf(await app.forget()), [[224, 1], [226, 1], [76, 1], [76, 0], [226, 0], [224, 0]]);
    await page.click('#keys button:text-is("F1–12")');
    await page.click('#keys button:text-is("F12")');
    assert.deepEqual(keysOf(await app.forget()), [[69, 1], [69, 0]]);
    await page.screenshot({ path: join(shots, 'keyboard-f-keys.png'), scale: 'device' });
    await page.click('#keys button:text-is("Back")');
    await page.setViewportSize({ width: 412, height: 839 });
  },

  async 'trackpad'() {
    const page = this.phone;
    await sleep(300);
    await page.evaluate(() => document.activeElement.blur());
    await page.click('#b-mode');
    // Anywhere, also beside the picture.
    await this.touch('touchStart', [100, 100]);
    for (let i = 1; i <= 5; i++) { await this.touch('touchMove', [100 + i * 10, 100]); await sleep(15); }
    await this.touch('touchEnd');
    const list = await app.forget();
    assert.ok(list.length && list.every((l) => /^move\t\d+\t0\t0\t0$/.test(l)), list.join('\n'));
    await sleep(400);
    await page.touchscreen.tap(100, 100);
    assert.deepEqual(await app.forget(), ['move\t0\t0\t0\t0', 'move\t0\t0\t1\t0', 'move\t0\t0\t0\t0']);
    await page.click('#b-mode');
  },

  async 'on its side'() {
    const page = this.phone;
    await page.setViewportSize({ width: 839, height: 412 });
    await sleep(2800);
    await page.screenshot({ path: join(shots, 'landscape.png'), scale: 'device' });
    await page.click('#b-more');
    await page.screenshot({ path: join(shots, 'more-landscape.png'), scale: 'device' });
    await page.click('#more [data-do=close]');
    await page.click('#b-type');
    await page.setViewportSize({ width: 839, height: 230 });
    await sleep(150);
    await page.screenshot({ path: join(shots, 'keyboard-landscape.png'), scale: 'device' });
    await page.setViewportSize({ width: 412, height: 839 });
    await page.click('#b-more');
    await page.screenshot({ path: join(shots, 'more.png'), scale: 'device' });
    await page.click('#more [data-do=help]');
    await page.screenshot({ path: join(shots, 'help.png'), scale: 'device' });
    await page.click('#help .main');
    const small = await page.evaluate(() => [...document.querySelectorAll('button')].filter((b) => b.offsetParent).map((b) => [b.textContent, b.getBoundingClientRect()]).filter(([, r]) => r.width < 44 || r.height < 44).map(([t]) => t));
    assert.deepEqual(small, []);
  },

  async 'a laptop takes over'() {
    const page = this.laptop = await open({ viewport: { width: 1366, height: 768 } });
    await login(page);
    await page.waitForFunction(() => document.querySelector('canvas').width === 1280);
    await page.waitForFunction(() => /else is in control/.test(document.querySelector('#who').textContent));
    await sleep(900);
    await same(page, CORNERS, 6);
    await page.screenshot({ path: join(shots, 'laptop-other-in-control.png') });
    await app.forget();
    await control(page);
    await this.phone.waitForFunction(() => /else is in control/.test(document.querySelector('#who').textContent));
    await this.phone.screenshot({ path: join(shots, 'other-in-control.png'), scale: 'device' });

    const [x, y] = await place(page, 0.5, 0.5);
    await page.mouse.move(x, y);
    await page.mouse.down({ button: 'right' });
    await page.mouse.up({ button: 'right' });
    await page.mouse.wheel(0, 300);
    const list = await app.forget();
    assert.ok(list.some((l) => /^point\t163\d\d\t163\d\d\t2\t0$/.test(l)), list.join('\n'));
    assert.ok(list.some((l) => /\t0\t-3$/.test(l)), list.join('\n'));
    await page.keyboard.down('Control');
    await page.keyboard.press('KeyL');
    await page.keyboard.up('Control');
    await page.keyboard.press('Tab');
    assert.deepEqual(await app.forget(), ['key\t224\t1', 'key\t15\t1', 'key\t15\t0', 'key\t224\t0', 'key\t43\t1', 'key\t43\t0']);
    await page.keyboard.down('KeyW');
    await page.evaluate(() => window.dispatchEvent(new Event('blur')));
    assert.deepEqual(await app.forget(), ['key\t26\t1', 'release']);
    await page.keyboard.up('KeyW');
    await page.screenshot({ path: join(shots, 'laptop.png') });
  },

  async 'what the app says'() {
    const { laptop, phone } = this;
    const see = (page, text) => page.waitForFunction((t) => document.querySelector('#app').innerText.includes(t), text);
    app.tell('keys\tasleep\tThe computer is asleep. Press a key to wake it.');
    await see(laptop, 'Press a key to wake it.');
    app.tell('status\twaiting\tNo picture\tIs the computer on?\tCheck the HDMI cable.\t');
    await see(phone, 'Check the HDMI cable.');
    await phone.screenshot({ path: join(shots, 'waiting.png'), scale: 'device' });
    app.tell('keys\tready\tok');
    app.tell('frame');
    await phone.waitForSelector('#notice', { state: 'hidden' });
    app.tell('control\tdevice');
    await see(phone, 'The ZeroKVM itself is in control.');
    await app.forget();
    await laptop.keyboard.press('KeyA');
    app.tell('refuse');
    await laptop.click('#take');
    assert.deepEqual(await app.forget(), ['take']);
    app.tell('accept');
    app.tell('control\tnone');
    await see(laptop, 'only watching');
  },

  async 'keys go up when the controller vanishes'() {
    const page = this.laptop;
    await control(page);
    await page.keyboard.down('KeyA');
    await app.heard(/key\t4\t1/);
    // It stops answering: the browser hangs.
    const cdp = await page.context().newCDPSession(page);
    const t = Date.now();
    cdp.send('Runtime.evaluate', { expression: 'const t = Date.now(); while (Date.now() - t < 4500);' }).catch(() => {});
    await app.heard(/release/);
    await app.heard(/leave/, 100);
    assert.ok(Date.now() - t < 4200, `${Date.now() - t} ms`);
    await sleep(2000);
    await page.waitForSelector('#stage.mine'); // it wants control back, and nobody else has it
    await app.forget();
    await page.keyboard.up('KeyA');
    await page.keyboard.down('KeyB');
    await app.heard(/key\t5\t1/);
    await page.close();
    await app.heard(/release/, 2000);
    await app.heard(/viewers\t1/, 2000);
  },

  async 'a lost connection comes back'() {
    // The network goes silent, then away, then comes back: a relay between the page and the program.
    const relay = await startRelay(app.port);
    const context = await browser.newContext({ ignoreHTTPSErrors: true, ...devices['Pixel 7'] });
    const page = await context.newPage();
    await page.goto(`https://127.0.0.1:${relay.port}/`);
    await login(page);
    await page.waitForFunction(() => document.querySelector('canvas').width === 1280);
    await control(page);
    await this.cdpDown(page);
    await app.heard(/key\t224\t1/);
    relay.silent = true;
    await app.heard(/release/, 4000);
    const see = (text) => page.waitForFunction((t) => document.querySelector('#notice').innerText.includes(t), text, { timeout: 9000 });
    await see('Connection lost');
    await page.screenshot({ path: join(shots, 'lost.png'), scale: 'device' });
    relay.cut();
    relay.silent = false;
    await page.waitForSelector('#notice', { state: 'hidden', timeout: 15000 });
    await page.waitForSelector('#stage.mine');
    await same(page, CORNERS, 30);
    await context.close();
    relay.stop();
    await app.heard(/viewers\t1/);
  },

  async 'a new password'() {
    const page = this.phone;
    app.tell('password');
    const next = (await app.heard(/password/)).split('\t')[1];
    assert.notEqual(next, password);
    await page.waitForSelector('#password'); // logged out, everywhere
    await app.heard(/viewers\t0/);
    await page.fill('#password', password);
    await page.click('#go');
    await page.waitForFunction(() => /not the password/.test(document.querySelector('#problem').textContent));
    await page.fill('#password', next);
    await page.click('#go');
    await app.heard(/viewers\t1/);
    await page.waitForFunction(() => document.querySelector('canvas')?.width === 1280);
    await page.click('#b-more');
    await page.click('#more [data-do=logout]');
    await page.waitForSelector('#password');
    await app.heard(/viewers\t0/);
    this.password = next;
  },

  async 'nothing without a login'() {
    const ask = (path, more = '') => raw(app.port, `GET ${path} HTTP/1.1\r\nHost: zk:1\r\n${more}Connection: close\r\n\r\n`, { ms: 700 });
    const status = async (...a) => Number((await ask(...a)).split(' ')[1]);
    for (const path of ['/kvm.js', '/keys.js', '/session', '/ws', '/nothing']) assert.equal(await status(path), 401, path);
    assert.match(await ask('/'), /200 OK[^]*Log in/);
    assert.match(await ask('/'), /content-security-policy: default-src 'none'/);
    const up = 'Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n';
    const ws = (more) => raw(app.port, `GET /ws HTTP/1.1\r\nHost: zk:1\r\nConnection: Upgrade\r\n${up}${more}\r\n`, { ms: 700 });
    assert.match(await ws('Origin: https://zk:1\r\n'), /^HTTP\/1.1 401/);
    const post = (origin) => raw(app.port, `POST /login HTTP/1.1\r\nHost: zk:1\r\n${origin}Content-Length: 14\r\nConnection: close\r\n\r\n${this.password}`, { ms: 1500 });
    assert.match(await post(''), /^HTTP\/1.1 403/);
    assert.match(await post('Origin: https://evil:1\r\n'), /^HTTP\/1.1 403/);
    const ok = await post('Origin: https://zk:1\r\n');
    assert.match(ok, /^HTTP\/1.1 204/);
    const cookie = 'Cookie: ' + ok.match(/set-cookie: ([^;]+)/)[1] + '\r\n';
    assert.match(await ws(cookie), /^HTTP\/1.1 403/);
    assert.match(await ws(cookie + 'Origin: https://evil:1\r\n'), /^HTTP\/1.1 403/);
    assert.match(await ws(cookie + 'Origin: https://zk:1\r\n'), /^HTTP\/1.1 101[^]*s3pPLMBiTxaQ9kYGzzhZRbK\+xOo=/);
    assert.match(await raw(app.port, 'GET / HTTP/1.1\r\nHost: x\r\n\r\n', { plain: true }), /^HTTP\/1.1 307[^]*Location: https:\/\/127.0.0.1:\d+\/\r\n/);
  },

  async 'guessing gets slow'() {
    const page = await open(devices['Pixel 7']);
    for (let i = 0; i < 5; i++) {
      await page.fill('#password', 'wrong' + i);
      await page.click('#go');
      await page.waitForFunction(() => /not the password|Too many/.test(document.querySelector('#problem').textContent) || false);
      if (/Too many/.test(await page.textContent('#problem'))) break;
      await page.waitForSelector('#go:enabled');
    }
    assert.match(await page.textContent('#problem'), /Too many tries\. Wait \d+ second/);
    await page.context().close();
  },
};

let failed = 0;
const all = {
  async cdpDown(page) {
    await page.click('#b-keys');
    for (let i = 0; i < 2; i++) await page.click('#keys button:text-is("Ctrl")');
  },
};
for (const [name, step] of Object.entries(steps)) {
  const t = Date.now();
  try {
    await step.call(all);
    assert.deepEqual(errors.splice(0), []);
    console.log(`ok    ${name} (${Date.now() - t} ms)`);
  } catch (e) {
    failed++;
    console.log(`FAIL  ${name}: ${e.stack}`);
    if (only !== 'all') break;
  }
}
await browser.close();
assert.equal(await app.stop(), 'exit 0');
process.exit(failed ? 1 : 0);
