// A phone for test/run.py: the real page in Chromium. Takes one command a line, answers with one.
//   node test/phone.mjs URL
import { createRequire } from 'node:module';
import { createInterface } from 'node:readline';
const { chromium, devices } = createRequire(import.meta.url)('playwright');

const browser = await chromium.launch();
const page = await (await browser.newContext({ ignoreHTTPSErrors: true, ...devices['Pixel 7'] })).newPage();
page.setDefaultTimeout(15000);
const canvas = () => page.evaluate(() => {
  const r = document.querySelector('canvas').getBoundingClientRect();
  return [r.left, r.top, r.width, r.height];
});

const commands = {
  async open(url) { await page.goto(url); return page.title(); },
  async login(password) {
    await page.fill('#password', password);
    await page.click('#go');
    await page.waitForSelector('#screen');
  },
  // Wait for a picture of this width, and then for the sharp version of it.
  async picture(width) {
    await page.waitForFunction((w) => document.querySelector('canvas').width === w &&
      document.querySelector('#notice').hidden, Number(width));
    await page.waitForTimeout(1200);
  },
  pixel: (x, y) => page.evaluate(([x, y]) => [...document.querySelector('canvas').getContext('2d')
    .getImageData(x, y, 1, 1).data].slice(0, 3).join(' '), [Number(x), Number(y)]),
  async take() {
    await page.click('#take');
    await page.waitForSelector('#stage.mine');
    if (await page.locator('#help').isVisible()) await page.click('#help .main');
  },
  watching: () => page.waitForSelector('#take', { state: 'visible' }).then(() => page.textContent('#who')),
  notice: () => page.waitForFunction(() => !document.querySelector('#notice').hidden)
    .then(() => page.textContent('#title')),
  key: (k) => page.keyboard.press(k),
  async tap(fx, fy) {
    const [x, y, w, h] = await canvas();
    await page.touchscreen.tap(x + w * fx, y + h * fy);
  },
  shot: (path) => page.screenshot({ path }),
};

for await (const line of createInterface({ input: process.stdin })) {
  const [name, ...args] = line.split(' ');
  if (name === 'quit') break;
  try {
    const r = await commands[name](...args);
    console.log(`ok ${typeof r === 'string' ? r : ''}`.trim());
  } catch (e) {
    console.log(`error ${String(e).split('\n').join(' | ')}`);
  }
}
await browser.close();
