#!/usr/bin/env bash
set -euo pipefail

app_root="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
export PATH="/opt/homebrew/bin:/usr/local/bin:${PATH}"

if [[ "${1:-}" != "--no-build" ]]; then
    (
        cd "$app_root"
        CONFIG_REPO_AUTOMATION=1 CardputerZero=y scons -j"${jobs}"
    )
fi

bin_path="$app_root/dist/M5CardputerZero-Rakazo"
if [[ ! -f "$bin_path" ]]; then
    echo "missing binary: $bin_path" >&2
    exit 1
fi
if ! file "$bin_path" | grep -q 'ELF 64-bit.*ARM aarch64'; then
    echo "binary is not Linux AArch64: $(file "$bin_path")" >&2
    exit 1
fi

version="$(awk -F': ' '$1 == "Version" {print $2; exit}' "$app_root/packaging/control")"
pkg="$(awk -F': ' '$1 == "Package" {print $2; exit}' "$app_root/packaging/control")"
arch="$(awk -F': ' '$1 == "Architecture" {print $2; exit}' "$app_root/packaging/control")"

artifacts_dir="$app_root/artifacts"
mkdir -p "$artifacts_dir"
stage_dir="$(mktemp -d "$artifacts_dir/stage.XXXXXX")"
chmod 0755 "$stage_dir"
trap 'rm -rf -- "$stage_dir"' EXIT

install -d \
    "$stage_dir/DEBIAN" \
    "$stage_dir/usr/share/APPLaunch/applications" \
    "$stage_dir/usr/share/APPLaunch/bin" \
    "$stage_dir/usr/share/APPLaunch/share/images" \
    "$stage_dir/usr/share/APPLaunch/share/rakazo/skills/kandao-focus/scripts" \
    "$stage_dir/usr/share/APPLaunch/share/rakazo/skills/kandao-focus/references" \
    "$stage_dir/usr/lib/udev/rules.d" \
    "$stage_dir/usr/share/doc/${pkg}"

install -m 0644 "$app_root/packaging/control" "$stage_dir/DEBIAN/control"
install -m 0755 "$bin_path" "$stage_dir/usr/share/APPLaunch/bin/M5CardputerZero-Rakazo"
if command -v aarch64-linux-gnu-strip >/dev/null 2>&1; then
    aarch64-linux-gnu-strip "$stage_dir/usr/share/APPLaunch/bin/M5CardputerZero-Rakazo"
fi
install -m 0755 "$app_root/scripts/rakazo-kandao-focus" "$stage_dir/usr/share/APPLaunch/bin/rakazo-kandao-focus"
install -m 0644 "$app_root/applications/rakazo.desktop" "$stage_dir/usr/share/APPLaunch/applications/rakazo.desktop"
install -m 0644 "$app_root/share/images/rakazo.png" "$stage_dir/usr/share/APPLaunch/share/images/rakazo.png"
install -m 0644 "$app_root/share/skills/kandao-focus/SKILL.md" \
    "$stage_dir/usr/share/APPLaunch/share/rakazo/skills/kandao-focus/SKILL.md"
install -m 0755 "$app_root/share/skills/kandao-focus/scripts/kandao_focus_ctl.py" \
    "$stage_dir/usr/share/APPLaunch/share/rakazo/skills/kandao-focus/scripts/kandao_focus_ctl.py"
install -m 0644 "$app_root/share/skills/kandao-focus/references/protocol.md" \
    "$stage_dir/usr/share/APPLaunch/share/rakazo/skills/kandao-focus/references/protocol.md"
install -m 0644 "$app_root/packaging/99-rakazo-kandao-focus.rules" \
    "$stage_dir/usr/lib/udev/rules.d/99-rakazo-kandao-focus.rules"
install -m 0644 "$app_root/LICENSE" "$stage_dir/usr/share/doc/${pkg}/copyright"

out_deb="$artifacts_dir/${pkg}_${version}_${arch}.deb"
dpkg-deb --root-owner-group -Zxz -b "$stage_dir" "$out_deb"
echo "Built: $out_deb"
shasum -a 256 "$out_deb" "$stage_dir/usr/share/APPLaunch/bin/M5CardputerZero-Rakazo" "$bin_path"
