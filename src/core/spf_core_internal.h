#pragma once

#include "core/spf_ini_parser.h"
#include "core/spf_types.h"

#include <cctype>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

namespace spf::core_internal {

inline bool TryParseDouble(std::string_view sv, double& out) {
    const std::string s = TrimCopy(sv);
    if (s.empty()) return false;
    if (EqualsIgnoreCase(s, "true")) {
        out = 1.0;
        return true;
    }
    if (EqualsIgnoreCase(s, "false")) {
        out = 0.0;
        return true;
    }
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || *end != '\0' || !std::isfinite(v)) return false;
    out = v;
    return true;
}

inline bool TryParseInt(std::string_view sv, int& out) {
    double v = 0.0;
    if (!TryParseDouble(sv, v)) return false;
    const double r = std::round(v);
    if (std::fabs(v - r) > 1e-6) return false;
    if (r < static_cast<double>(INT_MIN) || r > static_cast<double>(INT_MAX)) return false;
    out = static_cast<int>(r);
    return true;
}

inline std::string SlugifyVarName(std::string_view raw) {
    std::string out;
    for (char c : raw) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        } else if (c == '_' || c == '-' || c == ' ') {
            if (!out.empty() && out.back() != '_') out.push_back('_');
        }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (out.empty()) out = "var";
    return out;
}

inline bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) return false;
    return EqualsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

inline std::string StripPrefixIgnoreCase(std::string_view text, std::string_view prefix) {
    if (StartsWithIgnoreCase(text, prefix) && text.size() > prefix.size()) {
        return std::string(text.substr(prefix.size()));
    }
    return std::string(text);
}

inline std::string JoinMultiline(const IniEntry& entry, char sep) {
    if (entry.multiline.empty()) return entry.value;
    std::string out;
    if (!entry.value.empty()) out = entry.value;
    for (const auto& line : entry.multiline) {
        if (!out.empty()) out.push_back(sep);
        out += line;
    }
    return out;
}

inline bool WildcardMatchIgnoreCase(std::string_view text, std::string_view pattern) {
    size_t ti = 0, pi = 0;
    size_t star_pi = std::string_view::npos;
    size_t star_ti = 0;
    while (ti < text.size()) {
        if (pi < pattern.size() &&
            (pattern[pi] == '?' ||
             std::tolower(static_cast<unsigned char>(pattern[pi])) ==
                 std::tolower(static_cast<unsigned char>(text[ti])))) {
            ++ti;
            ++pi;
        } else if (pi < pattern.size() && pattern[pi] == '*') {
            star_pi = pi++;
            star_ti = ti;
        } else if (star_pi != std::string_view::npos) {
            pi = star_pi + 1;
            ti = ++star_ti;
        } else {
            return false;
        }
    }
    while (pi < pattern.size() && pattern[pi] == '*') ++pi;
    return pi == pattern.size();
}

inline bool Utf8ToPathSafe(const std::string& utf8, std::filesystem::path& out_path) {
    if (utf8.empty()) return false;
    try {
        out_path = std::filesystem::u8path(utf8);
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace spf::core_internal
