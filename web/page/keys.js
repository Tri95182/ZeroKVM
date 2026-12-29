// Keys and characters as USB keyboards number them, for a computer set to a US keyboard.

export const CTRL = 224, SHIFT = 225, ALT = 226, WIN = 227;
export const ENTER = 40, ESC = 41, BACKSPACE = 42, TAB = 43, SPACE = 44, DEL = 76;

const letters = 'ABCDEFGHIJKLMNOPQRSTUVWXYZ';

/** A laptop's key (`event.code`) to its number. */
export const CODES = new Map([
  ...[...letters].map((c, i) => ['Key' + c, 4 + i]),
  ...[...'1234567890'].map((c, i) => ['Digit' + c, 30 + i]),
  ...Array.from({ length: 12 }, (_, i) => ['F' + (i + 1), 58 + i]),
  ...Array.from({ length: 12 }, (_, i) => ['F' + (i + 13), 104 + i]),
  ...[...'1234567890'].map((c, i) => ['Numpad' + c, 89 + i]),
  ['Enter', ENTER], ['Escape', ESC], ['Backspace', BACKSPACE], ['Tab', TAB], ['Space', SPACE],
  ['Minus', 45], ['Equal', 46], ['BracketLeft', 47], ['BracketRight', 48], ['Backslash', 49],
  ['Semicolon', 51], ['Quote', 52], ['Backquote', 53], ['Comma', 54], ['Period', 55], ['Slash', 56],
  ['CapsLock', 57], ['PrintScreen', 70], ['ScrollLock', 71], ['Pause', 72],
  ['Insert', 73], ['Home', 74], ['PageUp', 75], ['Delete', DEL], ['End', 77], ['PageDown', 78],
  ['ArrowRight', 79], ['ArrowLeft', 80], ['ArrowDown', 81], ['ArrowUp', 82],
  ['NumLock', 83], ['NumpadDivide', 84], ['NumpadMultiply', 85], ['NumpadSubtract', 86],
  ['NumpadAdd', 87], ['NumpadEnter', 88], ['NumpadDecimal', 99], ['IntlBackslash', 100],
  ['ContextMenu', 101], ['NumpadEqual', 103], ['IntlRo', 135], ['KanaMode', 136], ['IntlYen', 137],
  ['Convert', 138], ['NonConvert', 139], ['Lang1', 144], ['Lang2', 145],
  ['ControlLeft', CTRL], ['ShiftLeft', SHIFT], ['AltLeft', ALT], ['MetaLeft', WIN], ['OSLeft', WIN],
  ['ControlRight', 228], ['ShiftRight', 229], ['AltRight', 230], ['MetaRight', 231], ['OSRight', 231],
]);

/** A character to [number, needs Shift]. */
const CHARS = new Map([
  ...[...letters].flatMap((c, i) => [[c.toLowerCase(), [4 + i, false]], [c, [4 + i, true]]]),
  ...[...'1234567890'].map((c, i) => [c, [30 + i, false]]),
  ...[...'!@#$%^&*()'].map((c, i) => [c, [30 + i, true]]),
  ['\n', [ENTER, false]], ['\t', [TAB, false]], [' ', [SPACE, false]],
]);
for (const [usage, plain, shifted] of [
  [45, '-', '_'], [46, '=', '+'], [47, '[', '{'], [48, ']', '}'], [49, '\\', '|'], [51, ';', ':'],
  [52, "'", '"'], [53, '`', '~'], [54, ',', '<'], [55, '.', '>'], [56, '/', '?'],
]) {
  CHARS.set(plain, [usage, false]);
  CHARS.set(shifted, [usage, true]);
}

/** What phones put in by themselves, as a US keyboard has it. */
const SAME = new Map(Object.entries({
  '\u2018': "'", '\u2019': "'", '\u201a': "'", '\u00b4': "'", '\u201c': '"', '\u201d': '"', '\u201e': '"',
  '\u2013': '-', '\u2014': '-', '\u2011': '-', '\u2212': '-', '\u2026': '...', '\u00a0': ' ', '\u202f': ' ',
  '\r': '',
}));

/** The key presses for one character: a list of [number, Shift]. Null if that keyboard has none. */
export function strokes(char) {
  const all = [...(SAME.get(char) ?? char)].map((c) => CHARS.get(c));
  return all.includes(undefined) ? null : all;
}

/**
 * What to press so that the computer's text changes as the phone's did: first how many Backspaces,
 * then which characters. Phones change words after the fact, so this compares all of the text.
 */
export function difference(before, after) {
  const a = [...before], b = [...after];
  let same = 0;
  while (same < a.length && same < b.length && a[same] === b[same]) same++;
  const erase = a.slice(same).reduce((n, c) => n + (strokes(c)?.length ?? 0), 0);
  return { erase, type: b.slice(same) };
}
