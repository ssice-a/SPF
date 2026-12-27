#include "core/spf_config.h"
#include "core/spf_core_internal.h"
#include "core/spf_i18n.h"
#include "core/spf_ini_parser.h"
#include "core/spf_types.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <locale>
#include <sstream>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace spf {
using namespace core_internal;
// ============================================================================
// 1. Key Binding Parsing & Formatting (UE FKey + EFF Short Names -> Win32 VK)
// ============================================================================

namespace {

struct KeyNameRow {
    const char* name;
    uint32_t vk;
    const char* pretty;
};

// Standard Win32 VK values (kept self-contained so spf_core compiles without Windows.h pollution)
constexpr KeyNameRow kKeyTable[] = {
    {"none", 0, "None"},
    {"numpad0", 0x60, "Num 0"}, {"numpadzero", 0x60, "Num 0"}, {"num0", 0x60, "Num 0"},
    {"numpad1", 0x61, "Num 1"}, {"numpadone", 0x61, "Num 1"}, {"num1", 0x61, "Num 1"},
    {"numpad2", 0x62, "Num 2"}, {"numpadtwo", 0x62, "Num 2"}, {"num2", 0x62, "Num 2"},
    {"numpad3", 0x63, "Num 3"}, {"numpadthree", 0x63, "Num 3"}, {"num3", 0x63, "Num 3"},
    {"numpad4", 0x64, "Num 4"}, {"numpadfour", 0x64, "Num 4"}, {"num4", 0x64, "Num 4"},
    {"numpad5", 0x65, "Num 5"}, {"numpadfive", 0x65, "Num 5"}, {"num5", 0x65, "Num 5"},
    {"numpad6", 0x66, "Num 6"}, {"numpadsix", 0x66, "Num 6"}, {"num6", 0x66, "Num 6"},
    {"numpad7", 0x67, "Num 7"}, {"numpadseven", 0x67, "Num 7"}, {"num7", 0x67, "Num 7"},
    {"numpad8", 0x68, "Num 8"}, {"numpadeight", 0x68, "Num 8"}, {"num8", 0x68, "Num 8"},
    {"numpad9", 0x69, "Num 9"}, {"numpadnine", 0x69, "Num 9"}, {"num9", 0x69, "Num 9"},
    {"0", 0x30, "0"}, {"zero", 0x30, "0"},
    {"1", 0x31, "1"}, {"one", 0x31, "1"},
    {"2", 0x32, "2"}, {"two", 0x32, "2"},
    {"3", 0x33, "3"}, {"three", 0x33, "3"},
    {"4", 0x34, "4"}, {"four", 0x34, "4"},
    {"5", 0x35, "5"}, {"five", 0x35, "5"},
    {"6", 0x36, "6"}, {"six", 0x36, "6"},
    {"7", 0x37, "7"}, {"seven", 0x37, "7"},
    {"8", 0x38, "8"}, {"eight", 0x38, "8"},
    {"9", 0x39, "9"}, {"nine", 0x39, "9"},
    {"f1", 0x70, "F1"}, {"f2", 0x71, "F2"}, {"f3", 0x72, "F3"}, {"f4", 0x73, "F4"},
    {"f5", 0x74, "F5"}, {"f6", 0x75, "F6"}, {"f7", 0x76, "F7"}, {"f8", 0x77, "F8"},
    {"f9", 0x78, "F9"}, {"f10", 0x79, "F10"}, {"f11", 0x7A, "F11"}, {"f12", 0x7B, "F12"},
    {"insert", 0x2D, "Ins"}, {"ins", 0x2D, "Ins"},
    {"delete", 0x2E, "Del"}, {"del", 0x2E, "Del"},
    {"home", 0x24, "Home"}, {"end", 0x23, "End"},
    {"pageup", 0x21, "PgUp"}, {"pagedown", 0x22, "PgDn"},
    {"leftbracket", 0xDB, "["}, {"[", 0xDB, "["},
    {"rightbracket", 0xDD, "]"}, {"]", 0xDD, "]"},
    {"semicolon", 0xBA, "Semicolon"}, {";", 0xBA, "Semicolon"},
    {"comma", 0xBC, ","}, {",", 0xBC, ","},
    {"period", 0xBE, "."}, {".", 0xBE, "."},
    {"slash", 0xBF, "/"}, {"/", 0xBF, "/"},
    {"tilde", 0xC0, "`"}, {"`", 0xC0, "`"},
    {"space", 0x20, "Space"}, {"spacebar", 0x20, "Space"},
    {"tab", 0x09, "Tab"}, {"escape", 0x1B, "Esc"}, {"esc", 0x1B, "Esc"},
    {"thumbmousebutton", 0x05, "Mouse4"}, {"xbutton1", 0x05, "Mouse4"}, {"mouse4", 0x05, "Mouse4"},
    {"thumbmousebutton2", 0x06, "Mouse5"}, {"xbutton2", 0x06, "Mouse5"}, {"mouse5", 0x06, "Mouse5"},
};

std::string PrettyVkName(uint32_t vk) {
    if (vk == 0) return {};
    if (vk >= 'A' && vk <= 'Z') {
        return std::string(1, static_cast<char>(vk));
    }
    for (const auto& row : kKeyTable) {
        if (row.vk == vk) return row.pretty;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "VK_%02X", vk);
    return buf;
}

} // namespace


uint32_t ParseVirtualKeyName(std::string_view name) {
    std::string s = ToLowerAscii(TrimCopy(name));
    if (s.empty() || s == "none") return 0;
    // Strip inline modifiers if caller passed "Alt+NumPad1" directly
    const size_t plus = s.find_last_of('+');
    if (plus != std::string::npos) {
        s = TrimCopy(std::string_view(s).substr(plus + 1));
    }
    if (s.size() == 1 && s[0] >= 'a' && s[0] <= 'z') {
        return static_cast<uint32_t>('A' + (s[0] - 'a'));
    }
    for (const auto& row : kKeyTable) {
        if (s == row.name || EqualsIgnoreCase(s, row.pretty)) return row.vk;
    }
    if (StartsWithIgnoreCase(s, "vk_")) {
        char* end = nullptr;
        unsigned long val = std::strtoul(s.c_str() + 3, &end, 16);
        if (end != s.c_str() + 3 && *end == '\0' && val > 0 && val < 256) {
            return static_cast<uint32_t>(val);
        }
    }
    return 0;
}

uint8_t ParseModifierMask(std::string_view mod_str) {
    const std::string s = ToLowerAscii(TrimCopy(mod_str));
    if (s.empty() || s == "none") return kModNone;
    uint8_t mask = kModNone;
    if (s.find("ctrl") != std::string::npos || s.find("control") != std::string::npos) mask |= kModCtrl;
    if (s.find("alt") != std::string::npos) mask |= kModAlt;
    if (s.find("shift") != std::string::npos) mask |= kModShift;
    return mask;
}

std::string FormatKeyBinding(uint32_t vk, uint8_t modifiers) {
    if (vk == 0) return {};
    std::string out;
    if (modifiers & kModCtrl) out += "Ctrl+";
    if (modifiers & kModAlt) out += "Alt+";
    if (modifiers & kModShift) out += "Shift+";
    out += PrettyVkName(vk);
    return out;
}

KeyBindingSpec ParseKeyBinding(std::string_view key_str, std::string_view modifier_str) {
    KeyBindingSpec spec;
    const std::string trimmed = TrimCopy(key_str);
    if (trimmed.empty() || EqualsIgnoreCase(trimmed, "none")) return spec;
    uint8_t mask = ParseModifierMask(modifier_str);
    const size_t plus = trimmed.find_last_of('+');
    if (plus != std::string::npos) {
        mask |= ParseModifierMask(std::string_view(trimmed).substr(0, plus));
    }
    spec.vk = ParseVirtualKeyName(trimmed);
    if (spec.vk != 0) {
        spec.modifiers = mask;
        spec.display_name = FormatKeyBinding(spec.vk, spec.modifiers);
    }
    return spec;
}

// ============================================================================
// 2. INI Parser (Sections + Indented Multiline Blocks)
// ============================================================================

const IniEntry* IniSection::FindFirst(std::string_view key) const {
    if (!key_index.empty()) {
        const auto it = key_index.find(ToLowerAscii(key));
        if (it != key_index.end() && it->second < entries.size()) {
            return &entries[it->second];
        }
        return nullptr;
    }
    for (const auto& e : entries) {
        if (EqualsIgnoreCase(e.key, key)) return &e;
    }
    return nullptr;
}

std::string IniSection::GetString(std::string_view key, std::string_view fallback) const {
    if (const auto* e = FindFirst(key)) {
        return e->multiline.empty() ? e->value : JoinMultiline(*e, '\n');
    }
    return std::string(fallback);
}

bool IniSection::GetBool(std::string_view key, bool fallback) const {
    if (const auto* e = FindFirst(key)) {
        const std::string s = ToLowerAscii(TrimCopy(e->value));
        if (s == "true" || s == "1" || s == "yes" || s == "on") return true;
        if (s == "false" || s == "0" || s == "no" || s == "off") return false;
    }
    return fallback;
}

int IniSection::GetInt(std::string_view key, int fallback) const {
    if (const auto* e = FindFirst(key)) {
        int v = fallback;
        if (TryParseInt(e->value, v)) return v;
    }
    return fallback;
}

double IniSection::GetDouble(std::string_view key, double fallback) const {
    if (const auto* e = FindFirst(key)) {
        double v = fallback;
        if (TryParseDouble(e->value, v)) return v;
    }
    return fallback;
}

const IniSection* IniDocument::FindSection(std::string_view name) const {
    if (!section_index.empty()) {
        const auto it = section_index.find(ToLowerAscii(name));
        if (it != section_index.end() && it->second < sections.size()) {
            return &sections[it->second];
        }
        return nullptr;
    }
    for (const auto& s : sections) {
        if (EqualsIgnoreCase(s.name, name)) return &s;
    }
    return nullptr;
}

bool ParseIniText(std::string_view text, std::string_view source_path, IniDocument& out_doc) {
    out_doc = IniDocument{};
    out_doc.source_path = std::string(source_path);

    // Strip UTF-8 BOM if present
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }

    int line_no = 0;
    size_t pos = 0;
    IniEntry* active_multiline = nullptr;
    size_t active_multiline_indent = 0;

    while (pos <= text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string_view::npos) eol = text.size();
        std::string_view raw_line = text.substr(pos, eol - pos);
        if (!raw_line.empty() && raw_line.back() == '\r') raw_line.remove_suffix(1);
        ++line_no;

        size_t line_indent = 0;
        while (line_indent < raw_line.size() && (raw_line[line_indent] == ' ' || raw_line[line_indent] == '\t')) {
            ++line_indent;
        }
        const bool indented = line_indent > 0;
        const std::string trimmed = TrimCopy(raw_line);
        std::string trimmed_no_comment = trimmed;
        if (!trimmed_no_comment.empty() && trimmed_no_comment[0] == '[') {
            bool in_q = false;
            for (size_t i = 0; i < trimmed_no_comment.size(); ++i) {
                if (trimmed_no_comment[i] == '"') in_q = !in_q;
                else if (!in_q && trimmed_no_comment[i] == ';') {
                    trimmed_no_comment = TrimCopy(std::string_view(trimmed_no_comment).substr(0, i));
                    break;
                }
            }
        }

        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#') {
            // Blank or comment line does not break active multiline unless followed by non-indented line
        } else if (trimmed_no_comment.size() >= 2 &&
                   trimmed_no_comment.front() == '[' && trimmed_no_comment.back() == ']') {
            active_multiline = nullptr;
            active_multiline_indent = 0;
            std::string sec_name = TrimCopy(
                std::string_view(trimmed_no_comment).substr(1, trimmed_no_comment.size() - 2));
            if (sec_name.empty()) {
                out_doc.diagnostics.push_back({line_no, "", "Empty section header []"});
            } else {
                const size_t sec_idx = out_doc.sections.size();
                const std::string low_sec = ToLowerAscii(sec_name);
                out_doc.sections.push_back({line_no, std::move(sec_name), {}, {}});
                out_doc.section_index.emplace(low_sec, sec_idx);
            }
        } else if (indented && active_multiline != nullptr && line_indent > active_multiline_indent) {
            // Strip inline ';' comments outside quotes for multiline code/mesh lists
            std::string clean = trimmed;
            bool in_quote = false;
            for (size_t i = 0; i < clean.size(); ++i) {
                if (clean[i] == '"') in_quote = !in_quote;
                else if (!in_quote && clean[i] == ';') {
                    clean = TrimCopy(std::string_view(clean).substr(0, i));
                    break;
                }
            }
            if (!clean.empty()) {
                active_multiline->multiline.push_back(std::move(clean));
            }
        } else {
            active_multiline = nullptr;
            active_multiline_indent = 0;
            if (out_doc.sections.empty()) {
                out_doc.diagnostics.push_back({line_no, "", "Entry found outside any [Section]"});
            } else {
                const size_t eq = trimmed.find('=');
                if (eq == std::string::npos) {
                    out_doc.diagnostics.push_back({
                        line_no, out_doc.sections.back().name, "Expected 'key=value' entry"});
                } else {
                    std::string k = TrimCopy(std::string_view(trimmed).substr(0, eq));
                    std::string v = TrimCopy(std::string_view(trimmed).substr(eq + 1));
                    // Strip trailing inline ';' comment outside quotes
                    bool in_quote = false;
                    for (size_t i = 0; i < v.size(); ++i) {
                        if (v[i] == '"') in_quote = !in_quote;
                        else if (!in_quote && v[i] == ';') {
                            v = TrimCopy(std::string_view(v).substr(0, i));
                            break;
                        }
                    }
                    IniEntry entry;
                    entry.line = line_no;
                    const std::string low_k = ToLowerAscii(k);
                    entry.key = std::move(k);
                    entry.value = std::move(v);
                    auto& sec = out_doc.sections.back();
                    const size_t eidx = sec.entries.size();
                    sec.entries.push_back(std::move(entry));
                    sec.key_index.emplace(low_k, eidx);
                    if (sec.entries.back().value.empty()) {
                        active_multiline = &sec.entries.back();
                        active_multiline_indent = line_indent;
                    }
                }
            }
        }

        if (eol == text.size()) break;
        pos = eol + 1;
    }

    return out_doc.diagnostics.empty();
}


bool WriteTextFileAtomic(const std::string& utf8_path, std::string_view content, std::string* out_error) {
    if (utf8_path.empty()) {
        if (out_error) *out_error = "Empty output path";
        return false;
    }
    std::filesystem::path target;
    std::filesystem::path tmp;
    static std::atomic<uint64_t> s_tmp_seq{0};
    const uint64_t seq = s_tmp_seq.fetch_add(1, std::memory_order_relaxed) + 1;
#ifdef _WIN32
    const std::string tmp_suffix = "." + std::to_string(GetCurrentProcessId()) + "." +
                                   std::to_string(GetCurrentThreadId()) + "." + std::to_string(seq) + ".tmp";
#else
    const std::string tmp_suffix = "." + std::to_string(seq) + ".tmp";
#endif
    if (!Utf8ToPathSafe(utf8_path, target) || !Utf8ToPathSafe(utf8_path + tmp_suffix, tmp)) {
        if (out_error) *out_error = "Invalid UTF-8 output path";
        return false;
    }
    std::error_code ec;
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
    }
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            if (out_error) *out_error = "Failed to open temp file for atomic write: " + utf8_path;
            return false;
        }
        if (!content.empty()) {
            ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        }
        ofs.flush();
        if (!ofs.good()) {
            if (out_error) *out_error = "Failed to flush temp file: " + utf8_path;
            return false;
        }
    }
    ec.clear();
#ifdef _WIN32
    // True Windows atomic replace: NEVER delete target before rename (prevents data loss on crash/AV lock).
    bool replaced = false;
    DWORD last_err = 0;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            replaced = true;
            break;
        }
        last_err = GetLastError();
        if (last_err == ERROR_SHARING_VIOLATION || last_err == ERROR_ACCESS_DENIED || last_err == ERROR_LOCK_VIOLATION) {
            Sleep(static_cast<DWORD>(4 * (attempt + 1)));
            continue;
        }
        break;
    }
    if (!replaced) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
        if (out_error) {
            *out_error = "Atomic replace failed for: " + utf8_path + " (win32=" + std::to_string(last_err) + ")";
        }
        return false;
    }
#else
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
        if (out_error) *out_error = "Atomic replace failed for: " + utf8_path;
        return false;
    }
#endif
    return true;
}

bool ParseIniFile(const std::string& file_path, IniDocument& out_doc) {
    std::filesystem::path p;
    if (!Utf8ToPathSafe(file_path, p)) {
        out_doc = IniDocument{};
        out_doc.source_path = file_path;
        out_doc.diagnostics.push_back({0, "", "Invalid UTF-8 INI path: " + file_path});
        return false;
    }
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) {
        out_doc = IniDocument{};
        out_doc.source_path = file_path;
        out_doc.diagnostics.push_back({0, "", "Failed to open INI file: " + file_path});
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return ParseIniText(oss.str(), file_path, out_doc);
}

// ============================================================================
// 4. Global Config (spf.ini)
// ============================================================================

bool ResolveIsEnglishLanguage(std::string_view lang_cfg) {
    const std::string resolved = ResolveEffectiveLanguageCode(lang_cfg);
    return resolved != "zh" && resolved != "zh-tw";
}

GlobalConfig GlobalConfig::Defaults() {
    GlobalConfig c;
    c.toggle_panel_key = ParseKeyBinding("Insert");
    c.force_asi_panel_key = ParseKeyBinding("Ctrl+Insert");
    c.reload_controls_key = ParseKeyBinding("F10");
    c.toggle_global_pause_key = ParseKeyBinding("F11");
    return c;
}

bool LoadGlobalConfig(const std::string& ini_path, GlobalConfig& out_cfg, std::string* out_error) {
    out_cfg = GlobalConfig::Defaults();
    IniDocument doc;
    const bool clean_parse = ParseIniFile(ini_path, doc);
    if (!clean_parse) {
        if (out_error && !doc.diagnostics.empty()) *out_error = doc.diagnostics.front().message;
        // Only fail outright when the file could not be read or contained zero valid sections;
        // a stray syntax error on one line must NOT discard all remaining user settings!
        if (doc.sections.empty()) return false;
    }
    if (const auto* s = doc.FindSection("Hotkeys")) {
        auto read_hotkey = [&](const char* key_name, KeyBindingSpec& dst, bool allow_unbind) {
            const auto* e = s->FindFirst(key_name);
            if (!e) return;
            const std::string raw = TrimCopy(e->value);
            if (EqualsIgnoreCase(raw, "none")) {
                if (allow_unbind) dst = KeyBindingSpec{};
                return;
            }
            const KeyBindingSpec parsed = ParseKeyBinding(raw);
            if (parsed.IsBound()) {
                dst = parsed;
            }
        };
        read_hotkey("toggle_panel", out_cfg.toggle_panel_key, false);
        read_hotkey("force_asi_panel", out_cfg.force_asi_panel_key, true);
        read_hotkey("reload_controls", out_cfg.reload_controls_key, true);
        read_hotkey("toggle_global_pause", out_cfg.toggle_global_pause_key, true);
        out_cfg.swallow_reload_key = s->GetBool("swallow_reload_key", out_cfg.swallow_reload_key);
        const std::string pol = ToLowerAscii(TrimCopy(s->GetString("hotkey_conflict_policy", out_cfg.hotkey_conflict_policy)));
        if (pol == "world_first" || pol == "all_active") out_cfg.hotkey_conflict_policy = pol;
    }
    if (const auto* s = doc.FindSection("Paths")) {
        auto strip_wrapping_quotes = [](std::string_view raw) -> std::string {
            std::string s = TrimCopy(raw);
            if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front()) {
                // Only strip outer quotes when they wrap the ENTIRE string (not `"A" | "B"`!)
                if (s.find(s.front(), 1) == s.size() - 1) {
                    s = TrimCopy(std::string_view(s).substr(1, s.size() - 2));
                }
            }
            return s;
        };
        auto read_multi_path = [&](const char* key, const std::string& fallback) -> std::string {
            const auto* e = s->FindFirst(key);
            if (!e) return fallback;
            std::string val = strip_wrapping_quotes(e->value);
            if (!e->multiline.empty()) {
                for (const auto& ml : e->multiline) {
                    const std::string t = strip_wrapping_quotes(ml);
                    if (t.empty()) continue;
                    if (!val.empty()) val += "|";
                    val += t;
                }
            }
            return val;
        };
        out_cfg.mods_dir = read_multi_path("mods_dir", out_cfg.mods_dir);
        out_cfg.extra_mods_dirs = read_multi_path("extra_mods_dirs", out_cfg.extra_mods_dirs);
        out_cfg.assets_dir = s->GetString("assets_dir", out_cfg.assets_dir);
        out_cfg.state_file = s->GetString("state_file", out_cfg.state_file);
        out_cfg.ue_offsets_file = s->GetString("ue_offsets_file", out_cfg.ue_offsets_file);
        out_cfg.game_profile_file = s->GetString("game_profile_file", out_cfg.game_profile_file);
        out_cfg.log_file = s->GetString("log_file", out_cfg.log_file);
    }
    if (const auto* s = doc.FindSection("UI")) {
        out_cfg.theme = s->GetString("theme", out_cfg.theme);
        const std::string lang = NormalizeLangCode(s->GetString("language", out_cfg.language));
        if (!lang.empty()) out_cfg.language = lang;
        out_cfg.auto_translate_mod_labels = s->GetBool("auto_translate_mod_labels", out_cfg.auto_translate_mod_labels);
        const std::string fe = ToLowerAscii(TrimCopy(s->GetString("ui_frontend", out_cfg.ui_frontend)));
        if (fe == "asi" || fe == "umg_shell" || fe == "auto") out_cfg.ui_frontend = fe;
        out_cfg.active_shell = s->GetString("active_shell", out_cfg.active_shell);
        out_cfg.ui_scale = static_cast<float>(std::clamp(s->GetDouble("ui_scale", out_cfg.ui_scale), 0.5, 2.5));
        out_cfg.background_opacity = static_cast<float>(std::clamp(s->GetDouble("background_opacity", out_cfg.background_opacity), 0.25, 1.0));
        out_cfg.font_path = s->GetString("font_path", out_cfg.font_path);
        out_cfg.font_size = static_cast<float>(std::clamp(s->GetDouble("font_size", out_cfg.font_size), 10.0, 32.0));
        out_cfg.sync_ui_preview_with_world = s->GetBool("sync_ui_preview_with_world", out_cfg.sync_ui_preview_with_world);
        out_cfg.show_entity_badges = s->GetBool("show_entity_badges", out_cfg.show_entity_badges);
        out_cfg.show_header_quick_controls = s->GetBool("show_header_quick_controls", out_cfg.show_header_quick_controls);
        out_cfg.show_footer_bar = s->GetBool("show_footer_bar", out_cfg.show_footer_bar);
    }
    if (const auto* s = doc.FindSection("Runtime")) {
        out_cfg.material_mods_only = s->GetBool("material_mods_only", out_cfg.material_mods_only);
        out_cfg.auto_hot_reload = s->GetBool("auto_hot_reload", out_cfg.auto_hot_reload);
        out_cfg.enable_zero_flicker_guard = s->GetBool("enable_zero_flicker_guard", out_cfg.enable_zero_flicker_guard);
        out_cfg.reset_physics_on_teleport = s->GetBool("reset_physics_on_teleport", out_cfg.reset_physics_on_teleport);
        out_cfg.disable_camera_fade = s->GetBool("disable_camera_fade", out_cfg.disable_camera_fade);
        out_cfg.hide_uid = s->GetBool("hide_uid", out_cfg.hide_uid);
        out_cfg.log_level = s->GetString("log_level", out_cfg.log_level);
    }
    return true;
}

bool SaveGlobalConfig(const std::string& ini_path, const GlobalConfig& cfg, std::string* out_error) {
    std::ostringstream ofs;
    ofs.imbue(std::locale::classic());
    ofs << "; SPF (Silver Palace Framework) Global Settings\n\n";
    ofs << "[Hotkeys]\n";
    ofs << "toggle_panel=" << cfg.toggle_panel_key.display_name << "\n";
    ofs << "force_asi_panel=" << cfg.force_asi_panel_key.display_name << "\n";
    ofs << "reload_controls=" << cfg.reload_controls_key.display_name << "\n";
    ofs << "toggle_global_pause=" << cfg.toggle_global_pause_key.display_name << "\n";
    ofs << "swallow_reload_key=" << (cfg.swallow_reload_key ? "true" : "false") << "\n";
    ofs << "hotkey_conflict_policy=" << cfg.hotkey_conflict_policy << "\n\n";
    ofs << "[Paths]\n";
    auto write_path_val = [&](const std::string& val) {
        bool has_unquoted_semi = false;
        bool in_q = false;
        for (char ch : val) {
            if (ch == '"') in_q = !in_q;
            else if (!in_q && ch == ';') {
                has_unquoted_semi = true;
                break;
            }
        }
        if (has_unquoted_semi) {
            // Normalize unquoted ';' multi-paths to canonical '|' so ParseIniText never treats ';' as a comment
            // and individually quoted items are never mangled.
            std::string norm;
            norm.reserve(val.size());
            bool q = false;
            for (char ch : val) {
                if (ch == '"') {
                    q = !q;
                    norm.push_back(ch);
                } else if (!q && ch == ';') {
                    norm.push_back('|');
                } else {
                    norm.push_back(ch);
                }
            }
            ofs << norm;
        } else {
            ofs << val;
        }
    };
    ofs << "mods_dir=";
    write_path_val(cfg.mods_dir);
    ofs << "\n";
    ofs << "extra_mods_dirs=";
    write_path_val(cfg.extra_mods_dirs);
    ofs << "\n";
    ofs << "assets_dir=" << cfg.assets_dir << "\n";
    ofs << "state_file=" << cfg.state_file << "\n";
    ofs << "ue_offsets_file=" << cfg.ue_offsets_file << "\n";
    ofs << "game_profile_file=" << cfg.game_profile_file << "\n";
    ofs << "log_file=" << cfg.log_file << "\n\n";
    ofs << "[UI]\n";
    ofs << "theme=" << cfg.theme << "\n";
    ofs << "language=" << NormalizeLangCode(cfg.language) << "\n";
    ofs << "auto_translate_mod_labels=" << (cfg.auto_translate_mod_labels ? "true" : "false") << "\n";
    ofs << "ui_frontend=" << cfg.ui_frontend << "\n";
    ofs << "active_shell=" << cfg.active_shell << "\n";
    ofs << "ui_scale=" << cfg.ui_scale << "\n";
    ofs << "background_opacity=" << cfg.background_opacity << "\n";
    ofs << "font_path=" << cfg.font_path << "\n";
    ofs << "font_size=" << cfg.font_size << "\n";
    ofs << "sync_ui_preview_with_world=" << (cfg.sync_ui_preview_with_world ? "true" : "false") << "\n";
    ofs << "show_entity_badges=" << (cfg.show_entity_badges ? "true" : "false") << "\n";
    ofs << "show_header_quick_controls=" << (cfg.show_header_quick_controls ? "true" : "false") << "\n";
    ofs << "show_footer_bar=" << (cfg.show_footer_bar ? "true" : "false") << "\n\n";
    ofs << "[Runtime]\n";
    ofs << "material_mods_only=" << (cfg.material_mods_only ? "true" : "false") << "\n";
    ofs << "auto_hot_reload=" << (cfg.auto_hot_reload ? "true" : "false") << "\n";
    ofs << "enable_zero_flicker_guard=" << (cfg.enable_zero_flicker_guard ? "true" : "false") << "\n";
    ofs << "reset_physics_on_teleport=" << (cfg.reset_physics_on_teleport ? "true" : "false") << "\n";
    ofs << "disable_camera_fade=" << (cfg.disable_camera_fade ? "true" : "false") << "\n";
    ofs << "hide_uid=" << (cfg.hide_uid ? "true" : "false") << "\n";
    ofs << "log_level=" << cfg.log_level << "\n";
    return WriteTextFileAtomic(ini_path, ofs.str(), out_error);
}

AntiFadeProfileConfig AntiFadeProfileConfig::Defaults() {
    AntiFadeProfileConfig cfg;
    cfg.ignore_dither_system = "SPCameraGameSystem";
    cfg.ignore_dither_func = "SetIgnoreDither";
    cfg.ignore_dither_reason = 4; // ECameraIgnoreDitherReason::CameraDebugger = 4
    cfg.field_rules = {
        {"SPRoleManagerSystem", "RoleManagerConfig", "", "DitherTriggerDistanceMin", 0.0f},
        {"SPRoleManagerSystem", "RoleManagerConfig", "", "DitherTriggerDistanceMax", 0.0f},
        {"SPRoleManagerSystem", "RoleManagerConfig", "", "DitherTriggerDistanceDynamicRatio", 0.0f},
        {"SPRoleManagerSystem", "RoleManagerConfig", "CameraDitherRadiusWSConfig", "DitherRadiusWSDefaultCoefficient", 0.0f},
        {"NPCFlowManager", "NPCFlowConfig", "", "CameraAroundCheckRadius", 0.0f},
        {"NPCFlowManager", "NPCFlowConfig", "", "CameraHideCheckRadius", 0.0f},
        {"NPCFlowManager", "NPCFlowConfig", "", "CameraHideFadeRatio", 1.0f},
        {"NPCFlowManager", "NPCFlowConfig", "", "CollisionFadeRadius", 0.0f},
        {"NPCFlowManager", "NPCFlowConfig", "", "HorseCollisionFadeRadius", 0.0f},
        {"NPCFlowManager", "NPCFlowConfig", "", "CollisionFadeRatio", 1.0f},
        {"NPCFlowManager", "NPCFlowConfig", "", "StopedNPCFadeDelay", 1000000.0f},
        {"NPCCrowdManager", "CrowdConfig", "", "CameraHideFadeRatio", 1.0f},
        {"NPCCrowdManager", "CrowdConfig", "", "CameraHideFadeTimeDelay", 1000000.0f},
        {"ScenarioPlayerManager", "ScenarioConfig", "DPlayerCollisionData", "CollisionFadeRadius", 0.0f},
        {"ScenarioPlayerManager", "ScenarioConfig", "DPlayerCollisionData", "HorseCollisionFadeRadius", 0.0f},
        {"ScenarioPlayerManager", "ScenarioConfig", "DPlayerCollisionData", "Opacity", 1.0f},
    };
    cfg.cvars = {
        {"r.DitherByCamera", "0", "1"},
        {"r.DitherByCamera.TriggerDistance", "0", "400"},
    };
    cfg.mpc_scalars = {
        {"/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather", "CameraDitherRadiusWS", 0.0f, 100.0f},
        {"/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather_Local", "DitherByCameraDistance", 0.0f, 200.0f},
        {"/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Weather_Local", "CameraDitherRange", 0.0f, 0.9f},
        {"/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Character", "Opacity Sphere Num", 0.0f, 0.0f},
        {"/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Character", "Opacity Sphere Radius", 0.0f, 30.0f},
        {"/Game/MasterMaterial/MaterialConfig/Parameter/MPC_Character", "Opacity Sphere Value", 1.0f, 0.0f},
    };
    return cfg;
}

HideUidProfileConfig HideUidProfileConfig::Defaults() {
    HideUidProfileConfig cfg;
    cfg.widget_rules = {
        {"UMG_Common_BottomPlayerInfo_C", "Txt_UIDDesc", 1u},
        {"UMG_Common_BottomPlayerInfo_C", "Txt_UIDContent", 1u},
        {"UMG_Common_BottomPlayerInfo_C", "Img_Line", 1u},
        {"UMG_Profile_PlayerUID_C", "Text_UID", 1u},
        {"UMG_PhotoUI_Share_Content_C", "SPTextBlock_UID", 1u},
    };
    return cfg;
}

namespace {

bool ParseProfileUint32(std::string_view sv, uint32_t& out) {
    const std::string s = TrimCopy(sv);
    if (s.empty()) return false;
    try {
        size_t pos = 0;
        const unsigned long val = std::stoul(s, &pos, 0);
        if (pos != s.size()) return false;
        out = static_cast<uint32_t>(val);
        return true;
    } catch (...) {
        return false;
    }
}

void ApplyGameProfileDocument(const IniDocument& doc, GameProfileConfig& profile, bool is_overlay) {
    if (const auto* m = doc.FindSection("Meta")) {
        const int pv = m->GetInt("profile_version", profile.profile_version);
        if (pv > 0) profile.profile_version = pv;
    }
    if (const auto* s = doc.FindSection("CharacterNames")) {
        for (const auto& e : s->entries) {
            const std::string key = ToLowerAscii(TrimCopy(e.key));
            const std::string val = TrimCopy(e.value);
            if (key.empty() || val.empty()) continue;
            bool replaced = false;
            for (auto& existing : profile.character_names) {
                if (existing.first == key) {
                    existing.second = val;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) profile.character_names.emplace_back(key, val);
        }
    }
    if (const auto* s = doc.FindSection("MaterialDefaults")) {
        if (s->FindFirst("translucent_parents")) {
            std::vector<std::string> tp;
            for (const auto& tok : SplitTrimmed(s->GetString("translucent_parents"), ',')) {
                const std::string norm = NormalizeUePath(tok);
                if (!norm.empty()) tp.push_back(norm);
            }
            if (!tp.empty() || !is_overlay) profile.translucent_parents = std::move(tp);
        }
        if (s->FindFirst("opacity_param")) {
            const std::string v = TrimCopy(s->GetString("opacity_param"));
            if (!v.empty() || !is_overlay) profile.opacity_param = v;
        }
        if (s->FindFirst("opacity_masked_param")) {
            const std::string v = TrimCopy(s->GetString("opacity_masked_param"));
            if (!v.empty() || !is_overlay) profile.opacity_masked_param = v;
        }
        if (s->FindFirst("translucent_reset_scalars")) {
            std::vector<std::pair<std::string, float>> rs;
            for (const auto& tok : SplitTrimmed(s->GetString("translucent_reset_scalars"), ',')) {
                const size_t colon = tok.find(':');
                if (colon != std::string::npos) {
                    const std::string pname = TrimCopy(std::string_view(tok).substr(0, colon));
                    double v = 0.0;
                    if (!pname.empty() && TryParseDouble(std::string_view(tok).substr(colon + 1), v)) {
                        rs.emplace_back(pname, static_cast<float>(v));
                    }
                }
            }
            if (!rs.empty() || !is_overlay) profile.translucent_reset_scalars = std::move(rs);
        }
        if (s->FindFirst("morph_usage_bit")) {
            uint32_t bit = 0;
            if (ParseProfileUint32(s->GetString("morph_usage_bit"), bit)) {
                profile.morph_usage_bit_override = bit;
            }
        }
        // Backward compatibility with v1 game_profile.ini dissolve keys inside [MaterialDefaults]
        if (s->FindFirst("dissolve_direct_parent")) {
            const std::string v = NormalizeUePath(TrimCopy(s->GetString("dissolve_direct_parent")));
            if (!v.empty()) profile.dissolve_direct_parent = v;
        }
        if (s->FindFirst("dissolve_flowmap_parent")) {
            const std::string v = NormalizeUePath(TrimCopy(s->GetString("dissolve_flowmap_parent")));
            if (!v.empty()) profile.dissolve_flowmap_parent = v;
        }
    }
    if (const auto* s = doc.FindSection("TransitionDefaults")) {
        auto read_opt = [&](const char* k, std::string& dst, bool norm_path) {
            if (!s->FindFirst(k)) return;
            std::string v = TrimCopy(s->GetString(k));
            if (norm_path) v = NormalizeUePath(v);
            if (!v.empty() || !is_overlay) dst = std::move(v);
        };
        read_opt("dissolve_direct_parent", profile.dissolve_direct_parent, true);
        read_opt("dissolve_direct_progress", profile.dissolve_direct_progress, false);
        read_opt("dissolve_direct_edge_color", profile.dissolve_direct_edge_color, false);
        read_opt("dissolve_flowmap_parent", profile.dissolve_flowmap_parent, true);
        read_opt("dissolve_flowmap_progress", profile.dissolve_flowmap_progress, false);
        read_opt("dissolve_flowmap_edge_color", profile.dissolve_flowmap_edge_color, false);
    }
    if (const auto* s = doc.FindSection("AntiFade")) {
        auto& af = profile.anti_fade;
        if (s->FindFirst("ignore_dither_system")) af.ignore_dither_system = TrimCopy(s->GetString("ignore_dither_system"));
        if (s->FindFirst("ignore_dither_func")) af.ignore_dither_func = TrimCopy(s->GetString("ignore_dither_func"));
        if (s->FindFirst("ignore_dither_reason")) af.ignore_dither_reason = s->GetInt("ignore_dither_reason", static_cast<int>(af.ignore_dither_reason));

        std::vector<AntiFadeFieldRule> repl_fields, add_fields;
        std::vector<AntiFadeCvarRule> repl_cvars, add_cvars;
        std::vector<AntiFadeMpcRule> repl_mpcs, add_mpcs;
        bool has_field_repl = false, has_cvar_repl = false, has_mpc_repl = false;

        auto split_pipe_preserve_empty = [](std::string_view sv) {
            std::vector<std::string> parts;
            size_t start = 0;
            while (true) {
                const size_t p = sv.find('|', start);
                if (p == std::string_view::npos) {
                    parts.push_back(TrimCopy(sv.substr(start)));
                    break;
                }
                parts.push_back(TrimCopy(sv.substr(start, p - start)));
                start = p + 1;
            }
            return parts;
        };

        for (const auto& e : s->entries) {
            const std::string k = ToLowerAscii(TrimCopy(e.key));
            if (StartsWithIgnoreCase(k, "field.")) {
                const bool is_add = StartsWithIgnoreCase(k, "field.add.");
                if (!is_add) has_field_repl = true;
                const auto p = split_pipe_preserve_empty(e.value);
                double tv = 0.0;
                if (p.size() >= 5 && !p[0].empty() && !p[1].empty() && !p[3].empty() && TryParseDouble(p[4], tv)) {
                    AntiFadeFieldRule r{p[0], p[1], p[2], p[3], static_cast<float>(tv)};
                    (is_add ? add_fields : repl_fields).push_back(std::move(r));
                }
            } else if (StartsWithIgnoreCase(k, "cvar.")) {
                const bool is_add = StartsWithIgnoreCase(k, "cvar.add.");
                if (!is_add) has_cvar_repl = true;
                const auto p = split_pipe_preserve_empty(e.value);
                if (p.size() >= 3 && !p[0].empty() && !p[1].empty() && !p[2].empty()) {
                    AntiFadeCvarRule r{p[0], p[1], p[2]};
                    (is_add ? add_cvars : repl_cvars).push_back(std::move(r));
                }
            } else if (StartsWithIgnoreCase(k, "mpc.")) {
                const bool is_add = StartsWithIgnoreCase(k, "mpc.add.");
                if (!is_add) has_mpc_repl = true;
                const auto p = split_pipe_preserve_empty(e.value);
                double dv = 0.0, rv = 0.0;
                if (p.size() >= 4 && !p[0].empty() && !p[1].empty() &&
                    TryParseDouble(p[2], dv) && TryParseDouble(p[3], rv)) {
                    AntiFadeMpcRule r{NormalizeUePath(p[0]), p[1], static_cast<float>(dv), static_cast<float>(rv)};
                    (is_add ? add_mpcs : repl_mpcs).push_back(std::move(r));
                }
            }
        }
        if (has_field_repl) af.field_rules = std::move(repl_fields);
        for (auto& r : add_fields) af.field_rules.push_back(std::move(r));
        if (has_cvar_repl) af.cvars = std::move(repl_cvars);
        for (auto& r : add_cvars) af.cvars.push_back(std::move(r));
        if (has_mpc_repl) af.mpc_scalars = std::move(repl_mpcs);
        for (auto& r : add_mpcs) af.mpc_scalars.push_back(std::move(r));
    }
    if (const auto* s = doc.FindSection("HideUid")) {
        auto& hu = profile.hide_uid;
        std::vector<HideUidWidgetRule> repl_rules, add_rules;
        bool has_repl = false;

        auto split_pipe_preserve_empty = [](std::string_view sv) {
            std::vector<std::string> parts;
            size_t start = 0;
            while (true) {
                const size_t p = sv.find('|', start);
                if (p == std::string_view::npos) {
                    parts.push_back(TrimCopy(sv.substr(start)));
                    break;
                }
                parts.push_back(TrimCopy(sv.substr(start, p - start)));
                start = p + 1;
            }
            return parts;
        };

        auto parse_vis = [](std::string_view sv) -> uint8_t {
            const std::string low = ToLowerAscii(TrimCopy(sv));
            if (low == "hidden" || low == "2") return 2u;
            return 1u; // Collapsed (default)
        };

        for (const auto& e : s->entries) {
            const std::string k = ToLowerAscii(TrimCopy(e.key));
            if (!StartsWithIgnoreCase(k, "widget.")) continue;
            const bool is_add = StartsWithIgnoreCase(k, "widget.add.");
            if (!is_add) has_repl = true;
            const auto p = split_pipe_preserve_empty(e.value);
            if (p.empty() || p[0].empty()) continue;
            HideUidWidgetRule rule;
            rule.widget_class = p[0];
            if (p.size() >= 2) rule.child_widget = p[1];
            if (p.size() >= 3) rule.hidden_visibility = parse_vis(p[2]);
            (is_add ? add_rules : repl_rules).push_back(std::move(rule));
        }
        if (has_repl) hu.widget_rules = std::move(repl_rules);
        for (auto& r : add_rules) hu.widget_rules.push_back(std::move(r));
    }
}

} // namespace

std::string ComputeUserGameProfilePath(const std::string& base_ini_path) {
    if (base_ini_path.empty()) return {};
    const size_t dot = base_ini_path.rfind('.');
    const size_t slash = base_ini_path.find_last_of("\\/");
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        return base_ini_path.substr(0, dot) + ".user" + base_ini_path.substr(dot);
    }
    return base_ini_path + ".user.ini";
}

bool LoadGameProfileConfig(const std::string& ini_path, GameProfileConfig& out_profile, std::string* out_error) {
    out_profile = GameProfileConfig{};
    IniDocument doc;
    if (!ParseIniFile(ini_path, doc)) {
        if (out_error && !doc.diagnostics.empty()) *out_error = doc.diagnostics.front().message;
        return false;
    }
    ApplyGameProfileDocument(doc, out_profile, false);
    return true;
}

bool LoadGameProfileWithUserOverlay(
    const std::string& base_ini_path,
    GameProfileConfig& out_profile,
    std::string* out_error,
    bool* out_loaded_user) {
    if (out_loaded_user) *out_loaded_user = false;
    const bool base_ok = LoadGameProfileConfig(base_ini_path, out_profile, out_error);
    const std::string user_path = ComputeUserGameProfilePath(base_ini_path);
    if (!user_path.empty()) {
        std::filesystem::path user_fs_path;
        std::error_code ec;
        if (Utf8ToPathSafe(user_path, user_fs_path) &&
            std::filesystem::is_regular_file(user_fs_path, ec) && !ec) {
            IniDocument udoc;
            if (ParseIniFile(user_path, udoc)) {
                ApplyGameProfileDocument(udoc, out_profile, true);
                if (out_loaded_user) *out_loaded_user = true;
                return true;
            }
        }
    }
    return base_ok;
}

namespace {

std::string FormatIniFloatCompact(float v) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss.precision(3);
    oss << static_cast<double>(std::isfinite(v) ? v : 0.0f);
    return oss.str();
}

std::string JoinIntSlots(const std::vector<int>& slots) {
    std::string out;
    for (size_t i = 0; i < slots.size(); ++i) {
        if (i > 0) out += ", ";
        out += std::to_string(slots[i]);
    }
    return out;
}

std::string MakeSafeProfileSlug(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '_') out.push_back(static_cast<char>(c));
        else if (c == '-' || c == ' ' || c == '.') out.push_back('_');
    }
    if (out.empty()) out = "CustomMesh";
    return out;
}

} // namespace

std::string SerializeCustomMeshProfileIni(
    const CustomMeshProfileDraft& draft,
    const std::string& default_translucent_parent,
    const std::string& default_opacity_param) {
    const std::string norm_asset = NormalizeUePath(draft.asset_path);
    const std::string short_nm = !draft.short_name.empty() ? draft.short_name : [&]() {
        const size_t sl = norm_asset.find_last_of('/');
        return (sl == std::string::npos) ? norm_asset : norm_asset.substr(sl + 1);
    }();
    const std::string slug = MakeSafeProfileSlug(short_nm);
    const std::string mod_id = !draft.mod_id.empty() ? draft.mod_id : ("SPF_Profile_" + slug);
    const std::string disp_name = !draft.display_name.empty() ? draft.display_name : (short_nm + " · 自定义槽位");
    std::string disp_name_en = draft.display_name_en;
    if (disp_name_en.empty()) {
        if (draft.display_name.empty()) {
            disp_name_en = short_nm + " · Custom Slots";
        } else {
            static constexpr std::string_view kZhSlotCtrl = " · 槽位控制";
            static constexpr std::string_view kZhCustomSlot = " · 自定义槽位";
            if (disp_name.size() > kZhSlotCtrl.size() &&
                disp_name.compare(disp_name.size() - kZhSlotCtrl.size(), kZhSlotCtrl.size(), kZhSlotCtrl) == 0) {
                disp_name_en = disp_name.substr(0, disp_name.size() - kZhSlotCtrl.size()) + " · Slot Controls";
            } else if (disp_name.size() > kZhCustomSlot.size() &&
                       disp_name.compare(disp_name.size() - kZhCustomSlot.size(), kZhCustomSlot.size(), kZhCustomSlot) == 0) {
                disp_name_en = disp_name.substr(0, disp_name.size() - kZhCustomSlot.size()) + " · Custom Slots";
            }
        }
    }

    // Track which slots are owned by dynamic ToggleGroups so static baseline sections never clash with them.
    std::unordered_map<int, bool> grp_managed_vis;
    std::unordered_map<int, bool> grp_managed_op;
    for (const auto& pr : draft.presets) {
        for (int s : pr.hidden_slots) grp_managed_vis[s] = true;
        for (const auto& op : pr.opacities) grp_managed_op[op.slot_index] = true;
    }
    for (const auto& g : draft.slot_groups) {
        if (!g.toggle_opacity) {
            for (int s : g.slots) grp_managed_vis[s] = true;
        } else {
            for (int s : g.slots) grp_managed_op[s] = true;
        }
    }

    std::vector<std::string> all_meshes;
    std::vector<std::string> all_names;
    auto push_mesh = [&](const std::string& raw_p, const std::string& explicit_short) {
        const std::string np = NormalizeUePath(raw_p);
        if (np.empty()) return;
        for (const auto& ex : all_meshes) {
            if (EqualsIgnoreCase(ex, np)) return;
        }
        all_meshes.push_back(np);
        std::string sn = explicit_short;
        if (sn.empty()) {
            const size_t sl = np.find_last_of('/');
            sn = (sl == std::string::npos) ? np : np.substr(sl + 1);
        }
        if (!sn.empty()) {
            bool dup = false;
            for (const auto& en : all_names) {
                if (EqualsIgnoreCase(en, sn)) { dup = true; break; }
            }
            if (!dup) all_names.push_back(sn);
        }
    };
    push_mesh(norm_asset, short_nm);
    for (const auto& ep : draft.extra_asset_paths) push_mesh(ep, {});

    std::ostringstream oss;
    const std::string author = !draft.author.empty() ? draft.author : "User";
    oss << "; Auto-saved by SPF Slot & Preset Studio (standard SPF mod.ini v1)\n"
        << "; Edit freely and press F10 to hot-reload.\n\n"
        << "[Mod]\n"
        << "format=1\n"
        << "id=" << mod_id << "\n"
        << "name=" << disp_name << "\n";
    if (!disp_name_en.empty() && disp_name_en != disp_name) {
        oss << "name.en=" << disp_name_en << "\n";
    }
    oss << "author=" << author << "\n"
        << "version=1.0.0\n"
        << "type=mod\n"
        << "icon=clothes\n\n"
        << "[TargetMain]\n"
        << "meshes=";
    for (size_t i = 0; i < all_meshes.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << all_meshes[i];
    }
    oss << "\n";
    if (!all_names.empty()) {
        oss << "mesh_names=";
        for (size_t i = 0; i < all_names.size(); ++i) {
            if (i > 0) oss << ", ";
            oss << all_names[i];
        }
        oss << "\n";
    }

    // 1) Baseline persistent hidden slots (not controlled by any ToggleGroup)
    std::vector<int> baseline_hidden;
    for (const auto& [slot_idx, vis] : draft.baseline_visibility) {
        if (!vis && slot_idx >= 0 && grp_managed_vis.find(slot_idx) == grp_managed_vis.end()) {
            baseline_hidden.push_back(slot_idx);
        }
    }
    std::sort(baseline_hidden.begin(), baseline_hidden.end());
    if (!baseline_hidden.empty()) {
        oss << "\n[SectionBaselineHidden]\n"
            << "sections=" << JoinIntSlots(baseline_hidden) << "\n"
            << "visible=0\n";
    }

    // 2) Baseline persistent material slot opacity / scalars / vectors
    std::vector<int> sorted_mat_slots;
    sorted_mat_slots.reserve(draft.baseline_material.size());
    for (const auto& [s, _] : draft.baseline_material) sorted_mat_slots.push_back(s);
    std::sort(sorted_mat_slots.begin(), sorted_mat_slots.end());
    for (int slot_idx : sorted_mat_slots) {
        const auto& ed = draft.baseline_material.at(slot_idx);
        const bool emit_op = ed.has_opacity && (grp_managed_op.find(slot_idx) == grp_managed_op.end());
        if (!emit_op && ed.scalars.empty() && ed.vectors.empty()) continue;
        oss << "\n[MaterialOverrideSlot" << slot_idx << "]\n"
            << "slot=" << slot_idx << "\n";
        if (emit_op) {
            oss << "opacity=" << FormatIniFloatCompact(ed.opacity) << "\n"
                << "opacity_mode=" << (ed.translucent_mode ? "translucent" : "masked") << "\n";
            if (!default_translucent_parent.empty()) {
                oss << "translucent_parent=" << default_translucent_parent << "\n";
            }
            if (!default_opacity_param.empty()) {
                oss << "opacity_param=" << default_opacity_param << "\n";
            }
        }
        std::vector<std::string> sc_keys;
        sc_keys.reserve(ed.scalars.size());
        for (const auto& [k, _] : ed.scalars) sc_keys.push_back(k);
        std::sort(sc_keys.begin(), sc_keys.end());
        for (const auto& pn : sc_keys) {
            oss << "scalar." << pn << "=" << FormatIniFloatCompact(ed.scalars.at(pn)) << "\n";
        }
        std::vector<std::string> vc_keys;
        vc_keys.reserve(ed.vectors.size());
        for (const auto& [k, _] : ed.vectors) vc_keys.push_back(k);
        std::sort(vc_keys.begin(), vc_keys.end());
        for (const auto& pn : vc_keys) {
            const auto& rgba = ed.vectors.at(pn);
            oss << "vector." << pn << "="
                << FormatIniFloatCompact(rgba[0]) << ", "
                << FormatIniFloatCompact(rgba[1]) << ", "
                << FormatIniFloatCompact(rgba[2]) << ", "
                << FormatIniFloatCompact(rgba[3]) << "\n";
        }
    }

    // 3) Outfit Presets ToggleGroup (merges captured third-party author presets + user snapshots)
    if (!draft.presets.empty()) {
        std::vector<CustomSlotPresetEntry> emit_presets = draft.presets;
        if (emit_presets.size() == 1u &&
            (!emit_presets[0].hidden_slots.empty() || !emit_presets[0].opacities.empty())) {
            CustomSlotPresetEntry def_all;
            def_all.label = "全部显示";
            emit_presets.insert(emit_presets.begin(), std::move(def_all));
        }
        std::vector<int> preset_managed;
        for (const auto& pr : emit_presets) {
            for (int s : pr.hidden_slots) {
                if (std::find(preset_managed.begin(), preset_managed.end(), s) == preset_managed.end()) {
                    preset_managed.push_back(s);
                }
            }
        }
        std::sort(preset_managed.begin(), preset_managed.end());

        oss << "\n[ToggleGroupPresets]\n"
            << "id=presets\n"
            << "label=外观预设\n"
            << "label.en=Appearance Presets\n"
            << "icon=clothes\n"
            << "key=" << (draft.preset_cycle_key.IsBound() ? draft.preset_cycle_key.display_name : "None") << "\n"
            << "default=0\n";
        if (!preset_managed.empty()) {
            oss << "managed=" << JoinIntSlots(preset_managed) << "\n";
        }
        auto derive_preset_en_label = [](const std::string& raw, size_t idx) -> std::string {
            if (raw.empty()) return "Preset " + std::to_string(idx);
            if (raw == "全部显示") return "Show All";
            static constexpr std::string_view kZhPreset = "预设 ";
            if (raw.rfind(kZhPreset.data(), 0) == 0) {
                return "Preset " + raw.substr(kZhPreset.size());
            }
            static constexpr std::string_view kZhAuthor = "作者预设 ";
            if (raw.rfind(kZhAuthor.data(), 0) == 0) {
                std::string tail = raw.substr(kZhAuthor.size());
                static constexpr std::string_view kZhHide = "(隐藏 ";
                const size_t hp = tail.find(kZhHide);
                if (hp != std::string::npos) {
                    tail.replace(hp, kZhHide.size(), "(Hide ");
                }
                return "Author Preset " + tail;
            }
            return {};
        };
        for (size_t si = 0; si < emit_presets.size(); ++si) {
            const auto& pr = emit_presets[si];
            const std::string lbl = pr.label.empty() ? ("预设 " + std::to_string(si)) : pr.label;
            oss << "state." << si << ".label=" << lbl << "\n";
            const std::string lbl_en = derive_preset_en_label(pr.label, si);
            if (!lbl_en.empty() && lbl_en != lbl) {
                oss << "state." << si << ".label.en=" << lbl_en << "\n";
            }
            if (!pr.hidden_slots.empty()) {
                std::vector<int> hs = pr.hidden_slots;
                std::sort(hs.begin(), hs.end());
                hs.erase(std::unique(hs.begin(), hs.end()), hs.end());
                oss << "state." << si << ".hide=" << JoinIntSlots(hs) << "\n";
            }
            if (!pr.opacities.empty()) {
                oss << "state." << si << ".opacity=";
                for (size_t oi = 0; oi < pr.opacities.size(); ++oi) {
                    if (oi > 0) oss << ", ";
                    const auto& op = pr.opacities[oi];
                    oss << op.slot_index << ":" << FormatIniFloatCompact(op.opacity)
                        << ":" << (op.translucent_mode ? "translucent" : "masked");
                }
                oss << "\n";
            }
        }
    }

    // 4) User-defined Custom Slot Groups (each with its own recorded hotkey!)
    for (size_t gi = 0; gi < draft.slot_groups.size(); ++gi) {
        const auto& g = draft.slot_groups[gi];
        if (g.slots.empty()) continue;
        std::vector<int> sorted_s = g.slots;
        std::sort(sorted_s.begin(), sorted_s.end());
        sorted_s.erase(std::unique(sorted_s.begin(), sorted_s.end()), sorted_s.end());

        const std::string gid = !g.id.empty() ? MakeSafeProfileSlug(g.id) : ("slotgrp_" + std::to_string(gi));
        const std::string glbl = !g.label.empty() ? g.label : ("槽位组 " + std::to_string(gi + 1));
        std::string glbl_en;
        if (g.label.empty()) {
            glbl_en = "Slot Group " + std::to_string(gi + 1);
        } else {
            static constexpr std::string_view kZhGrp = "槽位组 ";
            if (g.label.rfind(kZhGrp.data(), 0) == 0) {
                glbl_en = "Slot Group " + g.label.substr(kZhGrp.size());
            }
        }
        oss << "\n[ToggleGroupSlotGrp" << gi << "]\n"
            << "id=" << gid << "\n"
            << "label=" << glbl << "\n";
        if (!glbl_en.empty() && glbl_en != glbl) {
            oss << "label.en=" << glbl_en << "\n";
        }
        oss << "icon=clothes\n"
            << "key=" << (g.hotkey.IsBound() ? g.hotkey.display_name : "None") << "\n"
            << "default=0\n";
        if (!g.toggle_opacity) {
            oss << "managed=" << JoinIntSlots(sorted_s) << "\n"
                << "state.0.label=显示\n"
                << "state.0.label.en=Show\n"
                << "state.1.label=隐藏\n"
                << "state.1.label.en=Hide\n"
                << "state.1.hide=" << JoinIntSlots(sorted_s) << "\n";
        } else {
            const int pct = static_cast<int>(std::round(std::clamp(g.target_opacity, 0.0f, 1.0f) * 100.0f));
            oss << "state.0.label=不透明\n"
                << "state.0.label.en=Opaque\n"
                << "state.1.label=透明 " << pct << "%\n"
                << "state.1.label.en=Opacity " << pct << "%\n"
                << "state.1.opacity=";
            for (size_t si = 0; si < sorted_s.size(); ++si) {
                if (si > 0) oss << ", ";
                oss << sorted_s[si] << ":" << FormatIniFloatCompact(std::clamp(g.target_opacity, 0.0f, 1.0f))
                    << ":" << (g.translucent_mode ? "translucent" : "masked");
            }
            oss << "\n";
        }
    }

    // 5) Optional author third-party UMG panel mount
    if (!draft.author_wbp_path.empty()) {
        oss << "\n[UIWidgetAuthor]\n"
            << "widget=" << NormalizeUePath(draft.author_wbp_path) << "\n"
            << "mode=overlay\n"
            << "key=None\n"
            << "input=cursor\n";
    }

    // 6) Preserved [PhysicsLayer*] PPABP unlocks (for imported third-party Paks with physics PPABP)
    for (size_t pi = 0; pi < draft.physics_layers.size() && pi < 8u; ++pi) {
        const auto& pl = draft.physics_layers[pi];
        if (pl.ppabp_path.empty()) continue;
        oss << "\n[PhysicsLayer" << pi << "]\n"
            << "ppabp=" << pl.ppabp_path << "\n"
            << "phase=auto\n";
        if (pl.allow_when_disabled) {
            oss << "allow_when_disabled=true\n";
        }
    }

    return oss.str();
}

bool LoadCustomMeshProfileFromIni(const std::string& ini_path, CustomMeshProfileDraft& out_draft) {
    out_draft = CustomMeshProfileDraft{};
    IniDocument doc;
    if (!ParseIniFile(ini_path, doc)) return false;

    if (const auto* s = doc.FindSection("Mod")) {
        out_draft.mod_id = TrimCopy(s->GetString("id"));
        out_draft.display_name = TrimCopy(s->GetString("name"));
        out_draft.display_name_en = TrimCopy(s->GetString("name.en"));
        out_draft.author = TrimCopy(s->GetString("author"));
    }
    if (const auto* s = doc.FindSection("TargetMain")) {
        const auto ms = SplitTrimmed(s->GetString("meshes"), ',');
        if (!ms.empty()) out_draft.asset_path = NormalizeUePath(ms.front());
        for (size_t i = 1; i < ms.size(); ++i) {
            const std::string np = NormalizeUePath(ms[i]);
            if (!np.empty()) out_draft.extra_asset_paths.push_back(np);
        }
        const auto mns = SplitTrimmed(s->GetString("mesh_names"), ',');
        if (!mns.empty()) out_draft.short_name = mns.front();
    }

    auto parse_opacity_list = [](std::string_view raw) -> std::vector<CustomSlotOpacitySpec> {
        std::vector<CustomSlotOpacitySpec> out;
        for (const auto& tok : SplitTrimmed(raw, ',')) {
            const size_t c1 = tok.find(':');
            if (c1 == std::string::npos) continue;
            int slot = 0;
            if (!TryParseInt(std::string_view(tok).substr(0, c1), slot) || slot < 0) continue;
            const size_t c2 = tok.find(':', c1 + 1);
            const std::string_view val_sv = (c2 == std::string::npos)
                ? std::string_view(tok).substr(c1 + 1)
                : std::string_view(tok).substr(c1 + 1, c2 - c1 - 1);
            double op_v = 1.0;
            if (!TryParseDouble(val_sv, op_v)) continue;
            bool trans = true;
            if (c2 != std::string::npos) {
                const std::string m = ToLowerAscii(TrimCopy(std::string_view(tok).substr(c2 + 1)));
                if (m == "masked" || m == "inplace" || m == "in_place") trans = false;
            }
            out.push_back({slot, static_cast<float>(std::clamp(op_v, 0.0, 1.0)), trans});
        }
        return out;
    };

    for (const auto& sec : doc.sections) {
        if (EqualsIgnoreCase(sec.name, "SectionBaselineHidden")) {
            for (const auto& tok : SplitTrimmed(sec.GetString("sections"), ',')) {
                int sidx = -1;
                if (TryParseInt(tok, sidx) && sidx >= 0) {
                    out_draft.baseline_visibility[sidx] = false;
                }
            }
        } else if (StartsWithIgnoreCase(sec.name, "MaterialOverride")) {
            const int slot = sec.GetInt("slot", -1);
            if (slot < 0) continue;
            auto& ed = out_draft.baseline_material[slot];
            if (const auto* op_e = sec.FindFirst("opacity")) {
                double ov = 1.0;
                if (TryParseDouble(op_e->value, ov)) {
                    ed.has_opacity = true;
                    ed.opacity = static_cast<float>(std::clamp(ov, 0.0, 1.0));
                    const std::string mode = ToLowerAscii(TrimCopy(sec.GetString("opacity_mode", "translucent")));
                    ed.translucent_mode = (mode != "masked" && mode != "inplace" && mode != "in_place");
                }
            }
            for (const auto& e : sec.entries) {
                if (StartsWithIgnoreCase(e.key, "scalar.")) {
                    double v = 0.0;
                    if (TryParseDouble(e.value, v)) {
                        ed.scalars[e.key.substr(7)] = static_cast<float>(v);
                    }
                } else if (StartsWithIgnoreCase(e.key, "vector.")) {
                    const auto parts = SplitTrimmed(e.value, ',');
                    if (parts.size() >= 3) {
                        std::array<float, 4> rgba{1.f, 1.f, 1.f, 1.f};
                        double d = 0.0;
                        if (TryParseDouble(parts[0], d)) rgba[0] = static_cast<float>(d);
                        if (TryParseDouble(parts[1], d)) rgba[1] = static_cast<float>(d);
                        if (TryParseDouble(parts[2], d)) rgba[2] = static_cast<float>(d);
                        if (parts.size() >= 4 && TryParseDouble(parts[3], d)) rgba[3] = static_cast<float>(d);
                        ed.vectors[e.key.substr(7)] = rgba;
                    }
                }
            }
        } else if (EqualsIgnoreCase(sec.name, "ToggleGroupPresets")) {
            out_draft.preset_cycle_key = ParseKeyBinding(sec.GetString("key", "None"), sec.GetString("modifier", "None"));
            int max_si = -1;
            for (const auto& e : sec.entries) {
                if (StartsWithIgnoreCase(e.key, "state.")) {
                    const size_t dot2 = e.key.find('.', 6);
                    int si = -1;
                    if (dot2 != std::string::npos && TryParseInt(std::string_view(e.key).substr(6, dot2 - 6), si) &&
                        si >= 0 && si < 64) {
                        max_si = std::max(max_si, si);
                    }
                }
            }
            for (int si = 0; si <= max_si; ++si) {
                const std::string pref = "state." + std::to_string(si) + ".";
                CustomSlotPresetEntry pr;
                pr.label = sec.GetString(pref + "label", "预设 " + std::to_string(si));
                for (const auto& tok : SplitTrimmed(sec.GetString(pref + "hide"), ',')) {
                    int sidx = -1;
                    if (TryParseInt(tok, sidx) && sidx >= 0) pr.hidden_slots.push_back(sidx);
                }
                pr.opacities = parse_opacity_list(sec.GetString(pref + "opacity"));
                out_draft.presets.push_back(std::move(pr));
            }
        } else if (StartsWithIgnoreCase(sec.name, "ToggleGroupSlotGrp")) {
            CustomSlotGroupEntry g;
            g.id = sec.GetString("id", sec.name);
            g.label = sec.GetString("label", g.id);
            g.hotkey = ParseKeyBinding(sec.GetString("key", "None"), sec.GetString("modifier", "None"));
            const auto ops = parse_opacity_list(sec.GetString("state.1.opacity"));
            if (!ops.empty()) {
                g.toggle_opacity = true;
                g.target_opacity = ops.front().opacity;
                g.translucent_mode = ops.front().translucent_mode;
                for (const auto& op : ops) g.slots.push_back(op.slot_index);
            } else {
                g.toggle_opacity = false;
                for (const auto& tok : SplitTrimmed(sec.GetString("managed"), ',')) {
                    int sidx = -1;
                    if (TryParseInt(tok, sidx) && sidx >= 0) g.slots.push_back(sidx);
                }
            }
            if (!g.slots.empty()) out_draft.slot_groups.push_back(std::move(g));
        } else if (EqualsIgnoreCase(sec.name, "UIWidgetAuthor")) {
            out_draft.author_wbp_path = NormalizeUePath(sec.GetString("widget"));
        } else if (StartsWithIgnoreCase(sec.name, "PhysicsLayer") || StartsWithIgnoreCase(sec.name, "Physics")) {
            const std::string pp = TrimCopy(sec.GetString("ppabp"));
            if (!pp.empty()) {
                out_draft.physics_layers.push_back({pp, sec.GetBool("allow_when_disabled", false)});
            }
        }
    }
    return !out_draft.asset_path.empty();
}

} // namespace spf
