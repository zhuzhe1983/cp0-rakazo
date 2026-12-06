#pragma once

#include <string>
#include <vector>

namespace rakazo {

constexpr const char *kKandaoSkillName = "kandao-focus";
constexpr const char *kKandaoSkillVersion = "v2";
constexpr const char *kKandaoSkillMarkerPrefix = "<!-- cardputerzero-rakazo-skill: kandao-focus ";
constexpr const char *kKandaoSkillMarker = "<!-- cardputerzero-rakazo-skill: kandao-focus v2 -->";

// Load canonical SKILL.md (prefers installed share/rakazo/skills/kandao-focus/SKILL.md,
// falls back to embedded copy so standalone binaries work even without external files).
std::string load_kandao_skill_markdown(const std::string &exe_dir = {});

// Load standalone zero-dependency Python 3 controller script (prefers installed copy,
// falls back to embedded copy).
std::string load_kandao_skill_script(const std::string &exe_dir = {});

// Provision skills/kandao-focus/{SKILL.md,scripts/kandao_focus_ctl.py} inside a bot's
// local computer workspace (and ~/.local/share/cardputerzero-rakazo/skills/kandao-focus).
bool provision_local_kandao_skill(const std::string &workspace_dir, const std::string &exe_dir = {});

// Ensure user-home shared skill directory exists and return path to executable controller.
std::string ensure_shared_kandao_skill(const std::string &exe_dir = {});

// Standalone native C++ Kandao Focus CLI (invoked via `M5CardputerZero-Rakazo --kandao-focus ...`).
// Works with zero dependency on the KandaoFocus GUI app or Python packages.
int run_kandao_focus_cli(const std::vector<std::string> &args);

}  // namespace rakazo
