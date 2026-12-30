# Cardputer Zero agent skill

A community skill for **Codex, Claude Code, OpenCode and Antigravity** working with M5Stack Cardputer Zero and Zero Lite Linux devices.

[Русская инструкция](README.ru.md) · [Agent instructions](SKILL.md) · [Sources and provenance](references/sources.md)

## What it covers

- Hardware discovery and CM0 Linux interfaces.
- LVGL application development, simulation, ARM64 builds and Debian packaging.
- APPLaunch integration, boot performance and systemd messages over the logo.
- Display smoothness, framebuffer uploads and unnecessary redraws.
- Battery use, backlight timeout and checking suspend support.
- USB routing, ADB reconnect problems, USB networking and MTP file browsing.

The instructions use progressive disclosure: the agent reads the relevant reference for the task. A read-only diagnostic script gathers device information without sudo.

## Install

Copy this entire repository folder, including its supporting files, into the directory for your agent. Name the folder **cardputer-zero**.

| Agent | Project directory | User directory |
| --- | --- | --- |
| Codex | .agents/skills/cardputer-zero | ~/.agents/skills/cardputer-zero |
| Claude Code | .claude/skills/cardputer-zero | ~/.claude/skills/cardputer-zero |
| OpenCode | .opencode/skills/cardputer-zero | ~/.config/opencode/skills/cardputer-zero |
| Antigravity | .agents/skills/cardputer-zero | ~/.gemini/config/skills/cardputer-zero |

For example, install for Claude Code in the current project:

```sh
git clone https://github.com/AdvaScript/cardputer-zero-skill.git .claude/skills/cardputer-zero
```

Start a new agent session and ask it to use **cardputer-zero**. Explicit invocation is available as `$cardputer-zero` in Codex and `/cardputer-zero` in Claude Code. Check your agent version's discovery rules if the skill is missing.

## Example requests

- “Use cardputer-zero to build a timer app and package it for my device.”
- “Use cardputer-zero to diagnose ADB connecting and immediately disconnecting.”
- “Measure startup and make the launcher available sooner.”
- “Check whether my installed kernel supports sleep.”

The skill needs shell and file tools. SSH or ADB is needed for live device work. Browsing helps verify current upstream behavior. No particular MCP plugin is required.

## Diagnostics

Run from this folder through an existing authorized SSH alias:

```sh
ssh cardputer 'sh -s' < scripts/snapshot.sh
```

Or select the intended ADB device:

```sh
adb -s DEVICE_SERIAL shell sh < scripts/snapshot.sh
```

Review output before sharing. The script avoids private keys, Wi-Fi credentials and network profiles. Root ADB cannot necessarily inspect the owner's systemd user session; use an owner SSH session for that part.

## Evidence and limitations

Researched on 2026-12-04. Practical observations came from a Debian 13 arm64 Cardputer Zero with APPLaunch 0.6.111. Version-specific fixes are labeled as case studies, and the skill directs agents to inspect each device before applying them.

Skill structure, internal links and diagnostic script execution were checked. The script was run on the device through the owner's SSH session. Discovery paths were checked against the four agents' documentation; full end-to-end behavior inside all four agents has not been tested. Windows MTP compatibility is based on Microsoft's documented driver support and was not tested on Windows.

This is an independent community project. It is not affiliated with or endorsed by M5Stack or the agent vendors. Upstream source code and assets are linked, not bundled.

## Contributing

Reports and improvements are welcome. Include the board edition, image, kernel, launcher version and a reproducible symptom. Remove credentials and personal data from logs. Distinguish measured results from hypotheses, and link the relevant upstream revision when changing technical guidance.

## License

MIT. See [LICENSE](LICENSE).
