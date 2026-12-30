# Power, idle and sleep

## Establish what can be measured

Read battery status, voltage/current/power attributes, temperature, CPU policy and backlight range. The Linux power_supply ABI normally uses microvolts, microamps, microwatts and tenths of degrees Celsius, but confirm the driver's attributes. Battery current while charging is a net battery measurement and cannot establish total system consumption.

Compare equivalent brightness, radios, peripherals, workload and temperature. Let readings stabilize. Keep a functional workload check so power savings do not come from broken networking or a stalled app.

## Changes with useful tradeoffs

Reduce brightness using the existing launcher setting and configure its idle screen-off timeout if appropriate. Discover the schema first; one build stored brightness and dark_time in the user's cardputerzero config. Avoid racing the running app's persistence writer. A sysfs brightness write may be temporary while configuration is persistent.

Remove redundant redraws and background polling supported by measurements. Inspect available CPU governors and their tunables before changing them. A performance governor can improve interaction and increase battery use; a powersave governor can make the UI sluggish. Prefer an appropriate dynamic policy when available.

Wi-Fi powersave can affect latency and availability. Check its current state and NetworkManager profile before changing it. Bluetooth, audio, HDMI and sensor power choices should follow what the user actually uses. Generic power scripts that disable all radios can sever remote access.

Changing gpu_mem/CMA changes memory allocation and may affect camera or graphics applications. Treat it as a workload-specific memory change, not a universal power saving.

## Sleep support

Check:
```sh
cat /sys/power/state
cat /sys/power/mem_sleep 2>/dev/null
grep -E 'CONFIG_(SUSPEND|HIBERNATION)' /boot/config-$(uname -r)
```

The inspected factory kernel had both suspend and hibernation disabled and no usable mem_sleep entry. That establishes the installed software's capability, not an absolute claim about all CM0 hardware or future kernels. Enabling a kernel option alone does not provide working device suspend, wake sources or resume drivers.

Raspberry Pi documents CM0's lowest shutdown power mode with GLOBAL_EN low after a clean OS shutdown. That is a power-off path, not a tested RAM-preserving sleep implementation. Validate carrier wiring and documented wake/power control before implementing a shutdown shortcut. A physical switch may be needed to remove power. Never write arbitrary power-expander registers to imitate a sleep mode. [CM0 datasheet, power section](https://pip-assets.raspberrypi.com/categories/1286-raspberry-pi-compute-module-zero/documents/RP-009251-DS-3-cm0-datasheet.pdf?disposition=inline#page=10)

Report screen-off/lock as screen-off/lock. Reserve “suspend works” for a demonstrated suspend and reliable resume cycle with identified wake sources.
