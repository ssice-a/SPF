#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace spf {

struct IniDiagnostic {
    int line = 0;
    std::string section;
    std::string message;
};

struct IniEntry {
    int line = 0;
    std::string key;
    std::string value;
    std::vector<std::string> multiline; // Non-empty for indented multiline blocks (do=, code=, meshes=)
};

struct IniSection {
    int line = 0;
    std::string name;
    std::vector<IniEntry> entries;
    std::unordered_map<std::string, size_t> key_index; // lowercase key -> first entry index (O(1) lookup)

    const IniEntry* FindFirst(std::string_view key) const;
    std::string GetString(std::string_view key, std::string_view fallback = {}) const;
    bool GetBool(std::string_view key, bool fallback = false) const;
    int GetInt(std::string_view key, int fallback = 0) const;
    double GetDouble(std::string_view key, double fallback = 0.0) const;
};

struct IniDocument {
    std::string source_path;
    std::vector<IniSection> sections;
    std::unordered_map<std::string, size_t> section_index; // lowercase name -> first section index (O(1) lookup)
    std::vector<IniDiagnostic> diagnostics;

    const IniSection* FindSection(std::string_view name) const;
};

// Parses EFF/SPF INI format:
//   - [Section] headers
//   - ';' and '#' full-line comments
//   - key=value single-line entries
//   - key= followed by indented lines (spaces or tab) as multiline blocks
// Never throws; records syntax issues in IniDocument::diagnostics.
bool ParseIniText(std::string_view text, std::string_view source_path, IniDocument& out_doc);
bool ParseIniFile(const std::string& file_path, IniDocument& out_doc);

} // namespace spf
