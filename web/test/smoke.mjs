// A short check without a browser, slow machines and emulators included:
//   ZEROKVM_WEB="qemu-aarch64-static web/dist/zerokvm-web" node web/test/smoke.mjs
// Logs in, takes a picture in each format, takes control, sends a key, ends.
import assert from 'node:assert/strict';
import { statSync, readFileSync } from 'node:fs';
import { join } from 'node:path';
import https from 'node:https';
import { startApp, sleep } from './rig.mjs';

let app = await startApp({ port: 18444, args: ['--still'], keep: true });
const password = await app.password();
const [, address, fingerprint] = (await app.ready()).split('\t');
assert.match(address, /^(https:\/\/[\d.]+:18444)?$/);
assert.match(fingerprint, /^([0-9A-F]{2}:){7}[0-9A-F]{2}$/);
const dir = join(app.home, '.config/zerokvm/web');
assert.equal(statSync(dir).mode & 0o777, 0o700);
for (const f of ['password', 'certificate']) assert.equal(statSync(join(dir, f)).mode & 0o777, 0o600);
assert.ok(!readFileSync(join(dir, 'password'), 'utf8').includes(password));

const origin = `https://127.0.0.1:${app.port}`;
const post = (path, body, headers = {}) => new Promise((done, fail) => {
  const r = https.request(origin + path, { method: 'POST', rejectUnauthorized: false, headers: { origin, ...headers } }, (a) => { a.resume(); done(a); });
  r.on('error', fail);
  r.end(body);
});
assert.equal((await post('/login', 'wrong')).statusCode, 403);
let t = Date.now();
const login = await post('/login', password);
assert.equal(login.statusCode, 204);
console.log(`login took ${Date.now() - t} ms`);
const cookie = login.headers['set-cookie'][0].split(';')[0];

const messages = [];
const socket = await new Promise((done, fail) => {
  const r = https.request(origin + '/ws', { rejectUnauthorized: false, headers: { origin, cookie, connection: 'Upgrade', upgrade: 'websocket', 'sec-websocket-version': 13, 'sec-websocket-key': 'dGhlIHNhbXBsZSBub25jZQ==' } });
  r.on('upgrade', (_, s, head) => { s.unshift(head); done(s); });
  r.on('response', (a) => fail(new Error(`status ${a.statusCode}`)));
  r.end();
});
let buf = Buffer.alloc(0);
socket.on('error', () => {});
socket.on('data', (d) => {
  buf = Buffer.concat([buf, d]);
  for (;;) {
    if (buf.length < 2) return;
    let size = buf[1] & 127, at = 2;
    if (size === 126) { if (buf.length < 4) return; size = buf.readUInt16BE(2); at = 4; }
    else if (size === 127) { if (buf.length < 10) return; size = Number(buf.readBigUInt64BE(2)); at = 10; }
    if (buf.length < at + size) return;
    messages.push({ binary: (buf[0] & 15) === 2, data: buf.subarray(at, at + size) });
    buf = buf.subarray(at + size);
  }
});
const say = (text) => socket.write(Buffer.concat([Buffer.from([0x81, 0x80 | text.length, 0, 0, 0, 0]), Buffer.from(text)]));
const alive = setInterval(() => say('alive'), 1000);
const picture = async (what) => {
  const until = Date.now() + 15000;
  while (Date.now() < until) {
    const i = messages.findIndex((m) => m.binary);
    if (i >= 0) {
      const [m] = messages.splice(0, i + 1).slice(-1);
      const n = m.data[1], serial = m.data.readUInt32LE(4);
      assert.deepEqual([m.data.readUInt16LE(8), m.data.readUInt16LE(10)], [1280, 720]);
      assert.deepEqual([...m.data.subarray(12 + 12 * n, 14 + 12 * n)], [0xff, 0xd8]);
      say(`drawn\t${serial}`);
      return console.log(`${what}: ${m.data.length} bytes in ${n} pieces`);
    }
    await sleep(5);
  }
  throw new Error('no picture');
};
await picture('first picture');
await picture('its sharp version');
app.tell('format rgb565');
await picture('rgb565');
await picture('its sharp version');
say('take');
await app.heard(/take/);
await sleep(300);
say('key\t4\t1');
await app.heard(/key\t4\t1/);
if (process.env.MEMORY) {
  const kb = (field) => readFileSync(`/proc/${app.pid}/status`, 'utf8').match(new RegExp(field + ':\\s+(\\d+)'))[1];
  console.log(`one viewer: ${kb('VmRSS')} kB, most ever ${kb('VmHWM')} kB`);
}
clearInterval(alive);
socket.destroy();
await app.heard(/release/);
await app.heard(/leave/);
await app.heard(/viewers\t0/);
assert.equal(await app.stop(), 'exit 0');

// Again with the same files: the same certificate, and no new password.
app = await startApp({ port: 18444, home: app.home });
assert.equal((await app.ready()).split('\t')[2], fingerprint);
assert.ok(!(await app.forget()).some((l) => l.startsWith('password')));
assert.equal(await app.stop(), 'exit 0');
console.log('ok');
