# Where these skills come from

Copied unchanged, so a newer copy can replace them. Checked on 2026-12-30.

| Folder | From | Licence |
|---|---|---|
| `gh0st-app`, `gh0st-app-port`, `gh0st-app-audit`, `README.md` | The latest release's `gh0st-app-skills.zip` of [therezor/CardPuterZeroOS](https://github.com/therezor/CardPuterZeroOS) (same files as commit `8e5f043`) | MIT, `LICENSE.gh0st-app` |
| `cardputer-zero` | [AdvaScript/cardputer-zero-skill](https://github.com/AdvaScript/cardputer-zero-skill), commit `4fa8c4e`, without the Russian README | MIT, `cardputer-zero/LICENSE` |

Which one wins when they disagree is in `CLAUDE.md` at the top of the repository.

## Looked at and left out

- [CardputerZero/skill](https://github.com/CardputerZero/skill), two skills for APPLaunch apps and
  the store. It has no licence, so it can't be copied here. It also tells apps to look for the
  screen in `/proc/fb`, assumes an LVGL app, and asks for exactly four store screenshots where the
  store now takes one to six. `gh0st-app/reference/packaging.md` covers the store.
- The four skills inside [CardputerZero/Template](https://github.com/CardputerZero/Template) (MIT).
  They are for apps made from that C++ and LVGL template, which ZeroKVM isn't.

## Update

Gh0st OS: download
[gh0st-app-skills.zip](https://github.com/therezor/CardPuterZeroOS/releases/latest/download/gh0st-app-skills.zip)
and replace its three folders and `README.md`. The other: copy its repository over `cardputer-zero`.
Then correct the commits above.
