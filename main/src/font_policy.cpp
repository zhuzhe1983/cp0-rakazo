#include "font_policy.h"

#include <algorithm>

namespace rakazo {
namespace {

void push_unique(std::vector<std::string> *paths, const std::string &path) {
    if (path.empty()) return;
    if (std::find(paths->begin(), paths->end(), path) == paths->end()) {
        paths->push_back(path);
    }
}

void push_app_candidates(std::vector<std::string> *paths,
                         const std::string &name,
                         const std::string &executable_dir) {
    push_unique(paths, "/usr/share/APPLaunch/share/font/" + name);
    push_unique(paths, "/usr/share/APPLaunch/fonts/" + name);
    if (!executable_dir.empty()) {
        push_unique(paths, executable_dir + "/fonts/" + name);
        push_unique(paths, executable_dir + "/../fonts/" + name);
        push_unique(paths, executable_dir + "/../share/font/" + name);
    }
    push_unique(paths, "fonts/" + name);
}

void push_system_candidates(std::vector<std::string> *paths, const std::string &name) {
    push_unique(paths, "/usr/share/fonts/truetype/dejavu/" + name);
    push_unique(paths, "/usr/share/fonts/truetype/jetbrains-mono/" + name);
    push_unique(paths, "/usr/share/fonts/truetype/jetbrains/" + name);
    push_unique(paths, "/usr/share/fonts/truetype/liberation/" + name);
    push_unique(paths, "/usr/share/fonts/truetype/noto/" + name);
    push_unique(paths, "/usr/share/fonts/opentype/noto/" + name);
    push_unique(paths, "/usr/share/fonts/TTF/" + name);
    push_unique(paths, "/usr/share/fonts/" + name);
    push_unique(paths, "/usr/local/share/fonts/" + name);
#ifdef __APPLE__
    push_unique(paths, "/opt/homebrew/share/fonts/" + name);
    push_unique(paths, "/Library/Fonts/" + name);
    push_unique(paths, "/System/Library/Fonts/" + name);
    push_unique(paths, "/System/Library/Fonts/Supplemental/" + name);
#endif
}

std::vector<std::string> profile_file_names(FontProfile profile) {
    switch (profile) {
    case FontProfile::UiSans:
        return {
            "DejaVuSans.ttf",
#ifdef __APPLE__
            "Arial.ttf",
            "Helvetica.ttc",
#endif
        };
    case FontProfile::TechnicalMono:
        return {
            "JetBrainsMono-Regular.ttf",
            "LiberationMono-Regular.ttf",
            "NotoSansMono-Regular.ttf",
#ifdef __APPLE__
            "Menlo.ttc",
            "Courier New.ttf",
#endif
        };
    case FontProfile::CjkSimplifiedChinese:
        // Prefer standalone SC TTF/OTF; never auto-pick generic NotoSansCJK-Regular.ttc
        // because LVGL 9.5 TinyTTF only opens face index 0.
        return {
            "NotoSansSC-Regular.ttf",
            "NotoSansCJKsc-Regular.otf",
            "NotoSansCJKsc-Regular.ttf",
            "NotoSansSC-Regular.otf",
            "AlibabaPuHuiTi-3-55-Regular.ttf",
#ifdef __APPLE__
            "STHeiti Light.ttc",
            "Arial Unicode.ttf",
#endif
        };
    case FontProfile::CjkJapanese:
        return {
            "NotoSansCJKjp-Regular.otf",
            "NotoSansCJKjp-Regular.ttf",
            "NotoSansJP-Regular.otf",
            "NotoSansJP-Regular.ttf",
        };
    }
    return {};
}

}  // namespace

const char *font_profile_name(FontProfile profile) {
    switch (profile) {
    case FontProfile::UiSans: return "ui-sans";
    case FontProfile::TechnicalMono: return "technical-mono";
    case FontProfile::CjkSimplifiedChinese: return "cjk-sc";
    case FontProfile::CjkJapanese: return "cjk-jp";
    }
    return "unknown";
}

const char *font_profile_environment(FontProfile profile) {
    switch (profile) {
    case FontProfile::UiSans: return "M5_RAKAZO_FONT_LATIN";
    case FontProfile::TechnicalMono: return "M5_RAKAZO_FONT_MONO";
    case FontProfile::CjkSimplifiedChinese: return "M5_RAKAZO_FONT_ZH";
    case FontProfile::CjkJapanese: return "M5_RAKAZO_FONT_JA";
    }
    return "";
}

std::vector<std::string> font_candidates(FontProfile profile,
                                         const std::string &executable_dir,
                                         const std::string &profile_override) {
    std::vector<std::string> paths;
    push_unique(&paths, profile_override);
    for (const std::string &name : profile_file_names(profile)) {
        push_app_candidates(&paths, name, executable_dir);
        push_system_candidates(&paths, name);
    }
    return paths;
}

}  // namespace rakazo
