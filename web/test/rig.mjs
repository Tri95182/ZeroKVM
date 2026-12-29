// Starts the stand-in app and helps talk to it and to the page.
import { spawn } from 'node:child_process';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import tls from 'node:tls';

const here = dirname(fileURLToPath(import.meta.url));
export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

export async function startApp({ port = 18443, args = [], home = mkdtempSync(join(tmpdir(), 'zkweb-')), keep = false } = {}) {
  const web = process.env.ZEROKVM_WEB ? ['--web', ...process.env.ZEROKVM_WEB.split(' ')] : [];
  const p = spawn(join(here, '../tools/fake-app'), ['--port', port, '--home', home, ...args, ...web], { stdio: ['pipe', 'pipe', 'inherit'] });
  const app = { port, home, said: [], url: `https://127.0.0.1:${port}/` };
  let rest = '';
  p.stdout.on('data', (d) => {
    const lines = (rest + d).split('\n');
    rest = lines.pop();
    app.said.push(...lines);
  });
  app.tell = (text) => p.stdin.write(text + '\n');
  /** Wait until the program has said something that matches, after the last thing found. */
  app.heard = async (pattern, ms = 5000) => {
    const until = Date.now() + ms;
    for (;;) {
      const i = app.said.findIndex((l) => pattern.test(l));
      if (i >= 0) return app.said.splice(0, i + 1).at(-1).replace(/^<- /, '');
      if (Date.now() > until) throw new Error(`didn't hear ${pattern}; heard:\n${app.said.slice(-15).join('\n')}`);
      await sleep(10);
    }
  };
  app.forget = async () => { await sleep(150); return app.said.splice(0).map((l) => l.replace(/^<- /, '')); };
  app.stop = async () => {
    app.tell('quit');
    const end = await app.heard(/^exit|^ended/);
    if (!keep) rmSync(home, { recursive: true });
    return end;
  };
  app.password = async () => (await app.heard(/^<- password/)).split('\t')[1];
  app.ready = () => app.heard(/^<- ready/);
  app.pid = Number((await app.heard(/^pid/)).split('\t')[1]);
  return app;
}

/** Send bytes over TLS (or not) and get what comes back within a while. */
export function raw(port, text, { plain = false, ms = 1500, hold = false } = {}) {
  return new Promise(async (done) => {
    const net = await import('node:net');
    const s = plain ? net.connect(port, '127.0.0.1') : tls.connect({ port, host: '127.0.0.1', rejectUnauthorized: false });
    let got = '';
    const end = () => { s.destroy(); done(got); };
    s.on(plain ? 'connect' : 'secureConnect', () => s.write(text));
    s.on('data', (d) => { got += d.toString('latin1'); });
    s.on('error', end);
    s.on('close', end);
    if (!hold) setTimeout(end, ms);
  });
}

/** Passes connections on, until told to be silent. */
export async function startRelay(to) {
  const { createServer, connect } = await import('node:net');
  const open = new Set();
  const relay = { silent: false, cut() { for (const s of open) s.destroy(); } };
  const server = createServer((a) => {
    if (relay.silent) return a.destroy();
    const b = connect(to, '127.0.0.1');
    for (const [from, other] of [[a, b], [b, a]]) {
      open.add(from);
      from.on('data', (d) => { if (!relay.silent) other.write(d); });
      from.on('error', () => {});
      from.on('close', () => { open.delete(from); if (!relay.silent) other.destroy(); });
    }
  });
  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  relay.port = server.address().port;
  relay.stop = () => { relay.cut(); server.close(); };
  return relay;
}
