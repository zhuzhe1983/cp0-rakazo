#pragma once

#include <string>
#include <vector>

namespace rakazo {

enum class FontProfile {
    UiSans,
    TechnicalMono,
    CjkSimplifiedChinese,
    CjkJapanese,
};

const char *font_profile_name(FontProfile profile);
const char *font_profile_environment(FontProfile profile);

std::vector<std::string> font_candidates(
    FontProfile profile,
    const std::string &executable_dir,
    const std::string &profile_override = std::string());

}  // namespace rakazo
