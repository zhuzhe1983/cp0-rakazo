from pathlib import Path
import os
import platform

arch = platform.machine()
homebrew_toolchain = "/opt/homebrew/bin"
has_homebrew_aarch64 = os.path.exists(os.path.join(homebrew_toolchain, "aarch64-linux-gnu-gcc"))

local_path = Path(os.getcwd())
workspace_root = local_path.parent.parent
sdk_candidates = [
    Path(os.environ["CARDPUTERZERO_SDK_PATH"]) if "CARDPUTERZERO_SDK_PATH" in os.environ else None,
    workspace_root / "SDK",
    workspace_root / "Launcher" / "SDK",
]
sdk_path = next((p.resolve() for p in sdk_candidates if p is not None and p.exists()), (workspace_root / "SDK").resolve())
ext_components_path = Path(
    os.environ.get("CARDPUTERZERO_EXT_COMPONENTS_PATH", str(sdk_path.parent / "ext_components"))
).resolve()

version_file = ext_components_path / "cp0_lvgl" / "sdk_version.txt"
version = version_file.read_text(encoding="utf-8").strip() if version_file.exists() else "v0.0.7"
static_lib_candidates = [
    sdk_path / "github_source" / f"static_lib_{version}",
    local_path / "static_lib",
    local_path.parent / "Calendar" / "static_lib",
]
static_lib_path = next((p.resolve() for p in static_lib_candidates if p.exists()), static_lib_candidates[0])

mode = "native-fbdev"
config_lines = []
if os.environ.get("CardputerZero", "") in ("1", "y", "Y", "true", "TRUE"):
    mode = "cross-cp0"
    config_lines = [
        "CONFIG_V9_5_LV_USE_LINUX_FBDEV=y",
        "CONFIG_V9_5_LV_USE_EVDEV=y",
        "CONFIG_V9_5_LV_DRAW_SW_ASM_NEON=y",
        "CONFIG_V9_5_LV_USE_DRAW_SW_ASM=1",
    ]
    if has_homebrew_aarch64:
        config_lines.append(f'CONFIG_TOOLCHAIN_PATH="{homebrew_toolchain}"')
    config_lines.append('CONFIG_TOOLCHAIN_PREFIX="aarch64-linux-gnu-"')
    sysroot_str = static_lib_path.as_posix().replace('"', r'\"')
    config_lines.append(f'CONFIG_TOOLCHAIN_SYSROOT="{sysroot_str}"')
elif arch != "aarch64" or os.environ.get("RAKAZO_SDL", "") in ("1", "y", "Y"):
    mode = "sdl"
    config_lines = [
        "CONFIG_V9_5_LV_USE_SDL=y",
    ]
else:
    mode = "native-fbdev"
    config_lines = [
        "CONFIG_V9_5_LV_USE_LINUX_FBDEV=y",
        "CONFIG_V9_5_LV_USE_EVDEV=y",
        "CONFIG_V9_5_LV_DRAW_SW_ASM_NEON=y",
        "CONFIG_V9_5_LV_USE_DRAW_SW_ASM=1",
    ]

config_dir = Path("build") / "config"
config_dir.mkdir(parents=True, exist_ok=True)
config_tmp_path = config_dir / "config_tmp.mk"
selection_path = config_dir / "selected-mode.txt"

config_tmp_content = "\n".join(config_lines) + "\n"
selection_content = f"mode={mode}\n{config_tmp_content}"
previous_selection = selection_path.read_text(encoding="utf-8") if selection_path.exists() else ""

if previous_selection != selection_content or not config_tmp_path.exists():
    for stale in ("global_config.mk", "global_config.h", "lvgl_config.h"):
        stale_path = config_dir / stale
        if stale_path.exists():
            stale_path.unlink()
    config_tmp_path.write_text(config_tmp_content, encoding="utf-8")
    selection_path.write_text(selection_content, encoding="utf-8")

os.environ["SDK_PATH"] = str(sdk_path)
os.environ["EXT_COMPONENTS_PATH"] = str(ext_components_path)
os.environ["RAKAZO_BUILD_MODE"] = mode
if mode == "cross-cp0":
    os.environ["RAKAZO_STATIC_SYSROOT"] = str(static_lib_path)

env = SConscript(
    str(sdk_path / "tools" / "scons" / "project.py"),
    variant_dir=os.getcwd(),
    duplicate=0,
)
