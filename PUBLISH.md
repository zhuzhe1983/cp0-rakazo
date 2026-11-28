# Application Store Publish Record

Keep this file in the application project root. Update it when package
metadata, listing copy, assets, privacy choices, or submission status changes.

Portal: <https://dev.cardputer.cc/#/mine> (submissions & uploads: <https://dev.cardputer.cc/#/upload>)

## Package

- Debian package path: `artifacts/rakazo_0.3.0-m5stack1_arm64.deb`
- Package: `rakazo`
- Complete Debian version (including revision): `0.3.0-m5stack1`
- Package size: `682564` bytes (0.7 MB)
- Package SHA-256: `4f540b8caa1b8aeac8d3f762a750065d5503fb4f8fa937e3adaab0e62cd25754`
- Binary SHA-256 (packaged stripped ELF): `790c442cda323deb88936af9cca8da000dbd20b772e2d90e3881b50feb09df65` (unstripped `dist/M5CardputerZero-Rakazo`: `8729048fdc3ab20e5ade19a09be9f04fb5e406f699dd6db50e04a173da19068a`)
- Architecture: `arm64`
- Maintainer: `Zhu Zhe <1917345+zhuzhe1983@users.noreply.github.com>`
- APPLaunch desktop path: `/usr/share/APPLaunch/applications/rakazo.desktop`
- Executable path: `/usr/share/APPLaunch/bin/M5CardputerZero-Rakazo`

## Source and Ownership

- Public source repository: <https://github.com/zhuzhe1983/cp0-rakazo>
- Source branch / release tag / initial commit: `main` / tag `v0.3.0-m5stack1` (`bc24f093e5edb7878192ca3fbdd76a992dd1fbe8`)
- GitHub Release buffer asset URL & digest:
  - Release tag: <https://github.com/zhuzhe1983/packages/releases/tag/czdev-buffer>
  - Asset URL: <https://github.com/zhuzhe1983/packages/releases/download/czdev-buffer/rakazo_0.3.0-m5stack1_arm64.deb>
  - Asset SHA-256: `4f540b8caa1b8aeac8d3f762a750065d5503fb4f8fa937e3adaab0e62cd25754` (`682564` bytes)
- Expected GitHub uploader/owner: `zhuzhe1983`
- Hide uploader email: `true`

## Listing

- Application name: `Rakazo`
- One-line summary (maximum 80 characters): `Rakazo AI client with SSE chat, voice STT/TTS, inline images, and PC bridge.` (76 chars)
- Description: Native 320x170 LVGL 9.5 client for self-hosted and cloud Rakazo AI teammates on CardputerZero. Supports Email + Password and 6-digit email code (OTP) sign-in, organizations/spaces/agents/groups browsing, real-time SSE streaming chat, tool activity display, inline artifact and web images (with LVGL 9.5 `lodepng` `lv_draw_buf_t` fix and large-artifact loading), Left/Right (`←/→` or `Z/C`) agent switching in Chat, automatic PC bridge pairing for bots, bidirectional voice (ES8389 `AMIC` auto-gain STT + TTS reply playback), mid-run follow-ups, stop/retry, approval/choice cards, and bot routines. Localized in English, `zh-CN`, and `ja`.
- Categories (1–2 from the current fixed enum): `AI`, `Radio & Comms`
- Author display name / GitHub: `Zhu Zhe` / `zhuzhe1983`
- License: `MIT`
- Four-character share code: `RKZO`
- Seven explicit permission booleans: `camera: false`, `microphone: true`, `imu: false`, `network: true`, `additional_hardware: false`, `background_service: false`, `external_display: false`

## Assets

- 256 x 256 source icon: `share/images/rakazo.png` (`61388` bytes, SHA-256 `670a4b0564aedf6b82c6d7d686aa82f25758ea85b7e5bf4d51fe1c4e798319a0`)
- Icon packaged in `.deb`: `/usr/share/APPLaunch/share/images/rakazo.png`
- Screenshot 1 (320 x 170): `store/screenshots/rakazo-roster-320x170.png` (`16158` bytes, SHA-256 `1bd94b58b910f98e7168984845868b85621269f51769bdf4e7521fb4fecd281a`)
- Screenshot 2 (320 x 170): `store/screenshots/rakazo-chat-320x170.png` (`10793` bytes, SHA-256 `c6e1d3b0f63d3bf6ffe43b65b9ba9fc3066bd14cf3f7c5d521688f1f47ac1238`)
- Screenshot 3 (320 x 170): `store/screenshots/rakazo-approval-320x170.png` (`8734` bytes, SHA-256 `0423e5cf7b9e2b023e05e3c46dab9a1a434df75fd65460dc45db9155ead54be3`)
- Screenshot 4 (320 x 170): `store/screenshots/rakazo-settings-320x170.png` (`8384` bytes, SHA-256 `1c70b9442098f6e971830e8a5bf3c7e565d12329ae95d31183cb42212a5e05a2`)
- Screenshot 5 (320 x 170): `store/screenshots/rakazo-login-320x170.png` (`10552` bytes, SHA-256 `cc9d02c7083f6d8687aada38aa864c3be6d61ad929a8ca121101534ec77bf42e`)
- Screenshot 6 (portal supports up to 6): N/A
- Screenshot provenance (device/version/state; identify any generated test media): Captured on 2026-11-28 from v0.3.0-m5stack1 via LVGL 9.5 SDL (`SDL_VIDEODRIVER=dummy`) offscreen snapshot (`320 x 170`) connected over live HTTP + SSE + WebSocket to local mock server `tests/mock_rakazo_server.py` (demo server `http://127.0.0.1:18952`, demo account `demo@rakazo.local`, device name `CardputerZero`, zero private data). Visually inspected after capture to confirm inline PNG rendering (`chart.png`), `< OpsBot 1/4 >` agent switcher header, PC Bridge `Connected · CardputerZero`, and default-on toggles.

## Device Delivery (when in scope)

- Timestamped backup / rollback path: `/home/pi/backups/rakazo-backup-20261128-201614` on CardputerZero test device (user `pi`)
- Previous installed version and executable SHA-256: `0.3.0-m5stack1` pre-PNG-fix build (backed up to `/home/pi/backups/rakazo-backup-20261128-201614`; initial v0.1.0 backup preserved at `/home/pi/backups/rakazo-backup-20261128-135837`)
- Verified installed version and executable SHA-256: `0.3.0-m5stack1` via `dpkg -i rakazo_0.3.0-m5stack1_arm64.deb` (`DEB_SHA=4f540b8caa1b8aeac8d3f762a750065d5503fb4f8fa937e3adaab0e62cd25754`); `/usr/share/APPLaunch/bin/M5CardputerZero-Rakazo` SHA-256 `790c442cda323deb88936af9cca8da000dbd20b772e2d90e3881b50feb09df65` (`LDD_OK`, all runtime libraries resolved)
- APPLaunch service scope / process UID / active state: user service `systemctl --user is-active APPLaunch.service` -> `active`, UID `1000 (pi)`
- Physical entry launch, meaningful operation, keyboard and clean return: Verified `FB_LAUNCH_ALIVE=yes` on `/dev/fb_lcd` (`panel-mipi-dbid`, 320×170 RGB565), ES8389 `AMIC` audio input + TTS playback, inline image rendering, clean exit, and `APPLaunch.service` restored (`active`).
- User settings and cached-data preservation check: Runtime config stored strictly on device at `~/.config/cardputerzero-rakazo/config.json` (`0600` permissions, signed session token only, no plaintext password persisted, zero credentials in repo, screenshots, `.deb`, or PR).

## Preflight

- [x] `.deb` exists and can be parsed (`artifacts/rakazo_0.3.0-m5stack1_arm64.deb`).
- [x] Control fields contain Package, Version, Architecture, and Maintainer.
- [x] Architecture is appropriate for the package (`arm64` for native binaries).
- [x] APPLaunch `.desktop`, executable, and PNG icon exist inside the package.
- [x] Package name (`rakazo`), title (`Rakazo`), and share code (`RKZO`) verified unique against live `https://cardputer.cc/generated/registry.json` (243 apps).
- [x] Listing copy and categories passed local `prepublish_check.py`, upstream `install_path_policy.py` (`PASS`), and upstream `store_meta_policy.py` (`PASS`).
- [x] 5 clean, visually verified 320 x 170 RGB PNG screenshots exist (`store/screenshots/rakazo-*-320x170.png`).
- [x] Filename and control version agree, including Debian revision (`0.3.0-m5stack1`).
- [x] Store icon (`pool/main/rakazo/rakazo.png`, 256 x 256 RGB PNG) committed alongside `meta.json` and screenshots.
- [x] Required runtime libraries and non-root launch verified on physical device (`LDD_OK`).
- [x] Physical device deployment completed: previous files backed up, service active, checksum and real framebuffer launch verified.
- [x] No credentials, tokens, or private server details are embedded.
- [x] User explicitly requested external store submission on 2026-11-28.

## Submission Result

- Status: `submitted — CI passed (0 warnings), demo video posted, awaiting maintainer review`
- Submitted at: `2026-11-28T12:16:49Z` (`2026-11-28 20:16:49 +08:00`); `source_repo` updated at `2026-11-28T12:29:35Z` (PR head `8db4b990afa23e8f790aab53bae7ab1ab905ba98`)
- Submission type: `new app` (`rakazo` `0.3.0-m5stack1`, `arm64`)
- PR route: contributor fork `zhuzhe1983/packages:publish/rakazo-0.3.0-m5stack1-1795868189` -> `CardputerZero/packages:main` (runs full `validate-pr.yml` CI)
- Tracking / pull-request URL: <https://github.com/CardputerZero/packages/pull/1044>
- Actions URLs (latest commit `8db4b99`):
  - Validate Package PR (`SUCCESS`): <https://github.com/CardputerZero/packages/actions/runs/46144922113>
  - Capture Submission to Staging (`SUCCESS`): <https://github.com/CardputerZero/packages/actions/runs/46144920136>
  - Comment Package Validation (`SUCCESS`): <https://github.com/CardputerZero/packages/actions/runs/46144943940>
- Validation report: **Passed (`## ✅ Package Validation Passed`, 0 warnings)** — verified bot comment <https://github.com/CardputerZero/packages/pull/1044#issuecomment-7239269469>. Full policy validation ran and passed (4 files, 1 arm64 ELF, SHA-256 `4f540b8caa1b8aeac8d3f762a750065d5503fb4f8fa937e3adaab0e62cd25754`, `source_repo: https://github.com/zhuzhe1983/cp0-rakazo`, zero warnings/suggestions). Will not auto-merge per new-app policy until maintainer approves/merges.
- Merge commit/time: pending maintainer review
- Packages deployment / website registry synchronization: pending PR #1044 merge

## Review Evidence

- Physical-device demo video path: attached directly to PR #1044 by `zhuzhe1983`
- Video shows launch, main functionality and exit: attached by uploader for maintainer review
- Video attachment / PR comment URL: <https://github.com/CardputerZero/packages/pull/1044#issuecomment-7239192939>
- New-app maintainer review: pending (PR #1044 is `OPEN`, all automated checks green with 0 warnings)
- Actual published icon / screenshot paths (in PR #1044):
  - `pool/main/rakazo/rakazo.png`
  - `pool/main/rakazo/screenshots/rakazo-roster-320x170.png`
  - `pool/main/rakazo/screenshots/rakazo-chat-320x170.png`
  - `pool/main/rakazo/screenshots/rakazo-approval-320x170.png`
  - `pool/main/rakazo/screenshots/rakazo-settings-320x170.png`
  - `pool/main/rakazo/screenshots/rakazo-login-320x170.png`
- Metadata published_at / updated_at: pending merge
- Final live-store verification: pending merge & Pages/registry deployment
- Global / China catalog version, review state and permissions: pending merge
- Public download URL / size / independently verified SHA-256: buffer asset `https://github.com/zhuzhe1983/packages/releases/download/czdev-buffer/rakazo_0.3.0-m5stack1_arm64.deb` (`682564` bytes, SHA-256 `4f540b8caa1b8aeac8d3f762a750065d5503fb4f8fa937e3adaab0e62cd25754`); official store mirror URL pending merge
- Published screenshot URLs / dimensions / hashes: pending merge
