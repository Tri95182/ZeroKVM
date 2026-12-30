# Boot performance, services and visible logs

## Measure the useful milestone

Record at least kernel/userspace startup, APPLaunch's start timestamp and first usable UI if observable. Firmware time before the kernel may be absent from systemd measurements. A completed graphical.target does not imply that the internal display is ready.

```sh
systemd-analyze time
systemd-analyze blame
systemd-analyze critical-chain
systemd-analyze critical-chain lightdm.service
systemctl --failed --no-pager
systemctl --user show APPLaunch.service -p ActiveEnterTimestampMonotonic -p NRestarts
journalctl -b -u fb_load.service -o short-monotonic --no-pager
journalctl --user -b -u APPLaunch.service -o short-monotonic --no-pager
```

Run the user commands inside the actual owner session. Read unit dependencies before treating a long blame duration as a blocker. Dependencies can overlap. Distinguish network availability, graphical login and actual launcher startup.

## Candidate changes and their conditions

- ADB USB setup can usually run without network-online. Inspect what its actual scripts do. If removing an unwanted Wants/After dependency, remember that list resets in drop-ins can remove other required dependencies. Preserve the remaining graph and verify the effective unit.
- Completed cloud-init provisioning can sometimes be skipped on subsequent boots. Confirm the instance completed and that the user does not depend on ongoing provisioning. Back up its state and avoid deleting network profiles it generated.
- Graphical login may wait for network.target even when the launcher supports offline use. Check remote mounts, name-service needs and session startup commands before reducing that ordering.
- NetworkManager/Netplan on one image regenerated profiles several times and synchronously ran systemctl daemon-reload each time. A trace identified the repeated cost. Defer/coalesce only the proven redundant reloads while preserving required generated configuration. This is an image-specific experiment, not a standard tweak.
- Inspect desktop/compositor services before disabling them. HDMI, desktop apps and remote desktop may use a seemingly idle service. A lower default target can change functionality.
- Keep fsck and memory/swap behavior unless measurement supports a different design. Hiding startup work does not remove its cost.

For dependency removals that a drop-in cannot express narrowly, a full unit override may be necessary. This shadows future vendor updates. Record its origin/version, preserve a backup and revisit it after package upgrades. Validate with systemd-analyze verify, then inspect the effective graph.

## Case study with limits

On a customized Debian 13/APPLaunch 0.6.111 device, a measured sequence was 49.9 → 43.7 → 41.0 seconds to finish Linux startup. APPLaunch's service started near 44 seconds initially and near 19 seconds after changes that allowed it to start alongside networking. This does not establish a universal target or first-interactive-frame timing. Changes included completed provisioning, unnecessary USB network waiting, login ordering and a targeted Netplan reload workaround.

Keep one change group per measurement when practical. Separate a faster visible UI from a faster whole-system milestone.

## Messages over the vendor logo

The inspected image used three stages: firmware splash from config.txt, userspace fb_load through DRM, then APPLaunch. Removing quiet alone will not necessarily produce the requested overlay. The kernel command line can disable fbcon mapping, and fb_load/APPLaunch may overwrite the console.

Use a single display owner per stage. Extend the userspace splash renderer for composited text when the user wants a preserved logo with real logs. Read the journal for the current boot only, and optionally filter PID 1 for systemd messages. Render bounded rows, wrap long text and handle missing journal/display gracefully. Restore the background under old glyphs before drawing new ones. Damage only the area changed. Exit and release DRM ownership when the application takes over. Keep a timeout or graceful handover so a failed launcher does not leave an unkillable renderer.

For text with per-character shading, fill only character cells containing visible text; preserve logo pixels between words and outside those cells. Spacing and wrap width are user choices. Validate the actual rotated output and row bounds. A framebuffer screenshot cannot show physical panel scanout timing.

The source is `modules/st7789v-1.0/fb_load.c`. Its exact dimensions, transformation, application detection and DRM handover must be inspected before patching. Early firmware output is a separate stage. [Vendor splash implementation](https://github.com/m5stack/m5stack-linux-dtoverlays/blob/main/modules/st7789v-1.0/fb_load.c)
