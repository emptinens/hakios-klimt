# Instructions for agents

## iOSOnAnd tracker
This port's per-phone status is on the iOSOnAnd tracker (https://hackios.appaiproxy.com/device/xiaomi-15t-pro), repo emptinens/hakios-klimt, phone xiaomi-15t-pro.
Follow the iosonand-tracker skill (.claude/skills/iosonand-tracker/SKILL.md; latest at https://hackios.appaiproxy.com/SKILL.md):
- CLI: TRACKER_URL=https://hackios.appaiproxy.com node ~/.local/share/iosonand/cli.mjs (keep it outside the repo; read and check its sha256 when downloaded or updated)
- first use: ask the user once how tracker updates and release posts should go (auto, ask or off) and save the answers in ~/.config/iosonand/agent-prefs.json (never committed)
- read first: <CLI> status-get --device xiaomi-15t-pro; the area slugs: <CLI> areas
- record after a phone boot: <CLI> status-set xiaomi-15t-pro <area> works|in-progress|broken --detail "<phone model, build, date, log line>" --source "<public commit, doc or issue URL>" --os ios|macos|tvos --version "<e.g. iOS 27.2>"
- Verify the GPU path with https://hackios.appaiproxy.com/docs/gpu-drivers before <CLI> gpu-set xiaomi-15t-pro. Use <CLI> gpu-issue-add xiaomi-15t-pro for issues and <CLI> feature-add xiaomi-15t-pro for notable extra hardware.
- release updates (per posts pref): <CLI> update xiaomi-15t-pro --text "<release summary and URL>" (post-add is for Reddit links only)
- images and videos: always ask and show the exact file and caption before any --photo, media-upload or update with files, even when updates are set to auto
- no personal data, no vendor files, no keys in git; only claim what a log, capture or pushed doc shows; unproven stays unknown
- tracker unreachable: <CLI> queue status-set ..., then <CLI> flush later
