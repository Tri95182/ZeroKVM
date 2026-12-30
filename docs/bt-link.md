# Between the app and `zerokvm-bt`

`zerokvm-bt` is the Bluetooth keyboard and mouse. The app starts it when the user turns Bluetooth keys on, as the
same user, never as root. It gets one end of a Unix `SOCK_SEQPACKET` socket pair as file descriptor 3, and ends when
that closes. Messages look as in [web-link.md](web-link.md): one packet, a word, then fields with tabs between.

## App to bt

| Message | Meaning |
|---|---|
| `hello` version | First message. `version` is 1 |
| `report` letter hex | A report for the computer, as the USB helper takes it: `K` keyboard (8 bytes), `M` pointer's place (6), `R` movement (4). Dropped while no computer is connected |
| `pair` 1 or 0 | Let a new computer find and pair with this device, or stop. Lets go of the computer that is connected |
| `answer` 1 or 0 | The user's yes or no to an `ask` |
| `code` number | The code the computer showed, for `ask enter` |
| `forget` | Forget every computer |

## Bt to app

| Message | Meaning |
|---|---|
| `state` word name | `off`: Bluetooth is off and can't be turned on from here. `idle`: no computer is paired. `waiting`: a paired computer may connect; name is the last one's. `pairing`: new computers can find it; name is this device's. `connected`: a computer is there, but hasn't asked for keys yet. `ready`: keys reach it |
| `ask` kind code name | Somebody named so wants to pair. `confirm`: do both show this code? `show`: type this code on the computer. `enter`: type here what the computer shows. `allow`: no code at all; let it? `none`: the question is gone |
| `failed` words | It can't go on. It ends after this |

## Rules for the program

- It takes a new computer only between `pair 1` and `pair 0`, and never without a yes, or a code, from the user.
- It turns Bluetooth on if it is off, and off again when it ends.
- It keeps the paired computers' addresses and names in `$HOME/.config/zerokvm/bluetooth`. The keys to them are BlueZ's.
- Reports go to BlueZ alone, so no other program on the system bus sees what is typed.
