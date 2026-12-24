#include "assets/spf_iostore_scanner.h"
#include "core/spf_ini_parser.h"
#include "core/spf_mod_program.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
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

void PrintUsage() {
    std::printf(
        "SPF Third-Party Pak -> Native SPF mod.ini Offline Converter (spf_convert)\n"
        "Usage:\n"
        "  spf_convert.exe <mod_dir_or_utoc> [options]\n"
        "  spf_convert.exe --scan-all <AuroraMods_dir>\n"
        "\nOptions:\n"
        "  --out <file>                 Write generated mod.ini to explicit path\n"
        "  --write                      Write mod.ini directly inside <mod_dir>\n"
        "  --force                      Overwrite existing mod.ini when using --write / --out\n"
        "  --id <ModId>                 Override [Mod] id=\n"
        "  --name <DisplayName>         Override [Mod] name=\n"
        "  --no-toggle                  Omit default [ToggleGroupMain] (for live Material Slots editing)\n"
        "  --enable-ppabp               Auto-mount discovered non-bridge physics PPABP as [PhysicsLayer*]\n"
        "  --dissolve <none|direct|flowmap>\n"
        "                               Attach Silver Palace dissolve transition (default: none)\n");
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    if (argc < 2) {
        PrintUsage();
        return 2;
    }

    bool scan_all = false;
    bool write_in_place = false;
    bool force_overwrite = false;
    std::string target_path;
    std::string out_path;
    SpfConvertOptions opts;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = WideArgToUtf8(argv[i]);
        if (arg == "-h" || arg == "--help") {
            PrintUsage();
            return 0;
        } else if (arg == "--scan-all" && i + 1 < argc) {
            scan_all = true;
            target_path = WideArgToUtf8(argv[++i]);
        } else if (arg == "--write") {
            write_in_place = true;
        } else if (arg == "--force") {
            force_overwrite = true;
        } else if (arg == "--no-toggle") {
            opts.emit_default_toggle = false;
        } else if (arg == "--enable-ppabp") {
            opts.enable_discovered_ppabp = true;
        } else if (arg == "--out" && i + 1 < argc) {
            out_path = WideArgToUtf8(argv[++i]);
        } else if (arg == "--id" && i + 1 < argc) {
            opts.mod_id_override = WideArgToUtf8(argv[++i]);
        } else if (arg == "--name" && i + 1 < argc) {
            opts.display_name_override = WideArgToUtf8(argv[++i]);
        } else if (arg == "--dissolve" && i + 1 < argc) {
            opts.dissolve_mode = WideArgToUtf8(argv[++i]);
        } else if (!arg.empty() && arg[0] != '-' && target_path.empty()) {
            target_path = arg;
        } else {
            std::printf("[SPF CONVERT ERROR] Unknown argument: %s\n", arg.c_str());
            return 2;
        }
    }

    if (target_path.empty()) {
        PrintUsage();
        return 2;
    }

    if (scan_all) {
        const auto paks = ScanAuroraModsPurePaks(target_path);
        std::printf("[SPF CONVERT SCAN] Found %zu third-party Pak mod(s) without mod.ini in %s\n",
                    paks.size(), target_path.c_str());
        for (const auto& info : paks) {
            std::printf("  - %-32s meshes=%zu mats=%zu wbp=%zu abp=%zu vfx=%zu\n",
                        info.folder_name.c_str(),
                        info.skeletal_mesh_paths.size(),
                        info.material_asset_paths.size(),
                        info.wbp_class_paths.size(),
                        info.abp_asset_paths.size(),
                        info.niagara_asset_paths.size());
        }
        return 0;
    }

    DiscoveredPakArchiveInfo info;
    if (!InspectModDirectoryOrUtoc(target_path, info)) {
        std::printf("[SPF CONVERT ERROR] No readable UE 5.4 IoStore (.utoc) assets found at: %s\n",
                    target_path.c_str());
        return 1;
    }

    const std::string ini_text = GenerateSpfModIniFromArchive(info, opts);

    // Self-validate generated INI through the official SPF parser & compiler!
    IniDocument doc;
    if (!ParseIniText(ini_text, "generated_mod.ini", doc)) {
        for (const auto& d : doc.diagnostics) {
            std::printf("[SPF CONVERT INTERNAL PARSE ERROR] line %d [%s]: %s\n",
                        d.line, d.section.c_str(), d.message.c_str());
        }
        return 1;
    }
    ModProgram prog;
    if (!CompileModProgramFromIni(doc, info.mod_dir, prog)) {
        for (const auto& d : prog.diagnostics) {
            std::printf("[SPF CONVERT INTERNAL COMPILE ERROR] line %d [%s]: %s\n",
                        d.line, d.section.c_str(), d.message.c_str());
        }
        return 1;
    }

    if (write_in_place && out_path.empty()) {
        std::filesystem::path dir = std::filesystem::u8path(info.mod_dir.empty() ? target_path : info.mod_dir);
        if (std::filesystem::is_regular_file(dir)) dir = dir.parent_path();
        out_path = (dir / L"mod.ini").u8string();
    }

    if (!out_path.empty()) {
        const std::filesystem::path fpath = std::filesystem::u8path(out_path);
        std::error_code ec;
        if (!force_overwrite && std::filesystem::exists(fpath, ec) && !ec) {
            std::printf("[SPF CONVERT ERROR] Refusing to overwrite existing file (pass --force): %s\n",
                        out_path.c_str());
            return 1;
        }
        std::ofstream ofs(fpath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            std::printf("[SPF CONVERT ERROR] Failed to write output file: %s\n", out_path.c_str());
            return 1;
        }
        ofs.write(ini_text.data(), static_cast<std::streamsize>(ini_text.size()));
        ofs.close();
        std::printf(
            "[SPF CONVERT OK] Wrote %s (id=%s meshes=%zu mats=%zu vfx=%zu wbp=%zu abp=%zu, validated=YES)\n",
            out_path.c_str(),
            prog.mod_id.c_str(),
            info.skeletal_mesh_paths.size(),
            info.material_asset_paths.size(),
            info.niagara_asset_paths.size(),
            info.wbp_class_paths.size(),
            info.abp_asset_paths.size());
    } else {
        std::printf("%s", ini_text.c_str());
    }
    return 0;
}
