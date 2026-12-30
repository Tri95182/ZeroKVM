#!/bin/sh
# Run on the Linux device. No writes, privilege escalation or automatic repairs.
# Output may identify hardware/software. Review it before public sharing.
set -u
export LC_ALL=C
export SYSTEMD_PAGER=cat
export PAGER=cat

section() { printf '\n## %s\n' "$1"; }
optional() {
    if command -v "$1" >/dev/null 2>&1; then
        "$@" 2>&1 || :
    else
        printf 'Unavailable: %s\n' "$1"
    fi
}
read_files() {
    for path do
        [ -f "$path" ] && [ -r "$path" ] || continue
        printf '%s: ' "$path"
        cat "$path" 2>/dev/null || :
        printf '\n'
    done
}
section 'Identity and image'
read_files /proc/device-tree/model /etc/os-release
optional uname -srmo
optional dpkg --print-architecture
optional dpkg-query -W applaunch
section 'Boot and services'
optional uptime
optional systemd-analyze time
optional systemd-analyze critical-chain
optional systemctl --failed --no-pager
optional systemctl show adbd.service cardputer-adb-hotplug.service fb_load.service     -p Id -p ActiveState -p SubState -p FragmentPath -p DropInPaths
optional systemctl --user show APPLaunch.service     -p Id -p ActiveState -p NRestarts -p ActiveEnterTimestampMonotonic
section 'Display and input'
read_files /proc/fb /proc/bus/input/devices
for path in /sys/class/graphics/fb*/name /sys/class/graphics/fb*/virtual_size     /sys/class/graphics/fb*/stride /sys/class/graphics/fb*/bits_per_pixel     /sys/class/drm/*/status; do
    read_files "$path"
done
section 'Backlight and power'
for path in /sys/class/backlight/*/brightness /sys/class/backlight/*/actual_brightness     /sys/class/backlight/*/max_brightness /sys/class/power_supply/*/uevent     /sys/devices/system/cpu/cpufreq/policy*/scaling_governor     /sys/devices/system/cpu/cpufreq/policy*/scaling_available_governors; do
    read_files "$path"
done
read_files /sys/power/state /sys/power/mem_sleep
kernel_config="/boot/config-$(uname -r)"
if [ -r "$kernel_config" ]; then
    grep -E 'CONFIG_(SUSPEND|HIBERNATION)' "$kernel_config" || :
fi
section 'USB'
optional lsusb
for path in /sys/class/udc/*/state /sys/class/udc/*/current_speed; do
    read_files "$path"
done
section 'Storage capacity'
optional df -h / /boot/firmware
exit 0
