# ZeroKVM

A pocket KVM for the M5Stack CardputerZero: see a computer's screen, and type and point on it. The
picture comes in one of two ways, picked in the menu:

- **HDMI**, through a [Geekworm C790](https://wiki.geekworm.com/C790) on the camera port. Works with anything
  that has HDMI, in its BIOS too.
- **USB cable**, with no extra hardware. The CardputerZero acts as a USB monitor (DisplayLink), keyboard and mouse
  over one cable. The computer needs a DisplayLink driver, so this shows its desktop, not its BIOS.

You use it on the CardputerZero itself, or **from a phone or laptop** on the same Wi-Fi, in a browser, with a password.

It runs on [Gh0st OS](https://github.com/therezor/CardPuterZeroOS) and on M5Stack's own system.

![Typing, mouse, menu, phone page, watched by a phone, USB monitor](docs/screens.png)

> **It has not run on a real CardputerZero or C790 yet.** Everything below was checked in emulators:
> see [what is tested](#what-is-tested).

## Connect it by USB cable only

1. USB cable: from the computer to the CardputerZero's **right** USB-C port.
2. Side switch on the left: **Slave**. The USB-A port and Ethernet stop meanwhile. Wi-Fi keeps working.
3. In the app press 8 for the menu, and set "Picture from" to "USB cable".

Linux has the driver built in (`udl`). Windows gets it through Windows Update or from
[Synaptics](https://www.synaptics.com/products/displaylink-graphics/downloads), and a Mac needs their DisplayLink
Manager. Only Linux's driver has been tried.

## Connect it by HDMI

1. **Check the camera connector first.** You need the 22-pin connector marked CAMERA or JP5. Whether the
   Lite has one fitted isn't confirmed. A ribbon cable put in the wrong way round could damage both
   boards, so compare pin 1 on both ends before you connect power.
2. Power off. Take the camera out if there is one, and connect the C790 with its 22-pin ribbon cable.
3. HDMI cable: from the computer to the C790.
4. USB cable: from the computer to the CardputerZero's **right** USB-C port.
5. Side switch on the left: **Slave**. That gives the right port to the computer. The USB-A port and
   Ethernet stop meanwhile. Wi-Fi keeps working.

To only watch, skip steps 4 and 5.

## Install it

Copy the package to the CardputerZero, then in its Terminal:

    sudo apt install ./zerokvm_0.2.0_arm64.deb
    sudo zerokvm-setup on                # only for HDMI
    sudo reboot

`zerokvm-setup on` changes `/boot/firmware/config.txt` so the camera port expects the C790. The camera
doesn't work while it is on. `sudo zerokvm-setup off` and a restart put the file back as it was.

Open ZeroKVM from the launcher. On Gh0st OS it asks for your password the first time you type or point,
because only root may make a USB keyboard.

## Use it from a phone

1. Press N, then 6 to turn phone viewing on. The screen shows an address and a password.
2. Open the address on a phone or laptop on the same Wi-Fi.
3. The browser warns that it doesn't know the certificate, since the device makes its own. Compare the start of the
   certificate's SHA-256 fingerprint with the one on the screen, then go on.
4. Log in, and press "Take control" to type and point. Watching alone changes nothing.

The device's screen always shows when somebody watches or controls. Its own keys take control back at any time (4 or 6).
The password is shown once: the device keeps only a hash of it. Press 5 on that page for a new one, which also logs
everyone out. Phone viewing stays on after a restart of the app until you turn it off.

Use it on a network you trust. Don't forward its port to the internet.

## Keys

| Keys | What they do |
|---|---|
| Fn+Space | next of: view, type, mouse |
| 4, 6 | type, mouse |
| 5, 7 | zoom out, zoom in |
| 8 | menu: where the picture comes from, display mode, kind of mouse, Ctrl+Alt+Del and more |
| N | phone viewing |
| F Z X C or arrows | look around, or move the mouse |
| Enter, Backspace, P | mouse: left, right and middle button. Hold Enter and move to drag |
| R, V | mouse: scroll |
| W, Space | view: whole picture, freeze |
| S, Enter | view: save the picture to Pictures, hide or show the bars |
| Fn+Alt, then a key | type: the Windows or Cmd key |
| H, Esc | the list of keys, back or quit |

While you type, every key goes to the computer, Esc too. Fn+Space gets you out.

**If the mouse doesn't move,** set "Mouse" to "normal" in the menu. The computer then gets steps instead of places, which
some systems and BIOSes insist on.

**If text is too small,** zoom in, or choose 800x600 or 640x480 in the menu. The computer then draws
everything bigger.

## If it doesn't work

`zerokvm-setup status` shows how far the hardware got.

| The screen says | Try |
|---|---|
| No HDMI adapter, port isn't set up | `sudo zerokvm-setup on`, then restart |
| No HDMI adapter, it doesn't answer | power off, check both ends of the ribbon cable |
| Waiting for a picture | wake the computer, or choose this display on it |
| Can't show this mode | set the computer to 1280x720 at 60 Hz |
| Waiting for the computer (USB) | give the computer its DisplayLink driver |
| Set side switch to Slave | the switch on the left side |
| Signal, but no picture | a mode over 1080p at 50 Hz, or the ribbon cable |

For a report, run `/usr/share/APPLaunch/bin/zerokvm --stats` from the Terminal and keep what it prints.

## What is tested

In emulators, with `test/run.py`:

- on the Raspberry Pi's own kernel (6.18), with a simulated HDMI input: picture and colours, zoom,
  display modes, lost and bad signals, saving a picture, and Gh0st OS's pause and resume messages
- on a PC kernel, with a USB device port wired to its own host: typing, shortcuts, pointer, drag, wheel,
  Ctrl+Alt+Del, and that no key stays pressed if the app dies
- as a USB monitor for Linux's own DisplayLink driver: picture, another mode, screen off and on, typing, and that nothing
  is left behind if the app dies
- with a phone's browser (Chromium): login, watching both kinds of picture, typing, tapping, handing over control
- as a user who is refused root: the picture keeps working

The web program and the DisplayLink decoder have tests of their own: `cargo test` and `node test/e2e.mjs` in `web/`,
and `make test-dl`.

Also checked: the display data (EDID) with `edid-decode`, and `zerokvm-setup` on copies of both systems'
`config.txt`.

**Only the real device can show:** that the C790 answers and its picture arrives over the ribbon, that the
CardputerZero's USB port works as a keyboard and monitor, Gh0st OS's password prompt, and speed, heat and battery life.
**Not tried at all:** DisplayLink's drivers for Windows and Mac, and Safari on an iPhone.

## Limits

- The camera port has two lanes here, so the most it takes is 1080p at 50 Hz. The app offers up to 1080p at 30.
- No sound. The C790's sound pins are taken by the CardputerZero's own sound chip.
- The USB monitor uses the USB number of DisplayLink, a company's own. Drivers look for exactly that. Fine for your own
  use, but worth settling before the app goes into a store.
- Nothing listens on the network until you turn phone viewing on.

## Build it

    make                                          # on the device
    web/build.sh                                  # the web program, for the device (needs Rust)
    make CROSS=aarch64-linux-gnu- deb             # on a PC: dist/zerokvm_0.2.0_arm64.deb
    make && ./zerokvm --demo                      # a test picture, no adapter needed

`--demo` still needs a 320x170 16-bit framebuffer, named in `LV_LINUX_FBDEV_DEVICE`.
Tests: `test/rig.sh` gets the kernels, then `test/run.py` runs everything in about three minutes.

Why it is built this way: [docs/design.md](docs/design.md).

## Not the same as

[cp0-ZeroKVM](https://github.com/zhuzhe1983/cp0-ZeroKVM) is another KVM for the CardputerZero, listed in
M5Stack's store under the name ZeroKVM. It takes HDMI from a USB capture dongle, not from the C790, and has
a web page and Bluetooth. The two packages have different names and files, so both can be installed.

## Licence

[GPL-3.0-or-later](LICENSE), because the DisplayLink part is ported from
[doominator42's ZeroKVM](https://github.com/doominator42/ZeroKVM), which is GPL-3.0. Version 0.1.0 was MIT, and stays so.
The web program's libraries are listed in [web/NOTICE](web/NOTICE). The letters are
[Terminus Font](https://terminus-font.sourceforge.net/), under the SIL Open Font License in [tools/OFL.txt](tools/OFL.txt).
