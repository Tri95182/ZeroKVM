# Notes for Claude

ZeroKVM is an app for the M5Stack CardputerZero. It is used on Gh0st OS, and should keep working on
M5's stock firmware.

## Skills

They are in `.claude/skills`. `SOURCES.md` there says where they come from.

- Before changing the app or its package, read `gh0st-app`. Fixing something that breaks on Gh0st OS:
  `gh0st-app-port`. Checking a release: `gh0st-app-audit`.
- `cardputer-zero` is for the device itself: USB, power, boot, display and hardware faults. Its advice
  on building and packaging apps is for M5's template and the stock launcher.
- **Where they disagree, the Gh0st OS skills win.** The fixes in `cardputer-zero` were measured on
  stock firmware: check that the service or file exists on Gh0st OS before using one.
- ZeroKVM draws its own screen and doesn't use the Gh0st SDK or LVGL. It follows the skill's rules
  by hand. Don't move it to either unless asked.

## Check a package

```sh
python3 .claude/skills/gh0st-app/tools/gh0st-app-check dist/zerokvm_*_arm64.deb
```

It needs `zstd`. Fix every error and read every warning. Run on the source folder, it always reports
"No DEBIAN/control found", because ours is `packaging/control`.
