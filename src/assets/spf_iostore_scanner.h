#pragma once

#include "core/spf_mod_program.h"

#include <cstdint>
#include <string>
#include <vector>

namespace spf {

struct DiscoveredPakArchiveInfo {
    std::string mod_dir;       // Folder path under AuroraMods/<ModDir>
    std::string folder_name;   // Directory basename
    std::string utoc_path;     // Full path to .utoc archive

    // Normalized /Game/... UE paths discovered from the archive DirectoryIndex
    std::vector<std::string> skeletal_mesh_paths;
    std::vector<std::string> static_mesh_paths;
    std::vector<std::string> wbp_class_paths;
    std::vector<std::string> abp_asset_paths;
    std::vector<std::string> material_asset_paths;
    std::vector<std::string> texture_asset_paths;
    std::vector<std::string> niagara_asset_paths;
    std::vector<std::string> anim_asset_paths;

    // Toggle mechanisms & key hints detected statically from Blueprint/ABP/WBP Zen NameMaps inside the archive
    std::vector<std::string> detected_mechanisms;
    std::vector<std::string> detected_key_hints;
};

struct SpfConvertOptions {
    std::string mod_id_override;
    std::string display_name_override;
    std::string author = "Converted by spf_convert";
    std::string dissolve_mode = "none"; // "none" | "direct" | "flowmap"
    bool include_wbp_template = true;
    bool emit_default_toggle = true;
    bool enable_discovered_ppabp = false;
};

// Generate a validated SPF v1 mod.ini scaffold from a discovered third-party IoStore archive.
std::string GenerateSpfModIniFromArchive(
    const DiscoveredPakArchiveInfo& info,
    const SpfConvertOptions& opts = {});

// Inspect and merge all .utoc archives in a single mod directory (or a single .utoc file path).
bool InspectModDirectoryOrUtoc(
    const std::string& path_utf8,
    DiscoveredPakArchiveInfo& out_info);

// Direct UE 5.4 IoStore (.utoc/.ucas) directory index inspector (bounds-checked & exception-safe)
bool InspectIoStoreUtocArchive(
    const std::string& utoc_path_utf8,
    const std::string& mod_dir_utf8,
    const std::string& folder_name_utf8,
    DiscoveredPakArchiveInfo& out_info);

// Returns true if a single folder name matches Aurora's disabled naming convention
// (prefixed with DISABLED_ or suffixed with .disabled, case-insensitive).
bool IsAuroraFolderNameDisabled(std::string_view folder_name);

// Returns true if Aurora Loader has disabled this mod folder (e.g. folder prefixed with DISABLED_ / ending
// in .disabled, OR folder / nested subfolders contain *.pak.disabled / *.utoc.disabled with zero active *.pak files).
// Pure logic-only folders with only mod.ini (no .pak and no .disabled archives) return false (enabled).
bool IsAuroraModFolderDisabled(const std::string& dir_utf8);

// Returns true if an AnimBlueprint asset path belongs to a legacy ModHub toggle bridge (NOT a physics PPABP).
bool IsModHubBridgeAbpPath(std::string_view path);

// Recursively scan mods_dir subdirectories (skipping _*/.*/disabled subtrees) for folders containing .utoc archives and NO mod.ini yet.
std::vector<DiscoveredPakArchiveInfo> ScanAuroraModsPurePaks(const std::string& mods_dir_utf8);

} // namespace spf
