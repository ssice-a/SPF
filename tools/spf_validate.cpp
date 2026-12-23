#include "assets/spf_resource_manager.h"
#include "core/spf_ini_parser.h"
#include "core/spf_input_router.h"
#include "core/spf_mod_program.h"
#include "core/spf_state_store.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

using namespace spf;

namespace {

std::string WideArgToUtf8(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n - 1, nullptr, nullptr);
    return out;
}

class ValidateUploader : public IGpuTextureUploader {
public:
    uint64_t next_id = 1;
    bool UploadRgba8(const DecodedRgbaImage& img, GpuTextureHandle& out_handle) override {
        if (!img.Valid()) return false;
        out_handle.texture_id = next_id++;
        out_handle.width = img.width;
        out_handle.height = img.height;
        return true;
    }
    bool UploadPrebakedDds(const PrebakedDdsTexture& dds, GpuTextureHandle& out_handle) override {
        if (!dds.Valid()) return false;
        out_handle.texture_id = next_id++;
        out_handle.width = dds.width;
        out_handle.height = dds.height;
        return true;
    }
    void ReleaseTexture(const GpuTextureHandle&) override {}
};

int ValidateSingleFile(const std::string& ini_path, const std::string& assets_dir) {
    const std::string mod_dir = std::filesystem::u8path(ini_path).parent_path().u8string();

    IniDocument doc;
    if (!ParseIniFile(ini_path, doc)) {
        for (const auto& d : doc.diagnostics) {
            std::printf("[PARSE ERROR] line %d [%s]: %s\n", d.line, d.section.c_str(), d.message.c_str());
        }
        return 1;
    }

    ModProgram prog;
    if (!CompileModProgramFromIni(doc, mod_dir, prog)) {
        for (const auto& d : prog.diagnostics) {
            std::printf("[COMPILE ERROR] line %d [%s]: %s\n", d.line, d.section.c_str(), d.message.c_str());
        }
        return 1;
    }
    for (const auto& w : prog.warnings) {
        std::printf("[WARN] line %d [%s]: %s\n", w.line, w.section.c_str(), w.message.c_str());
    }

    ValidateUploader uploader;
    SpfResourceManager res;
    res.SetAssetsRootDir(assets_dir);
    res.SetGpuUploader(&uploader);

    int icons_ok = 0;
    int icons_missing = 0;
    for (const auto& g : prog.toggle_groups) {
        if (res.AcquireIcon(g.icon, mod_dir, 1) != nullptr) {
            ++icons_ok;
        } else {
            ++icons_missing;
            std::printf("[ICON MISSING] group=%s icon=%s\n", g.group_id.c_str(), g.icon.c_str());
        }
    }

    SpfStateStore store;
    const auto rep = store.PublishGeneration({prog});
    if (rep.loaded_mods != 1 || rep.failed_mods != 0) {
        std::printf("[STORE ERROR] Failed to publish generation\n");
        return 1;
    }

    std::printf(
        "[SPF VALIDATE OK] id=%s sync=%s targets=%zu groups=%zu morphs=%zu anims=%zu physics=%zu attach=%zu rules=%zu icons_ok=%d icons_missing=%d profiles=%zu interacts=%zu springs=%zu stamps=%zu ui_widgets=%zu warnings=%zu\n",
        prog.mod_id.c_str(),
        prog.sync_channel.empty() ? "-" : prog.sync_channel.c_str(),
        prog.target_mesh_paths.size(),
        prog.toggle_groups.size(),
        prog.morph_bindings.size(),
        prog.animations.size(),
        prog.physics_layers.size(),
        prog.attachments.size(),
        prog.rules.size(),
        icons_ok,
        icons_missing,
        prog.physics_profiles.size(),
        prog.interacts.size(),
        prog.springs.size(),
        prog.stamp_buffers.size(),
        prog.ui_widgets.size(),
        prog.warnings.size());

    res.ReleaseAll();
    return icons_missing == 0 ? 0 : 1;
}

int ValidateDirectoryBatch(const std::filesystem::path& root_dir, const std::string& assets_dir) {
    std::vector<std::filesystem::path> ini_files;
    std::error_code ec;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             root_dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        std::error_code fec;
        if (!entry.is_regular_file(fec) || fec) continue;
        if (EqualsIgnoreCase(entry.path().filename().string(), "mod.ini")) {
            ini_files.push_back(entry.path());
        }
    }
    std::sort(ini_files.begin(), ini_files.end());
    if (ini_files.empty()) {
        std::printf("[SPF VALIDATE DIR] No mod.ini files found under %s\n", root_dir.u8string().c_str());
        return 0;
    }

    ValidateUploader uploader;
    SpfResourceManager res;
    res.SetAssetsRootDir(assets_dir);
    res.SetGpuUploader(&uploader);

    std::vector<ModProgram> progs;
    int parse_or_compile_errors = 0;
    int total_warnings = 0;
    int total_icons_missing = 0;
    for (const auto& p : ini_files) {
        const std::string ini_path = p.u8string();
        const std::string mod_dir = p.parent_path().u8string();
        IniDocument doc;
        if (!ParseIniFile(ini_path, doc)) {
            ++parse_or_compile_errors;
            for (const auto& d : doc.diagnostics) {
                std::printf("[PARSE ERROR] %s:%d [%s]: %s\n", ini_path.c_str(), d.line, d.section.c_str(), d.message.c_str());
            }
            continue;
        }
        ModProgram prog;
        if (!CompileModProgramFromIni(doc, mod_dir, prog)) {
            ++parse_or_compile_errors;
            for (const auto& d : prog.diagnostics) {
                std::printf("[COMPILE ERROR] %s:%d [%s]: %s\n", ini_path.c_str(), d.line, d.section.c_str(), d.message.c_str());
            }
            continue;
        }
        for (const auto& w : prog.warnings) {
            ++total_warnings;
            std::printf("[WARN] %s:%d [%s]: %s\n", ini_path.c_str(), w.line, w.section.c_str(), w.message.c_str());
        }
        for (const auto& g : prog.toggle_groups) {
            if (res.AcquireIcon(g.icon, mod_dir, 1) == nullptr) {
                ++total_icons_missing;
                std::printf("[ICON MISSING] %s group=%s icon=%s\n", prog.mod_id.c_str(), g.group_id.c_str(), g.icon.c_str());
            }
        }
        progs.push_back(std::move(prog));
    }

    SpfStateStore store;
    const auto rep = store.PublishGeneration(std::move(progs));
    for (const auto& e : rep.errors) {
        std::printf("[STORE ERROR] %s\n", e.c_str());
    }
    for (const auto& w : rep.warnings) {
        std::printf("[STORE WARN] %s\n", w.c_str());
    }

    SpfInputRouter router;
    router.SetGlobalConfig(GlobalConfig::Defaults());
    const auto conflicts = router.FindConflicts(store);
    for (const auto& c : conflicts) {
        std::printf("[KEY CONFLICT] [%s] %s/%s <-> %s\n",
                    c.binding.display_name.c_str(), c.mod_id.c_str(),
                    c.label.c_str(), c.conflicts_with.c_str());
    }

    std::printf(
        "[SPF VALIDATE DIR] files=%zu loaded=%d failed=%d warnings=%d icons_missing=%d key_conflicts=%zu\n",
        ini_files.size(), rep.loaded_mods, parse_or_compile_errors + rep.failed_mods,
        total_warnings + static_cast<int>(rep.warnings.size()),
        total_icons_missing, conflicts.size());

    res.ReleaseAll();
    return (parse_or_compile_errors == 0 && rep.failed_mods == 0 && total_icons_missing == 0) ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    if (argc < 2) {
        std::printf("Usage: spf_validate.exe <path/to/mod.ini | mods_dir> [--assets <assets_dir>]\n");
        return 2;
    }
    const std::string target_path = WideArgToUtf8(argv[1]);
    std::string assets_dir = "assets";
    for (int i = 2; i + 1 < argc; ++i) {
        if (WideArgToUtf8(argv[i]) == "--assets") assets_dir = WideArgToUtf8(argv[i + 1]);
    }

    std::error_code ec;
    const std::filesystem::path p = std::filesystem::u8path(target_path);
    if (std::filesystem::is_directory(p, ec) && !ec) {
        return ValidateDirectoryBatch(p, assets_dir);
    }
    return ValidateSingleFile(target_path, assets_dir);
}
