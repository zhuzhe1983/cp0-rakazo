# Application Store Publish Record

Keep this file in the application project root. Update it when package
metadata, listing copy, assets, privacy choices, or submission status changes.

Portal: <https://dev.cardputer.cc/#/mine> (submissions & uploads: <https://dev.cardputer.cc/#/upload>)

## Package

- Debian package path: `artifacts/rakazo_0.4.0-m5stack1_arm64.deb`
- Package: `rakazo`
- Complete Debian version (including revision): `0.4.0-m5stack1`
- Package size: `754524` bytes (0.7 MB)
- Package SHA-256: `a65170dcdd5d3e2ea6815e17b0c40810ec750e7c054ad57fd0d838ce5b719078`
- Binary SHA-256 (packaged stripped ELF): `5d4b4b7e26b1048c58dce5ff98c98d4c80a7325f203d5801d386a6306b026dab`
- Architecture: `arm64`
- Maintainer: `Zhu Zhe <1917345+zhuzhe1983@users.noreply.github.com>`
- APPLaunch desktop path: `/usr/share/APPLaunch/applications/rakazo.desktop`
- Executable path: `/usr/share/APPLaunch/bin/M5CardputerZero-Rakazo`

## Source and Ownership

- Public source repository: <https://github.com/zhuzhe1983/cp0-rakazo>
- Source branch / release tag / commit: `main` / tag `v0.4.0-m5stack1` (`a05c4c7a281322f3b579934c1f5637e396c54d02`)
- GitHub Release buffer asset URL & digest:
  - Release tag: <https://github.com/zhuzhe1983/packages/releases/tag/czdev-buffer>
  - Asset URL: <https://github.com/zhuzhe1983/packages/releases/download/czdev-buffer/rakazo_0.4.0-m5stack1_arm64.deb>
  - Asset SHA-256: `a65170dcdd5d3e2ea6815e17b0c40810ec750e7c054ad57fd0d838ce5b719078` (`754524` bytes)
- Expected GitHub uploader/owner: `zhuzhe1983`
- Hide uploader email: `true`

## Listing

- Application name: `Rakazo`
- One-line summary (maximum 80 characters): `Rakazo AI client with SSE chat, voice STT/TTS, inline images, and PC bridge.` (76 chars)
- Description: Native 320x170 LVGL 9.5 client for self-hosted and cloud Rakazo AI teammates on CardputerZero with SSE streaming chat, tool activity display, inline artifact/web images, automatic PC Bridge pairing, bidirectional voice (STT/TTS), and a built-in standalone Kandao Focus camera skill & controller (USB UVC XU direct + LAN ESP32 Focus Bridge, synced to Rakazo Agent Skills and local bot workspaces without needing the KandaoFocus app installed). Localized in English, `zh-CN`, and `ja`.
- Categories (1–2 from the current fixed enum): `AI`, `Radio & Comms`
- Author display name / GitHub: `Zhu Zhe` / `zhuzhe1983`
- License: `MIT`
- Four-character share code: `RKZO` (preserved; UUID `8871c792-17ba-5f6e-9dfb-024db45a98f5`)
- Seven explicit permission booleans: `camera: true`, `microphone: true`, `imu: false`, `network: true`, `additional_hardware: true`, `background_service: false`, `external_display: false`

## Assets

- 256 x 256 source icon: `share/images/rakazo.png` (`61388` bytes, SHA-256 `670a4b0564aedf6b82c6d7d686aa82f25758ea85b7e5bf4d51fe1c4e798319a0`)
- Icon packaged in `.deb`: `/usr/share/APPLaunch/share/images/rakazo.png`
- Screenshot 1 (320 x 170): `store/screenshots/rakazo-roster-320x170.png`
- Screenshot 2 (320 x 170): `store/screenshots/rakazo-chat-320x170.png`
- Screenshot 3 (320 x 170): `store/screenshots/rakazo-approval-320x170.png`
- Screenshot 4 (320 x 170): `store/screenshots/rakazo-settings-v04-320x170.png` (`163448` bytes, SHA-256 `69f0a165cf5e61b7d48e9c0e21fb8e8216421eec6ad970c0c6e1fd33d7341f65`, new filename for CDN freshness showing `Focus Skill: Synced v2`)
- Screenshot 5 (320 x 170): `store/screenshots/rakazo-login-320x170.png`
- Screenshot provenance: Clean 320 x 170 offscreen LVGL 9.5 SDL captures against `tests/mock_rakazo_server.py` (demo account `demo@example.com`, zero private tokens or real servers).

## Device Delivery (when in scope)

- Timestamped backup / rollback path: `/home/pi/backups/kandao-rakazo-backup-20261206-100841` on CardputerZero (`cp0`, user `pi`)
- Previous installed version: `0.4.0-m5stack1` pre-skill-upgrade build (previous published store version `0.3.0-m5stack1` via PR #1044)
- Verified installed version and executable SHA-256: `0.4.0-m5stack1` via `dpkg -i rakazo_0.4.0-m5stack1_arm64.deb`; `/usr/share/APPLaunch/bin/M5CardputerZero-Rakazo` SHA-256 `5d4b4b7e26b1048c58dce5ff98c98d4c80a7325f203d5801d386a6306b026dab` (`ldd` OK)
- APPLaunch service scope / process UID / active state: user service `systemctl --user is-active APPLaunch.service` -> `active` (user `pi`)
- Physical entry launch, meaningful operation, keyboard and clean return: Verified on `/dev/fb_lcd`, runtime font loading (`DejaVuSans`, `JetBrainsMono`, `AlibabaPuHuiTi`), local skill provisioning under `/home/pi/.local/share/cardputerzero-rakazo/skills/kandao-focus/`, standalone CLI `rakazo-kandao-focus` & `kandao_focus_ctl.py` execution, clean SIGTERM exit, and `APPLaunch.service` restored (`active`).
- User settings and cached-data preservation check: Runtime config preserved under `~/.config/cardputerzero-rakazo/config.json` (`0600`), zero credentials in repo, screenshots, `.deb`, or PR.

## Preflight

- [x] `.deb` exists and can be parsed (`artifacts/rakazo_0.4.0-m5stack1_arm64.deb`).
- [x] Control fields contain Package, Version, Architecture, and Maintainer.
- [x] Architecture is appropriate (`arm64`).
- [x] APPLaunch `.desktop`, executable, PNG icon, udev rule (`99-rakazo-kandao-focus.rules`), wrapper CLI, and standalone skill files exist inside the package with zero conflict with `kandao-focus`.
- [x] Preserved stable package name (`rakazo`), share code (`RKZO`), and UUID (`8871c792-17ba-5f6e-9dfb-024db45a98f5`).
- [x] Passed `prepublish_check.py`, upstream `install_path_policy.py` (`PASS`), and upstream `store_meta_policy.py` (`0 errors, 0 warnings`).
- [x] Physical device deployment and real `/dev/fb_lcd` launch verified.
- [x] User explicitly requested update submission on 2026-12-06.

## Submission Result

- Status: `live — validated, auto-merged, deployed to Global and China catalogs, download & screenshot SHA-256 verified`
- Submitted at: `2026-12-06T03:04:44Z` (`2026-12-06 11:04:44 +08:00`)
- Submission type: `existing-app update` (`rakazo` `0.3.0-m5stack1` -> `0.4.0-m5stack1`, `arm64`)
- PR route: contributor fork `zhuzhe1983/packages:publish/rakazo-0.4.0-m5stack1-1796526268` -> `CardputerZero/packages:main`
- Tracking / pull-request URL: <https://github.com/CardputerZero/packages/pull/1353> (previous initial release PR: <https://github.com/CardputerZero/packages/pull/1044>, merged `2026-12-01T05:37:35Z`)
- Actions URLs:
  - Validate Package PR (`SUCCESS`): <https://github.com/CardputerZero/packages/actions/runs/47601398785>
  - Comment Package Validation + Auto-Merge (`SUCCESS`): <https://github.com/CardputerZero/packages/actions/runs/47601433797>
  - Deploy APT Repository to Pages (`SUCCESS`): <https://github.com/CardputerZero/packages/actions/runs/47601456301>
  - Sync Registry from Packages (`SUCCESS`): <https://github.com/CardputerZero/cardputerzero.github.io/actions/runs/47601622725>
  - Pages Build Deployment (`SUCCESS`): <https://github.com/CardputerZero/cardputerzero.github.io/actions/runs/47601647225>
- Validation report: **Passed (`## ✅ Package Validation Passed`, 0 errors, 0 warnings)** — 9 files, 1 arm64 ELF, SHA-256 `a65170dcdd5d3e2ea6815e17b0c40810ec750e7c054ad57fd0d838ce5b719078`.
- Merge time: `2026-12-06T03:05:20Z` (`2026-12-06 11:05:20 +08:00`, auto-merged)

## Live Store Verification

- Global catalog (`https://cardputer.cc/generated/registry.json`): `version=0.4.0-m5stack1`, `updated_at=2026-12-06T03:07:34+00:00`, permissions updated (`camera: true`, `additional_hardware: true`), verified public `.deb` download `https://github.com/CardputerZero/packages/releases/download/apt-pool/rakazo_0.4.0-m5stack1_arm64.deb` (`754524` bytes, SHA-256 `a65170dcdd5d3e2ea6815e17b0c40810ec750e7c054ad57fd0d838ce5b719078` exact match).
- China catalog (`https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/packages/cn/registry.json`): `version=0.4.0-m5stack1`, `updated_at=2026-12-06T11:06:38+08:00`, permissions updated (`camera: true`, `additional_hardware: true`), verified public `.deb` download `https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/packages/pool/main/rakazo/rakazo_0.4.0-m5stack1_arm64.deb` (`754524` bytes, SHA-256 `a65170dcdd5d3e2ea6815e17b0c40810ec750e7c054ad57fd0d838ce5b719078` exact match).
- New Settings screenshot independently verified on both Global and China mirrors: `rakazo-settings-v04-320x170.png` (`320x170`, `163448` bytes, SHA-256 `69f0a165cf5e61b7d48e9c0e21fb8e8216421eec6ad970c0c6e1fd33d7341f65`).
