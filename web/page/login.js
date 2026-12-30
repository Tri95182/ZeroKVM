'use strict';
const $ = (id) => document.getElementById(id);
const field = $('password'), go = $('go'), problem = $('problem'), show = $('show');

show.addEventListener('click', () => {
  const on = field.type === 'password';
  field.type = on ? 'text' : 'password';
  show.setAttribute('aria-pressed', on);
  show.textContent = on ? 'Hide' : 'Show';
  field.focus();
});

$('form').addEventListener('submit', async (e) => {
  e.preventDefault();
  if (go.disabled) return;
  go.disabled = true;
  go.textContent = 'Checking…';
  problem.textContent = '';
  let wait = 0;
  try {
    const r = await fetch('/login', { method: 'POST', body: field.value, credentials: 'same-origin' });
    if (r.ok) return location.replace('/');
    if (r.status === 429) wait = Number(r.headers.get('retry-after')) || 5;
    else if (r.status === 403) problem.textContent = 'That’s not the password. Look at the ZeroKVM’s screen.';
    else problem.textContent = 'That didn’t work. Try again.';
  } catch {
    problem.textContent = 'Can’t reach the ZeroKVM. Is this device on the same Wi-Fi?';
  }
  for (; wait > 0; wait--) {
    problem.textContent = `Too many tries. Wait ${wait} second${wait === 1 ? '' : 's'}.`;
    await new Promise((done) => setTimeout(done, 1000));
    if (wait === 1) problem.textContent = 'You can try again now.';
  }
  go.disabled = false;
  go.textContent = 'Log in';
  field.select();
});

field.focus();
