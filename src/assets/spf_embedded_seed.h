#pragma once

#include <cstdint>
#include <string>

namespace spf {

struct EmbeddedSeedReport {
    uint32_t profile_version = 0;
    uint32_t total_entries = 0;
    uint32_t extracted = 0;
    uint32_t upgraded = 0;
    uint32_t skipped = 0;
    uint32_t failed = 0;
    bool decompressed = false;
    bool fresh_init = false;
    uint64_t elapsed_us = 0;
    std::string error;
};

// Ensures the persistent `_SPF` data root contains all required default configs,
// versioned `game_profile.ini`, pre-baked builtin DDS icons, and first-run default
// logic pack from the compressed seed embedded in SPF.asi.
//
// Fast path (already initialized & up to date): ZERO decompression, ZERO disk writes (<0.1ms).
// Non-destructive rules:
//   - spf.ini / ue54_offsets.ini / builtin DDS icons: extracted ONLY when missing.
//   - game_profile.ini: extracted when missing OR disk profile_version < embedded version
//     (game_profile.user.ini and state.ini are NEVER touched).
//   - logic/SPF_Global_MaterialOverride/mod.ini: extracted ONLY on fresh first-time init
//     (when spf.ini did not yet exist), so deleting it later is respected.
bool EnsureEmbeddedSeedPack(const std::string& data_root_dir, EmbeddedSeedReport* out_report = nullptr);

uint32_t GetEmbeddedSeedProfileVersion();

} // namespace spf
