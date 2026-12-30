# Hardware and Linux discovery

## Board identity

Cardputer Zero and Zero Lite belong to the Linux CM0 family. The ESP32 Cardputer and ADV use a different toolchain and operating model. Read the product label and `/proc/device-tree/model`, `uname -m`, `/etc/os-release` and `dpkg --print-architecture`. A familiar case or a generic USB product name does not identify the board.

The full Zero specification includes CM0 with BCM2837/RP3A0, four Cortex-A53 cores at 1 GHz, 512 MB RAM, a 320×170 ST7789 LCD, a 46-key keyboard, Wi-Fi, Bluetooth, Ethernet, audio, IMX219 camera, BMI270 IMU and battery. Check the Lite's current specification and attached hardware before offering camera/sensor features. [M5Stack product documentation](https://docs.m5stack.com/en/CardputerZero)

## Discover the Linux interfaces

| Component | Useful inspection | Decision |
| --- | --- | --- |
| LCD | `cat /proc/fb`, `ls -l /dev/fb* /dev/dri/*`, DRM connector status | Prefer a verified LCD symlink, not card0 by assumption |
| Keyboard | `/proc/bus/input/devices`, `/dev/input/by-path` | Match device name, then inspect evdev mapping |
| Backlight | `/sys/class/backlight/*/{brightness,actual_brightness,max_brightness}` | Scale values to its actual range |
| Battery | `/sys/class/power_supply/*/uevent` | Discover name, units, direction and charging state |
| CPU | `/sys/devices/system/cpu/cpufreq/policy*` | Available governors/frequencies are kernel-specific |
| USB device controller | `/sys/class/udc/*/state` | Establish device enumeration before debugging ADB |
| I2C/SPI/GPIO | DT overlays, driver bindings, schematic | Find ownership before direct access |

Vendor modules include M5IOE1, keyboard, backlight, audio and LCD support. The IO expander participates in several subsystems. A missing expander response can break more than one apparent peripheral. Match the live device tree and logs to [M5Stack overlays and modules](https://github.com/m5stack/m5stack-linux-dtoverlays).

Do not run broad I2C probing or write registers merely to inventory devices. A kernel driver may own the bus address. Discover through sysfs, DT and bound drivers first. For expansion development, consult the schematic for the exact board revision, voltage, alternate pin functions and USB routing. A Cap can share pins with another device. Shut down before attaching expansion Caps as directed by M5Stack.

## USB switch

The physical switch routes the CM0 USB connection either toward **C2** (device connection to a computer) or **HUB** (onboard USB ports and Ethernet). Use the printed C2/HUB labels. Orientation words can become ambiguous when the device is rotated. In C2 mode, attach the computer to the connector marked C2 with a data cable. A charging indicator proves power only.

In HUB mode, the board can enumerate its own hub/Ethernet. Moving to C2 can remove that Ethernet interface, so Wi-Fi is a useful independent management link. [M5Stack usage and USB guide](https://docs.m5stack.com/en/compute/cardputerzero/usage)

## Factory software and customized images

A worked example used Debian 13 arm64, kernel 6.18.39+rpt-rpi-v8, APPLaunch 0.6.111 and `cardputerzero-v5-overlay`. These are evidence from one setup, not a minimum requirement. Typical paths included `/usr/share/APPLaunch`, `/dev/fb_lcd` and `~/.config/cardputerzero/config.json`. Resolve their actual values on each device.
