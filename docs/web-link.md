# Between the app and `zerokvm-web`

`zerokvm-web` is the program a phone or laptop talks to. The app starts it when the user turns phone
viewing on, as the same user, never as root. It gets one end of a Unix `SOCK_SEQPACKET` socket pair as
file descriptor 3, and ends when that closes. The app ends phone viewing by closing its end.

Each message is one packet of UTF-8 text: a word, then its fields, with tabs between. At most 4096 bytes.
A side ignores words it doesn't know, and extra fields. Numbers are decimal. `version` 1.

## App to web

| Message | Meaning |
|---|---|
| `hello` version | First message |
| `buffers` count size | Comes with one file descriptor (`SCM_RIGHTS`): a memfd of count × size bytes, sealed against resizing (`F_SEAL_SHRINK` at least). Buffer *i* starts at *i* × size. Replaces the ones before; frames still out in those get no `done` |
| `frame` buffer serial width height stride format bt709 full-range x y w h | A picture is in that buffer. Format is `uyvy` or `rgb565` (little-endian). x y w h is what changed since the last `frame`. The app doesn't touch the buffer until `done` |
| `status` state title line1 line2 line3 | There is no picture now, and why, in words for the user. state is `waiting` or `error`. The next `frame` ends it |
| `keys` state words | Whether keys reach the computer: `ready`, `asleep` or `off`, and words for the user |
| `control` who | `web`, `device` or `none`: who controls the computer now |
| `password` | Make a new password. Everyone is logged out |

## Web to app

| Message | Meaning |
|---|---|
| `ready` address fingerprint | The page is up: its address to show, and the start of the certificate's SHA-256. The address is empty while there is no network. Sent again when it changes |
| `password` text | The password to show on the screen. Sent only when a new one was made; the program keeps only a hash |
| `failed` words | It can't run. It ends after this |
| `viewers` count | People who are logged in and watching. The app sends frames only while this is above 0. When it leaves 0 the app sends one at once (or `status`), even if nothing changed: the program keeps no picture while nobody watches |
| `done` buffer serial | The buffer is free again |
| `take` | A viewer asks for control. The app answers with `control` |
| `leave` | It lets go of control |
| `key` usage down | A key, by its USB HID usage number; 224 to 231 are the modifiers. down is 1 or 0 |
| `point` x y buttons wheel | The pointer's place, 0 to 32767 each way; buttons 1 left, 2 right, 4 middle; wheel -127 to 127 |
| `move` dx dy buttons wheel | A normal mouse's movement, -127 to 127 each |
| `release` | Let go of every key and button |

The app takes `key`, `point`, `move` and `release` only while control is `web`. When control ends, for any reason,
the app itself lets go of every key.

## Rules for the web program

- Encrypted only (TLS). It makes its own certificate the first time.
- Nothing but the login page and its files without a login. The same for the WebSocket: it checks the session and the
  `Origin` header.
- It keeps its files in `$HOME/.config/zerokvm/web/`, mode 0700.
- It shares nothing with the root helper and has no way to reach it except the messages above.
