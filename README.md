# ZeroKVM

A pocket KVM for the M5Stack CardputerZero. A computer's HDMI output comes in through a
[Geekworm C790](https://wiki.geekworm.com/C790) on the camera port and shows on the CardputerZero's
screen. The CardputerZero's keys then type and point on that computer over USB.

It is one small program with no dependencies, and runs on [Gh0st OS](https://github.com/therezor/CardPuterZeroOS)
and on M5Stack's own system.

![Typing, mouse, zoomed in, menu, keys and no cable](docs/screens.png)

> **It has not run on a real CardputerZero or C790 yet.** Everything below was checked in emulators:
> see [what is tested](#what-is-tested).

## Connect it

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

    sudo apt install ./zerokvm_0.1.0_arm64.deb
    sudo zerokvm-setup on
    sudo reboot

`zerokvm-setup on` changes `/boot/firmware/config.txt` so the camera port expects the C790. The camera
doesn't work while it is on. `sudo zerokvm-setup off` and a restart put the file back as it was.

Open ZeroKVM from the launcher. On Gh0st OS it asks for your password the first time you type or point,
because only root may make a USB keyboard.

## Keys

| Keys | What they do |
|---|---|
| Fn+Space | next of: view, type, mouse |
| 4, 6 | type, mouse |
| 5, 7 | zoom out, zoom in |
| 8 | menu: display mode, frame rate, Ctrl+Alt+Del and more |
| F Z X C or arrows | look around, or move the mouse |
| Enter, Backspace, P | mouse: left, right and middle button. Hold Enter and move to drag |
| R, V | mouse: scroll |
| W, Space | view: whole picture, freeze |
| S, Enter | view: save the picture to Pictures, hide or show the bars |
| Fn+Alt, then a key | type: the Windows or Cmd key |
| H, Esc | the list of keys, back or quit |

While you type, every key goes to the computer, Esc too. Fn+Space gets you out.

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
| Signal, but no picture | a mode over 1080p at 50 Hz, or the ribbon cable |

For a report, run `/usr/share/APPLaunch/bin/zerokvm --stats` from the Terminal and keep what it prints.

## What is tested

In emulators, with `test/run.py`:

- on the Raspberry Pi's own kernel (6.18), with a simulated HDMI input: picture and colours, zoom,
  display modes, lost and bad signals, saving a picture, and Gh0st OS's pause and resume messages
- on a PC kernel, with a USB device port wired to its own host: typing, shortcuts, pointer, drag, wheel,
  Ctrl+Alt+Del, and that no key stays pressed if the app dies
- as a user who is refused root: the picture keeps working

Also checked: the display data (EDID) with `edid-decode`, and `zerokvm-setup` on copies of both systems'
`config.txt`.

**Only the real device can show:** that the C790 answers and its picture arrives over the ribbon, that the
CardputerZero's USB port works as a keyboard, Gh0st OS's password prompt, and speed, heat and battery life.

## Limits

- The camera port has two lanes here, so the most it takes is 1080p at 50 Hz. The app offers up to 1080p at 30.
- No sound. The C790's sound pins are taken by the CardputerZero's own sound chip.
- The view is on the device only. There is no web page, so nothing listens on the network.

## Build it

    make                                          # on the device
    make CROSS=aarch64-linux-gnu- deb             # on a PC: dist/zerokvm_0.1.0_arm64.deb
    make && ./zerokvm --demo                      # a test picture, no adapter needed

`--demo` still needs a 320x170 16-bit framebuffer, named in `LV_LINUX_FBDEV_DEVICE`.
Tests: `test/rig.sh` gets the kernels, then `test/run.py` runs everything in about a minute and a half.

Why it is built this way: [docs/design.md](docs/design.md).

## Not the same as

[cp0-ZeroKVM](https://github.com/zhuzhe1983/cp0-ZeroKVM) is another KVM for the CardputerZero, listed in
M5Stack's store under the name ZeroKVM. It takes HDMI from a USB capture dongle, not from the C790, and has
a web page and Bluetooth. The two packages have different names and files, so both can be installed.

## Licence

MIT. The letters are [Terminus Font](https://terminus-font.sourceforge.net/), under the SIL Open Font License
in [tools/OFL.txt](tools/OFL.txt).
