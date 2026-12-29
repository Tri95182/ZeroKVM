# Why ZeroKVM is built this way

## An app, not PiKVM

PiKVM is a whole system: its own Linux, web server and USB setup. It would replace Gh0st OS, and it has no
driver for this screen or keyboard. What carries over is its approach, and three choices here follow it:
ask the computer for 720p, use an absolute mouse, and make the USB keyboard with the kernel's gadget
support. No PiKVM code is copied, so this repository is MIT.

## One program in C, linked statically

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

## Keyboard and mouse

**An absolute mouse.** The app sends where the pointer is, not how far it moved, so it knows the spot, marks it
and keeps the zoomed view on it. The computer's pointer acceleration doesn't matter.

**A boot keyboard.** It is the simplest kind of USB keyboard, which firmware screens usually accept. How the
CardputerZero's Sym keys become symbols assumes a US layout on the computer.

**Root for one small part.** Making a USB device needs root. The picture and the keys don't, so only a helper
runs as root: the same program with `--usb-helper`. It starts the first time you type or point, takes fixed-size
key and mouse reports from the app and nothing else, and its device nodes belong to root alone. If root is
refused, the picture keeps working.

**No stuck keys.** Leaving typing releases everything. If the app dies, its socket to the helper closes, the helper
removes the USB device, and the computer sees a keyboard unplugged.

## What differs between the systems

Only `src/platform.c` knows: where the screen and keyboard are, which both systems name in the environment, and
Gh0st OS's messages (pause, resume, keep awake). When paused, the app lets go of the camera port and the screen.

## Next: seeing it from a browser

That is the biggest thing PiKVM has and this doesn't. PiKVM's uStreamer could do it as a separate program. It is GPLv3,
and only one program can read the C790 at a time, so the app would have to take its picture from uStreamer.
It would need a login from the start, since whoever reaches the page controls the computer.
