# Application development and delivery

## Choose an entry point

Use the official [Template](https://github.com/CardputerZero/Template) for a standalone Linux GUI. Use a small CLI application if its interaction suits a terminal. Extend APPLaunch itself only when changing home navigation, shared status UI, settings or launcher behavior. An existing project should keep its working framework.

Clone the chosen repository into a development directory and record its commit. Read its CMake options or SCons profile and dependency pins. Keep host simulation and device output in separate build directories. A desktop simulator helps layout and keyboard iteration, while hardware checks establish display, input and peripheral behavior.

The inspected Template commit was `477fa6d217b683e3084c361a757f03dc8ca9f753`. Its source uses C++17, CMake 3.31, LVGL 9.5 and SDL for desktop. Verify those requirements in the checkout. Its implementation is organized around model/viewmodel, LVGL screens/widgets, assets and Linux input. [Template source](https://github.com/CardputerZero/Template/tree/477fa6d217b683e3084c361a757f03dc8ca9f753)

## Build examples

These commands are starting points from the inspected CMake presets. Install the dependencies appropriate to the host only after reading the checkout. Run `cmake --list-presets` and `cmake --build --list-presets` when names differ.

```sh
git clone https://github.com/CardputerZero/Template.git my-app
cd my-app
cmake --preset linux-x86-64
cmake --build --preset linux-x86-64-rel
# Device cross build on a configured development host:
cmake --preset cp0-cross
cmake --build --preset cp0-cross-rel
```

The native device preset is `cp0-native`. Limit native build parallelism to avoid exhausting 512 MB RAM. A cross build needs both an aarch64 toolchain and target headers/libraries from a matching sysroot. Confirm the resulting artifact with `file` and `readelf -h`. Check shared-library requirements on the target using `ldd` for trusted artifacts. Host x86 libraries must never enter an ARM link.

Relevant CMake options include `USE_DESKTOP`, `APP_FRAMEBUFFER_DEVICE`, `APP_USE_DRM`, `APP_DRM_DEVICE`, `APP_KEY_INPUT_DEVICE`, and `APP_ASSETS_ROOT`. Discover the LCD and keyboard before configuring device paths. DRM can fail if another process owns the connector. [CMake implementation](https://github.com/CardputerZero/Template/blob/main/CMakeLists.txt)

A previous launcher build on Arch used GCC 16 with a Debian GCC 14 sysroot and failed in C++ headers. A matching GCC 14 plus sysroot C++ headers and support files resolved it. Undefined references from transitive target shared libraries required target `-Wl,-rpath-link` directories. Diagnose include/link searches instead of changing libc declarations or disabling errors.

## Interaction and lifecycle

Design for the native 320×170 screen with readable labels and keyboard focus. Show a clear exit action and use the template's actual key mapping. Detect physical codes from evdev; event numbers vary. Keep slow network, file and peripheral work outside the UI thread. Return results through the framework's UI queue/timer, and release workers, callbacks and resources when leaving a screen.

A launcher-owned child application must return the display and input cleanly. Verify launch, navigation, exit, and re-entry through APPLaunch. A successful manual execution alone does not establish launcher integration.

For APPLaunch internals, inspect `ext_components/cp0_lvgl` and `projects/APPLaunch/main/ui`. The custom keyboard event and native LVGL navigation event can both be delivered. Avoid processing a single press twice. Copy event fields before asynchronous work because dispatcher-owned memory has a limited lifetime. Consult the checkout's input chapter and headers for the current contract.

## Package and install

Use the repository's package target. In the inspected Template, `cmake/cm0-package.cmake` configures CPack DEB output, launcher descriptors and assets. Set application identity, maintainer, version and Debian revision. Inspect `APP_INSTALL_SYSTEMD_SERVICE`; ordinary launcher apps generally do not need an independently enabled boot service.

A typical package places its executable under `/usr/bin`, assets under `/usr/share/<app>`, and its descriptor under `/usr/share/APPLaunch/applications`. Read the installed launcher's descriptor parser before assuming all freedesktop fields or relative icon paths behave identically. Prefer absolute paths in a new standalone descriptor when supported.

```ini
[Desktop Entry]
Type=Application
Name=My App
Exec=/usr/bin/my-app
Icon=/usr/share/my-app/images/icon.png
Terminal=false
Categories=Utility;
```

Inspect `dpkg-deb --info` and `dpkg-deb --contents`, including maintainer scripts and service actions, before deployment. Transfer through the selected SSH or ADB transport. Install with apt so dependencies can be resolved. Preserve an existing package/version for rollback. Validate the icon, user permissions, assets and launch/exit behavior on the device. Store publication is an additional action the user must request. [Packaging implementation](https://github.com/CardputerZero/Template/blob/main/cmake/cm0-package.cmake)

For APPLaunch at the inspected 0.6.111 tag, the SCons cross profile is `linux_x86_cross_cp0_config_defaults.mk`. The entry point is `projects/APPLaunch/SConstruct`; it obtains its BSP version from `ext_components/cp0_lvgl/sdk_version.txt`. Retain matching runtime resources when deploying a rebuilt binary. [Launcher build entry point](https://github.com/CardputerZero/launcher/blob/launcher-v0.6.111/projects/APPLaunch/SConstruct)
