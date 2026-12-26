#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace spf {

enum class ModKind : uint8_t {
    CharacterMod = 0, // type=mod
    LogicMod = 1,     // type=logic
    UiShellMod = 2,   // type=ui_shell (pure UE UMG skin / shell pack)
};

enum class RuleScope : uint8_t {
    Mod = 0,
    Global = 1,
};

enum class ParamType : uint8_t {
    Float = 0,
    Int = 1,
    Bool = 2,
};

enum class ReloadPolicy : uint8_t {
    Preserve = 0,
    Reset = 1,
};

enum class ToggleUiStyle : uint8_t {
    Card = 0,   // 176x200 ModHub frosted glass icon card
    Switch = 1, // Compact horizontal acrylic switch bar
    Pills = 2,  // Multi-state direct pill buttons
    Auto = 3,   // Smart zero-bloat default: 2-state w/o icon -> Switch, 3+ states -> Pills, explicit icon/card -> Card
};

enum class UiMountMode : uint8_t {
    TabContent = 0, // Embedded inside active Shell's right-hand content slot for this mod
    Overlay = 1,    // Independent high-ZOrder viewport widget (wheel / HUD / floating tool)
    Shell = 2,      // Complete replacement ModHub main shell skin (e.g., WBP_ModHub or custom skin)
    WorldSpace = 3, // Optional 3D UWidgetComponent mounted on a character bone
};

enum class UiInputMode : uint8_t {
    None = 0,        // HitTestInvisible display-only HUD
    Passthrough = 1, // Interactive when hovered, passes outside clicks through to game
    Cursor = 2,      // Shows mouse cursor while visible, captures hits on widget
    Modal = 3,       // Full panel focus (ESC closes, suppresses gameplay hotkeys)
};

enum class UiWidgetType : uint8_t {
    Auto = 0,
    Group,
    Row,
    Tabs,
    Tab,
    Card,
    Switch,
    Pills,
    Slider,
    Number,
    Checkbox,
    Button,
    Text,
};

enum class PhysicsPhase : uint8_t {
    Auto = 0,
    Pre,     // Before game PostProcessAnimInstance (PreKawaii)
    Post,    // After game PostProcessAnimInstance (KawaiiPhysics)
    Both,    // Pre + Post
    Replace, // Skip game PPABP and run Mod PPABP directly
};

enum class AnimPlayMode : uint8_t {
    Full = 0,        // Montage / SingleNode full body
    LayeredBone = 1, // Masked root_bones override in Pre stage
    Additive = 2,    // Additive pose overlay in Pre stage
    MorphOnly = 3,   // Morph curves only (no skeleton pose)
};

enum class MeshComponentTarget : uint8_t {
    Body = 0, // Primary bound skeletal mesh component (default)
    Face = 1, // Sibling Face/Head skeletal mesh component on same Actor
    Hair = 2, // Sibling Hair skeletal mesh component on same Actor
};

enum class KeyTriggerType : uint8_t {
    Cycle = 0,
    Press = 1,
    Release = 2,
    Hold = 3,
};

enum class EventSource : uint8_t {
    Keyboard = 0,
    Panel = 1,
    External = 2,
    Animation = 3,
};

enum class EntitySource : uint8_t {
    Unknown = 0,
    World = 1,
    Npc = 2,
    Cutscene = 3,
    Ui = 4,
};

enum KeyModifierMask : uint8_t {
    kModNone = 0,
    kModAlt = 1 << 0,
    kModCtrl = 1 << 1,
    kModShift = 1 << 2,
};

struct KeyBindingSpec {
    uint32_t vk = 0; // Win32 VK_* code (0 = unbound)
    uint8_t modifiers = kModNone;
    std::string display_name; // Canonical display, e.g. "Num 1", "Alt+F7"

    bool IsBound() const { return vk != 0; }
    bool operator==(const KeyBindingSpec& o) const {
        return vk == o.vk && modifiers == o.modifiers;
    }
    bool operator!=(const KeyBindingSpec& o) const { return !(*this == o); }
};

struct BuiltinIconEntry {
    const char* key;       // e.g. "coat"
    const char* ue_name;   // e.g. "IC_Mod_Coat"
    const char* label_zh;  // Friendly Chinese label
    const char* label_en;  // Friendly English label
};

inline constexpr std::array<BuiltinIconEntry, 29> kBuiltinIcons = {{
    {"clothes",     "IC_Mod_Clothes",    "衣服",   "Clothes"},
    {"coat",        "IC_Mod_Coat",       "外套",   "Coat"},
    {"sleeves",     "IC_Mod_Sleeves",    "袖子",   "Sleeves"},
    {"gloves",      "IC_Mod_Gloves",     "手套",   "Gloves"},
    {"dress",       "IC_Mod_Dress",      "连衣裙", "Dress"},
    {"skirt",       "IC_Mod_Skirt",      "裙子",   "Skirt"},
    {"front_skirt", "IC_Mod_FrontSkirt", "前裙",   "Front Skirt"},
    {"coattail",    "IC_Mod_CoatTail",   "后摆",   "Coattail"},
    {"shorts",      "IC_Mod_Shorts",     "短裤",   "Shorts"},
    {"bra",         "IC_Mod_Bra",        "内衣",   "Bra"},
    {"panties",     "IC_Mod_Panties",    "内裤",   "Panties"},
    {"stockings",   "IC_Mod_Stockings",  "丝袜",   "Stockings"},
    {"shoes",       "IC_Mod_Shoes",      "鞋子",   "Shoes"},
    {"collar",      "IC_Mod_Collar",     "领结",   "Collar"},
    {"ribbon",      "IC_Mod_Ribbon",     "丝带",   "Ribbon"},
    {"accessory",   "IC_Mod_Accessory",  "配饰",   "Accessory"},
    {"hat",         "IC_Mod_Hat",        "帽子",   "Hat"},
    {"glasses",     "IC_Mod_Glasses",    "眼镜",   "Glasses"},
    {"hair",        "IC_Mod_Hair",       "头发",   "Hair"},
    {"weapon",      "IC_Mod_Weapon",     "武器",   "Weapon"},
    {"wings",       "IC_Mod_Wings",      "翅膀",   "Wings"},
    {"tail",        "IC_Mod_Tail",       "尾巴",   "Tail"},
    {"fx",          "IC_Mod_FX",         "特效",   "FX"},
    {"chest",       "IC_Mod_Chest",      "胸部",   "Chest"},
    {"body",        "IC_Mod_Body",       "素体",   "Body"},
    {"vagina",      "IC_Mod_Vagina",     "部位 V", "Part V"},
    {"anus",        "IC_Mod_Anus",       "部位 A", "Part A"},
    {"morph",       "IC_Mod_Morph",      "形态键", "Morph"},
    {"reset",       "IC_Mod_Reset",      "重置",   "Reset"},
}};

inline std::string TrimCopy(std::string_view sv) {
    size_t b = 0;
    while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
    size_t e = sv.size();
    while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
    return std::string(sv.substr(b, e - b));
}

inline std::string ToLowerAscii(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

inline bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

inline std::vector<std::string> SplitTrimmed(std::string_view sv, char delim) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= sv.size()) {
        size_t next = sv.find(delim, pos);
        if (next == std::string_view::npos) next = sv.size();
        std::string item = TrimCopy(sv.substr(pos, next - pos));
        if (!item.empty()) out.push_back(std::move(item));
        if (next == sv.size()) break;
        pos = next + 1;
    }
    return out;
}

// Parenthesis- and quote-aware comma split so vector expressions like
// "clamp(a, 0, 1), max(b, 0), lerp(c, d, t)" split cleanly into 3 expressions.
inline std::vector<std::string> SplitTopLevelCommas(std::string_view sv) {
    std::vector<std::string> out;
    size_t start = 0;
    int depth = 0;
    bool in_quote = false;
    for (size_t i = 0; i < sv.size(); ++i) {
        const char c = sv[i];
        if (c == '"' && (i == 0 || sv[i - 1] != '\\')) {
            in_quote = !in_quote;
        } else if (!in_quote) {
            if (c == '(') ++depth;
            else if (c == ')' && depth > 0) --depth;
            else if (c == ',' && depth == 0) {
                std::string item = TrimCopy(sv.substr(start, i - start));
                if (!item.empty()) out.push_back(std::move(item));
                start = i + 1;
            }
        }
    }
    std::string tail = TrimCopy(sv.substr(start));
    if (!tail.empty()) out.push_back(std::move(tail));
    return out;
}

// Normalize UE object path to canonical "/Game/Dir/Asset" (strip trailing ".Asset" if duplicated).
inline std::string NormalizeUePath(std::string_view raw) {
    std::string s = TrimCopy(raw);
    for (char& c : s) {
        if (c == '\\') c = '/';
    }
    if (s.empty()) return s;
    const size_t slash = s.find_last_of('/');
    const size_t dot = s.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        const std::string_view tail = std::string_view(s).substr(dot + 1);
        const std::string_view base =
            (slash == std::string::npos) ? std::string_view(s).substr(0, dot)
                                         : std::string_view(s).substr(slash + 1, dot - slash - 1);
        if (EqualsIgnoreCase(tail, base)) {
            s.resize(dot);
        }
    }
    return s;
}

inline const BuiltinIconEntry* FindBuiltinIcon(std::string_view key_or_ue_name) {
    std::string low = ToLowerAscii(TrimCopy(key_or_ue_name));
    if (low == "effect" || low == "vfx") low = "fx";
    for (const auto& entry : kBuiltinIcons) {
        if (low == entry.key || EqualsIgnoreCase(low, entry.ue_name)) {
            return &entry;
        }
    }
    return nullptr;
}

// Canonical UE logical path for a builtin icon key, e.g. "coat" -> "/Game/ModHub/Core/IC_Mod_Coat".
inline std::string ResolveBuiltinIconUePath(std::string_view key_or_ue_name) {
    if (const auto* e = FindBuiltinIcon(key_or_ue_name)) {
        return std::string("/Game/ModHub/Core/") + e->ue_name;
    }
    return {};
}

// External pre-baked DDS filename under SPF/assets/icons/builtin/, e.g. "coat" -> "IC_Mod_Coat.dds".
inline std::string ResolveBuiltinIconFilename(std::string_view key_or_ue_name) {
    if (const auto* e = FindBuiltinIcon(key_or_ue_name)) {
        return std::string(e->ue_name) + ".dds";
    }
    return {};
}

inline ToggleUiStyle ParseToggleUiStyle(std::string_view sv) {
    const std::string s = ToLowerAscii(TrimCopy(sv));
    if (s == "card") return ToggleUiStyle::Card;
    if (s == "switch") return ToggleUiStyle::Switch;
    if (s == "pills") return ToggleUiStyle::Pills;
    return ToggleUiStyle::Auto;
}

inline PhysicsPhase ParsePhysicsPhase(std::string_view sv) {
    const std::string s = ToLowerAscii(TrimCopy(sv));
    if (s == "pre" || s == "pre_ppabp" || s == "pre_cloth") return PhysicsPhase::Pre;
    if (s == "post" || s == "post_ppabp" || s == "post_cloth") return PhysicsPhase::Post;
    if (s == "both") return PhysicsPhase::Both;
    if (s == "replace") return PhysicsPhase::Replace;
    return PhysicsPhase::Auto;
}

inline UiMountMode ParseUiMountMode(std::string_view sv) {
    const std::string s = ToLowerAscii(TrimCopy(sv));
    if (s == "shell") return UiMountMode::Shell;
    if (s == "overlay" || s == "hud" || s == "viewport") return UiMountMode::Overlay;
    if (s == "world_space" || s == "world" || s == "3d") return UiMountMode::WorldSpace;
    return UiMountMode::TabContent;
}

inline UiInputMode ParseUiInputMode(std::string_view sv) {
    const std::string s = ToLowerAscii(TrimCopy(sv));
    if (s == "modal") return UiInputMode::Modal;
    if (s == "cursor") return UiInputMode::Cursor;
    if (s == "passthrough") return UiInputMode::Passthrough;
    return UiInputMode::None;
}

inline AnimPlayMode ParseAnimPlayMode(std::string_view sv) {
    const std::string s = ToLowerAscii(TrimCopy(sv));
    if (s == "layered_bone" || s == "layered") return AnimPlayMode::LayeredBone;
    if (s == "additive") return AnimPlayMode::Additive;
    if (s == "morph_only" || s == "morph") return AnimPlayMode::MorphOnly;
    return AnimPlayMode::Full;
}

inline bool TryParseMeshComponentTarget(std::string_view sv, MeshComponentTarget& out) {
    const std::string s = ToLowerAscii(TrimCopy(sv));
    if (s.empty() || s == "body" || s == "self" || s == "default") {
        out = MeshComponentTarget::Body;
        return true;
    }
    if (s == "face" || s == "head") {
        out = MeshComponentTarget::Face;
        return true;
    }
    if (s == "hair") {
        out = MeshComponentTarget::Hair;
        return true;
    }
    return false;
}

inline const char* MeshComponentTargetName(MeshComponentTarget t) {
    switch (t) {
        case MeshComponentTarget::Body: return "body";
        case MeshComponentTarget::Face: return "face";
        case MeshComponentTarget::Hair: return "hair";
    }
    return "body";
}

inline const char* EventSourceToString(EventSource s) {
    switch (s) {
        case EventSource::Keyboard: return "keyboard";
        case EventSource::Panel: return "panel";
        case EventSource::External: return "external";
        case EventSource::Animation: return "animation";
    }
    return "external";
}

inline const char* EntitySourceToString(EntitySource s) {
    switch (s) {
        case EntitySource::World: return "world";
        case EntitySource::Npc: return "npc";
        case EntitySource::Cutscene: return "cutscene";
        case EntitySource::Ui: return "ui";
        case EntitySource::Unknown: return "unknown";
    }
    return "unknown";
}

// Parse UE FKey / Win32 key names & modifier strings into canonical KeyBindingSpec.
uint32_t ParseVirtualKeyName(std::string_view name);
uint8_t ParseModifierMask(std::string_view mod_str);
std::string FormatKeyBinding(uint32_t vk, uint8_t modifiers);
KeyBindingSpec ParseKeyBinding(std::string_view key_str, std::string_view modifier_str = {});

// Atomic UTF-8 text file write (.tmp + atomic replace; EFF pattern to prevent partial/corrupt saves).
bool WriteTextFileAtomic(const std::string& utf8_path, std::string_view content, std::string* out_error = nullptr);

} // namespace spf
