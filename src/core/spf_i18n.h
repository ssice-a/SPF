#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace spf {

struct ModProgram;

// Built-in embedded languages (100% offline inside SPF.asi, zero extra plugins required).
// External community UI packs (_SPF\i18n\ui.<lang>.ini) and glossaries (_SPF\glossary.user.ini)
// can add arbitrary additional language codes (e.g. "es", "fr", "de", "pt", "th") at runtime.
enum class BuiltinLang : uint8_t {
    ZhHans = 0, // "zh"    简体中文
    ZhHant = 1, // "zh-tw" 繁體中文
    En     = 2, // "en"    English
    Ja     = 3, // "ja"    日本語
    Ko     = 4, // "ko"    한국어
    Ru     = 5, // "ru"    Русский
    Count  = 6,
};

struct LocalizedAlts {
    // Canonical lower-case language code (e.g. "zh", "zh-tw", "en", "ja", "ko", "ru", "es") -> text
    std::vector<std::pair<std::string, std::string>> entries;

    void Set(std::string_view lang_code, std::string text);
    const std::string* Find(std::string_view lang_code) const;
    bool empty() const { return entries.empty(); }
};

struct SpfLanguageOption {
    std::string code;        // Canonical code: "zh", "zh-tw", "en", "ja", "ko", "ru", or custom "es"...
    std::string native_name; // Display name: "简体中文", "繁體中文", "English", "日本語", "한국어", "Русский"...
    std::string short_tag;   // Compact header badge: "简中", "繁中", "EN", "日本語", "한국어", "RU"...
    std::string fallback;    // Fallback language code (default "en")
    bool builtin = true;
};

struct ExternalUiLanguagePack {
    SpfLanguageOption meta;
    // Keyed by English UI string (heterogeneous std::less<> allows zero-alloc std::string_view lookup in C++17!)
    std::map<std::string, std::string, std::less<>> ui_strings;
};

// Pre-indexed _SPF\i18n\<mod_id>.<lang>.ini map built once per reload (O(M + F) instead of O(M * F) dir scans!)
struct ExternalModI18nIndex {
    // low_mod_id -> vector of (canonical_lang_code, utf8_file_path)
    std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> by_mod_id;
};

struct ExternalI18nData {
    uint64_t revision = 0;
    std::vector<ExternalUiLanguagePack> ui_packs;
    // Per-target-language direct phrase overrides from _SPF\glossary.user.ini [Override.<lang>]
    // target_lang -> (normalized_source_key -> target_text)
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> direct_overrides;
    // User-added multi-language glossary concepts from _SPF\glossary.user.ini [Glossary]
    // Each concept maps canonical lang_code -> primary target string, plus lookup aliases.
    struct UserConcept {
        std::unordered_map<std::string, std::string> by_lang;
    };
    std::vector<UserConcept> user_concepts;
    std::unordered_map<std::string, size_t> user_term_index; // normalized term -> index into user_concepts
};

// Normalizes user/INI language strings ("auto", "zh-CN", "zh_TW", "jp", "kr", "english", "es", ...).
std::string NormalizeLangCode(std::string_view raw);

// Resolves "auto"/empty via Windows GetUserDefaultUILanguage() to a canonical language code
// ("zh", "zh-tw", "en", "ja", "ko", "ru", or a loaded custom code).
std::string ResolveEffectiveLanguageCode(std::string_view lang_cfg);

// Maps canonical code to built-in enum if applicable (returns BuiltinLang::Count for custom codes).
BuiltinLang TryParseBuiltinLang(std::string_view canonical_code);

// Lists all available languages: 6 built-in languages + any discovered _SPF\i18n\ui.<lang>.ini packs.
std::vector<SpfLanguageOption> ListAvailableLanguages(const ExternalI18nData* ext_snap = nullptr);

// Looks up compact tag ("简中" / "繁中" / "EN" / "日本語" / "한국어" / "RU" / custom) for header pill.
std::string GetLanguageShortTag(std::string_view canonical_code, const ExternalI18nData* ext_snap = nullptr);

// Looks up native name ("简体中文" / "English" / ...) for Settings display.
std::string GetLanguageNativeName(std::string_view canonical_code, const ExternalI18nData* ext_snap = nullptr);

// Thread-safe snapshot management for optional external extensions:
//   - _SPF\i18n\ui.<lang>.ini     (custom UI language packs or built-in UI text overrides)
//   - _SPF\glossary.user.ini      (custom offline mod terminology across any languages)
void ReloadExternalI18nExtensions(const std::string& data_root_dir);
std::shared_ptr<const ExternalI18nData> GetExternalI18nSnapshot();

// Built-in + extensible UI chrome translation.
// Fast-path O(1) for zh/en; lock-free when caller passes a frame-pinned `ext_snap`.
const char* TranslateUiText(
    std::string_view resolved_lang_code,
    const char* zh_text,
    const char* en_text,
    const ExternalI18nData* ext_snap = nullptr);

// Detects dominant script of a mod label: "zh" | "ja" | "ko" | "ru" | "en" | "" (symbols/digits only).
std::string_view DetectTextScript(std::string_view text);

// Bidirectional offline Mod label translator (Tier 1 explicit alts -> Tier 2 glossary + templates +
// strict-confidence composite segmentation -> fallback / original untouched).
std::string ResolveLocalizedModText(
    const std::string& primary,
    const LocalizedAlts* alts,
    std::string_view target_lang_code,
    bool auto_translate,
    const ExternalI18nData* ext_snap = nullptr,
    bool* out_was_auto_translated = nullptr);

// Convenience helper for raw strings without explicit LocalizedAlts (e.g. live observed author presets).
std::string TranslateRawModLabel(
    std::string_view raw_text,
    std::string_view target_lang_code,
    const ExternalI18nData* ext_snap = nullptr,
    bool* out_was_auto_translated = nullptr);

// Pre-scans <data_root_dir>\i18n once per reload batch so ApplyExternalModTranslations is O(1) per mod.
ExternalModI18nIndex BuildExternalModTranslationIndex(const std::string& data_root_dir);

// Tier 1b: Applies optional companion per-mod translation files without editing the author's mod.ini:
//   1) <mod_dir>\lang\<lang>.ini
//   2) <data_root_dir>\i18n\<mod_id>.<lang>.ini
// Fast no-op when neither folder exists.
size_t ApplyExternalModTranslations(
    ModProgram& prog,
    const std::string& data_root_dir,
    const ExternalModI18nIndex* prebuilt_index = nullptr);

// Diagnostic / test helper: verifies every built-in UI translation row preserves exact printf format specifiers.
bool ValidateBuiltinUiFormatSpecifiers(std::string* out_error = nullptr);

} // namespace spf
