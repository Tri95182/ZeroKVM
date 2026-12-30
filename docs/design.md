# Why ZeroKVM is built this way

## An app, not PiKVM

PiKVM is a whole system: its own Linux, web server and USB setup. It would replace Gh0st OS, and it has no
driver for this screen or keyboard. What carries over is its approach, and three choices here follow it:
ask the computer for 720p, use an absolute mouse, and make the USB keyboard with the kernel's gadget
support. No PiKVM code is copied.

## The backbone

    C790 (HDMI) --+                       +--> the device's screen
                  +--> picture hub (hub) -+
    USB adapter --+                       |
    USB monitor --+                       +--> zerokvm-web --> phones and laptops

    the device's keys --+
                        +--> who controls (control) --> root helper --> USB keyboard and two mice
    phones, laptops ----+                       or --> zerokvm-bt  --> the same over Bluetooth

**A source** (`source.h`) hands over a picture, what changed in it, and words for when there is none. Nothing else in the app
knows which source it has, so another one means one more file.

**The hub** runs one source while anyone looks and rests it when nobody does. A phone keeps it going while Gh0st OS has
another app in front.

**One controls at a time,** the newest to ask. A change of hands lets go of every key.

**The web page is a separate program,** in Rust, without root. It faces the network, so a fault in it must not reach the
rest: it gets copies of pictures and may send keys, nothing else. The messages are in [web-link.md](web-link.md).

## The app in C, linked statically

The CardputerZero has 512 MB of memory and four slow cores, and two systems to support. A static program has
nothing to install, starts at once and is the same file on both.

## Picture

**1280x720 at 60 Hz by default.** The kernel gives the camera port two lanes. In the format used (UYVY) 1080p60
doesn't fit and 720p60 does with room to spare. The screen is 320x170, so 720p already has four times the
pixels each way: more would cost memory traffic and show nothing.

**The app tells the computer what to send.** The C790 has no display data of its own, so the app writes an EDID.
It writes only if it differs, because every write looks to the computer like unplugging the display. It lists
no sound, so the computer keeps using its own speakers.

**800x600 and 640x480 are there for reading.** Shrinking 720p to 320 pixels makes small text unreadable. A
smaller desktop makes everything on it bigger. Zoom up to 1:1 covers the rest.

**The driver's older interface (legacy unicam).** That is what the plain `dtoverlay=tc358743` selects, and
everything is then on one device node. The other mode needs a media pipeline set up by hand.

**Cached buffers.** The driver's own buffers are uncached, and the scaler reads every pixel, which is slow
from uncached memory on this chip. The app gives the driver buffers from the DMA heap instead, and falls back
to the driver's if that fails.

**Averaging, not skipping, pixels.** Thin lines and text would otherwise flicker in and out. Only screen rows
that changed are written, because the screen hangs on a slow SPI bus.

## A USB adapter

**The driver is Linux's.** Capture sticks say they are webcams (UVC), so one source file works with all of them. It
runs in the app, without root.

**JPEG, not plain video.** USB 2.0 carries plain 720p at about 10 pictures a second, and JPEG at 30 or more. The app asks
for 30 at most: unpacking is the work here, and more would only cost battery.

**Unpacked only when somebody looks.** Of the pictures that come, only those that the screen or a phone needs are
unpacked. libjpeg-turbo does it with this chip's vector instructions.

**One bad picture costs one picture.** Some spoiled JPEGs leave the decoder refusing good ones too, so it is made anew
after each it can't read.

**No signal looks like a picture.** Most sticks send black or a test picture of their own when nothing is plugged into
them, and don't say so. The app shows what they send.

## Keyboard and mouse

**An absolute mouse.** The app sends where the pointer is, not how far it moved, so it knows the spot, marks it
and keeps the zoomed view on it. The computer's pointer acceleration doesn't matter.

**A normal mouse beside it.** Some systems take only a mouse that says how far it moved. Both are always plugged in, and
the menu picks which one is used, so changing it doesn't unplug anything.

**A boot keyboard.** It is the simplest kind of USB keyboard, which firmware screens usually accept. How the
CardputerZero's Sym keys become symbols assumes a US layout on the computer.

**Bluetooth beside USB.** The chip has one USB controller. With an adapter plugged in it is the host, so it can't be a
keyboard at the same time. `zerokvm-bt` offers the same keyboard and two mice over Bluetooth LE, through the system's
BlueZ, which any user may ask for this. It comes from Gh0st OS's own Keyboard app, whose way of pairing it keeps: only
while the page is open, and with the same code on both screens. The messages are in [bt-link.md](bt-link.md). The exact
mouse calls itself a pointer, since Linux would otherwise make one device of it and the normal one.

**Root for one small part.** Making a USB device needs root. The picture and the keys don't, so only a helper
runs as root: the same program with `--usb-helper`. It starts the first time you type or point, takes fixed-size
key and mouse reports from the app and nothing else, and its device nodes belong to root alone. If root is
refused, the picture keeps working.

**No stuck keys.** Leaving typing releases everything. If the app dies, its socket to the helper closes, the helper
removes the USB device, and the computer sees a keyboard unplugged.

## What differs between the systems

Only `src/platform.c` knows: where the screen and keyboard are, which both systems name in the environment, and
Gh0st OS's messages (pause, resume, keep awake). When paused, the app lets go of the camera port and the screen.

## The USB monitor

**DisplayLink, since drivers for it exist.** A computer sends no picture over USB by itself. Linux has a driver built in, and
Windows and Mac have DisplayLink's. The decoder (`dl.c`) is ported from doominator42's ZeroKVM.

**Root makes the device and never reads from it.** The helper sets up the USB function (FunctionFS) and hands its two files to
the app. What the computer sends, which could be anything, is read without root, and the decoder is tested with random data.

**Two threads.** FunctionFS files can't be polled for data, so one thread waits for control requests and one for the picture.

**The monitor comes first in the USB device,** before the keyboard, because Linux's driver always sends to endpoint 1.

**Another display mode unplugs and plugs in again.** The computer reads what a monitor can do only then.

## Phone viewing

**JPEG tiles, not video.** Only what changed is sent, sharp text matters more than motion, and every browser shows it with no
delay for buffering. The chip's H.264 encoder is there if this turns out too slow on the device.

**Shared memory between the two programs.** A 720p picture is 1.8 MB, 30 times a second. The app copies what changed into one of
three buffers and passes only its number.

**A login from the start.** Whoever reaches the page controls the computer.
