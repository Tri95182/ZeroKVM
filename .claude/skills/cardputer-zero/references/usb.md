# USB, ADB, file access and reconnect diagnosis

## Diagnose from the cable inward

Use C2/HUB labels as described in [hardware.md](hardware.md). Keep Wi-Fi SSH during gadget experiments.

| Evidence | Next investigation |
| --- | --- |
| No USB event on host, device UDC not attached | Physical route, cable, port, power and controller role |
| Host add/remove events or descriptor failures | Transport stability, controller resets, gadget descriptors, host power behavior |
| Device enumerates, adb lists nothing | ADB interface, host permissions, FunctionFS endpoints, selected ADB server |
| adb says unauthorized | Host key and device authorization mechanism |
| adb says offline | adbd transport, endpoint lifetime, protocol logs |
| adb shell works | Check requested file/UI operation independently |

Host tools include lsusb, adb devices -l and udevadm monitor on Linux, or Device Manager and adb on Windows. Device tools include UDC state/current_speed, dmesg, effective adbd units and its journal. Read configfs gadget functions, links and UDC binding. A generic Nexus/Pixel label may come from the VID/PID database while the device's product string says Cardputer.

Root ADB shells were observed on one image. Check id every time. Authorization prompts from Android are not guaranteed on Debian adbd. Do not solve authorization by publishing ADB over the LAN.

## Reconnect loop found in practice

APPLaunch 0.6.111 installed cardputer-adb-hotplug.service. Its watcher restarted adbd on configured/suspended transitions, even when a FunctionFS transport existed. The journal showed a valid enumeration followed immediately by a service-induced disconnect. Disabling that watcher removed this source of resets.

High-speed enumeration also remained unreliable on the tested host/cable/controller combination. Capping the gadget's max_speed to full-speed before binding UDC, then starting adbd with a fresh transport, established working connections. Both interventions were used; the experiment did not isolate a unique physical cause. Full Speed limits the link to 12 Mbit/s nominal. Do not apply it automatically to healthy devices.

Before changing speed, unbind UDC or set it during pre-activation setup. Keep the original speed/units for rollback. Do not force peripheral mode permanently if the user needs HUB mode. Repeated controller resets should have a finite attempt limit.

[Vendor hotplug implementation](https://github.com/CardputerZero/launcher/blob/launcher-v0.6.111/scripts/cardputer_adb_hotplug.c), [Linux gadget configfs documentation](https://docs.kernel.org/usb/gadget_configfs.html)

## Compose USB functions deliberately

The same controller can expose several interfaces. Common functions are ffs.adb, ecm.usb0, and ffs.mtp. Inspect existing factory scripts before extending them. Exactly one service should own gadget setup and teardown.

Order of operations:
1. Prepare configfs identity/configuration/functions and FunctionFS mounts.
2. Start each FunctionFS responder and wait for its ready state, with a timeout.
3. Link desired functions, configure valid descriptors and bind UDC only after readiness.
4. During shutdown, unbind UDC, stop responders, unmount FunctionFS and remove links/functions in reverse dependency order.

Use idempotent setup and explicit cleanup. A failed optional MTP startup can fall back to known working ADB/networking if all partially created state is removed. Test restart, unplug/replug and reboot separately. Capture effective drop-ins because ExecStartPre and ExecStartPost lists have different ordering implications from file names alone.

VID/PID examples in vendor scripts are compatibility observations, not assigned identifiers for arbitrary new products. A production USB identity requires appropriate ownership. Host caches can retain associations after a function layout changes.

## File browsing choices

| Requested experience | Mechanism | What it provides |
| --- | --- | --- |
| Manage Linux files over existing network | SFTP | User permissions and normal Linux paths |
| SFTP through a USB cable | ECM/NCM network gadget | Separate USB network; host IP configuration may be needed |
| Automatic portable-device entry in file managers | MTP | Exposed storage roots through the OS's MTP support |
| Literal disk/drive-letter behavior | USB mass storage | A dedicated backing volume with exclusive ownership |

Never export the running root block device writable as a mass-storage gadget while Linux also mounts it. For simultaneous file access, choose a file-level protocol. A separate mass-storage image must have an explicit host/device ownership handoff.

A Dolphin bookmark is local to that computer. MTP descriptors let compatible hosts discover the device. Windows has an in-box MTP driver, but actual Windows recognition must still be tested; Linux enumeration does not establish it. ECM networking and ADB have their own Windows driver requirements. [Microsoft MTP guidance](https://learn.microsoft.com/en-us/windows-hardware/drivers/portable/guidance-for-the-hardware-vendor)

## MTP implementation notes

uMTP-Responder provides a userspace FunctionFS implementation. Debian packaged version 1.3.10 worked in the case study. New upstream config options may be unsupported by older packaged versions; read startup logs for syntax errors.

FunctionFS mount directory permissions must let the responder traverse the directory and open ep0 and subsequent endpoints. Setting the directory mode to 0600 caused permission denied; an appropriate traversable directory with responder ownership resolved it.

Run the responder with the file owner's permissions and restrict exported roots. A shared folder is a useful initial scope. Exporting HOME includes .ssh, application tokens and histories when hidden-file support is on. Do not widen it beyond the user's request. A read-only root export still makes readable configuration visible and can encounter proc/sys/dev pseudo-filesystems; expose selected directories instead when those meet the goal.

MTP roots act as independent stores. A fake '..' folder or symlink is not a reliable escape above a store. Use another explicitly exported store or SFTP for broader navigation. Verify nested browsing and a temporary file transfer if file writing is part of the request.

The validated setup offered ADB, ECM and MTP together at full-speed. KDE's udev/Solid recognized MTP and KIO listed its stores. Windows was expected to use its built-in MTP support but was not available for testing. [uMTP-Responder](https://github.com/viveris/uMTP-Responder)
