# Display smoothness and input

## Locate the seam

Collect framebuffer dimensions, format and stride, DRM connector identity, active display owners and launcher version. Check whether the visible problem is a slow application frame, several partial uploads, panel scanout tearing, or competing writers.

The inspected vendor overlay sets a 60 MHz SPI maximum and leaves the TE GPIO commented out. The vendor panel source explicitly leaves TE synchronization disabled pending wiring/timing verification. Confirm the exact current source and schematic before enabling TE or changing SPI speed. A framebuffer buffer swap cannot provide physical tear synchronization when the hardware path does not support it. [Overlay](https://github.com/m5stack/m5stack-linux-dtoverlays/blob/main/modules/CardputerZero/cardputerzero-v5-overlay.dts), [panel driver](https://github.com/m5stack/m5stack-linux-dtoverlays/blob/main/modules/st7789v-1.0/panel-mipi-dbi-m.c)

A 320×170 RGB565 frame contains 108800 bytes. Actual framebuffer stride and format can differ. At 60 MHz SPI, raw frame payload alone takes about 14.5 ms, before protocol and scheduling overhead. A 40 FPS application timer is not proof of 40 complete physical frames per second.

## Source inspection

For APPLaunch 0.6.111, follow:
- `ext_components/cp0_lvgl/src/cp0/cp0_lvgl_freambuffer.c` for display creation.
- The SDK's selected LVGL `src/drivers/display/fb/lv_linux_fbdev.c` for actual flush behavior.
- Generated build configuration for render mode, mmap, buffers, draw threads and refresh period.
- `ext_components/cp0_lvgl/src/ui_app_page.cpp` for shared status UI.
- `projects/APPLaunch/main/ui/animation` for navigation animation.

Inspect the configured SDK rather than assuming a vanilla LVGL checkout. [Launcher revision](https://github.com/CardputerZero/launcher/tree/launcher-v0.6.111)

## Practical patch approach

A tested patch used a full-size LVGL DIRECT render buffer, waited for the final flush in a refresh cycle, then issued one full-frame pwrite to fbdev. This avoided publishing independently rendered top/bottom regions. It also compared the rendered buffer against the live framebuffer and skipped identical images. A private last-frame cache alone can become stale when child apps draw to the display.

That optimization was guarded for 320×170, 16 bpp, 640-byte stride, zero offsets and zero rotation. Other modes retained their original path. Generalize only with correct pitch, clipping, rotation, offsets and pixel format handling. Handle EINTR and check the exact byte count. Do not claim that pwrite makes physical scanout atomic.

DIRECT renders invalidated regions into a full screen buffer, whereas FULL redraws the screen each time. Select based on the actual LVGL version and driver. A refresh period of 25 ms was tried; lower periods can increase CPU usage and queue writes faster than the panel can consume.

## Avoid unnecessary animation work

A charging animation on this device continuously invalidated the status area. With full frame publishing, it generated roughly 112 uploads during a three-second static-menu observation. A static charging marker plus unchanged-frame suppression reduced that observation to zero writes. Keep low-battery warnings and update the real charge state. Measure CPU and redraw activity in both charging and battery modes before deciding.

Trace a short bounded sample of the actual process when needed, for example strace with pwrite64 filtered and arguments truncated. Instrumentation itself affects timing. During key injection, preserve press/release pairing and avoid triggering installed applications unintentionally.

Verify navigation, idle, lock/unlock, child app launch/return and display rotation modes supported by the app. Service liveness and a complete screenshot establish only part of the result; visual smoothness needs observation of the physical screen.
