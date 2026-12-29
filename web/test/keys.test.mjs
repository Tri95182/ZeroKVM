// node --test web/test/keys.test.mjs
import test from 'node:test';
import assert from 'node:assert/strict';
import { CODES, strokes, difference } from '../page/keys.js';

test('every printable character has a key', () => {
  for (let c = 32; c < 127; c++) assert.equal(strokes(String.fromCharCode(c))?.length, 1);
  assert.deepEqual(strokes('a'), [[4, false]]);
  assert.deepEqual(strokes('Z'), [[29, true]]);
  assert.deepEqual(strokes('0'), [[39, false]]);
  assert.deepEqual(strokes(')'), [[39, true]]);
  assert.deepEqual(strokes('@'), [[31, true]]);
  assert.deepEqual(strokes('"'), [[52, true]]);
  assert.deepEqual(strokes('\n'), [[40, false]]);
});

test('what phones make of quotes and dashes', () => {
  assert.deepEqual(strokes('\u2019'), strokes("'"));
  assert.deepEqual(strokes('\u201c'), strokes('"'));
  assert.equal(strokes('\u2026').length, 3);
  assert.equal(strokes('é'), null);
  assert.equal(strokes('😀'), null);
});

test('codes', () => {
  const want = { KeyA: 4, KeyZ: 29, Digit1: 30, Digit0: 39, F1: 58, F12: 69, ArrowRight: 79, ArrowUp: 82, Numpad1: 89, Numpad0: 98, ControlLeft: 224, MetaRight: 231 };
  for (const [code, usage] of Object.entries(want)) assert.equal(CODES.get(code), usage, code);
  for (const usage of CODES.values()) assert.ok((usage >= 4 && usage < 165) || (usage >= 224 && usage <= 231));
});

test('differences', () => {
  const d = (a, b) => { const r = difference(a, b); return [r.erase, r.type.join('')]; };
  assert.deepEqual(d('  ', '  h'), [0, 'h']);
  assert.deepEqual(d('  h', '  '), [1, '']);
  assert.deepEqual(d('  teh', '  the '), [2, 'he ']);
  assert.deepEqual(d('  a ', '  a. '), [1, '. ']);
  // What couldn't be typed needn't be erased; what became three keys needs three.
  assert.deepEqual(d('  é', '  '), [0, '']);
  assert.deepEqual(d('  \u2026', '  '), [3, '']);
  assert.deepEqual(d('  é', '  e'), [0, 'e']);
});
