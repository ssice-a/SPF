#include "core/spf_log.h"
#include "ue/spf_ue_anim_chain.h"
#include "ue/spf_ue_runtime.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <unordered_set>

namespace spf {

namespace {

struct ScopedUsAccum {
    uint64_t& dst;
    std::chrono::steady_clock::time_point t0;
    explicit ScopedUsAccum(uint64_t& target) noexcept
        : dst(target), t0(std::chrono::steady_clock::now()) {}
    ~ScopedUsAccum() noexcept {
        dst += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t0)
                .count());
    }
    ScopedUsAccum(const ScopedUsAccum&) = delete;
    ScopedUsAccum& operator=(const ScopedUsAccum&) = delete;
};

bool WildcardSegmentMatchIgnoreCase(std::string_view text, std::string_view pattern) {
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

// Zero-allocation stack path splitter + O(S*P) iterative DP glob matcher (immune to ** backtracking).
constexpr size_t kMaxInlinePathSegs = 64;

size_t SplitPathSegmentsInline(
    std::string_view path,
    std::array<std::string_view, kMaxInlinePathSegs>& out_segs) {
    size_t count = 0;
    size_t i = 0;
    while (i < path.size() && count < kMaxInlinePathSegs) {
        while (i < path.size() && (path[i] == '/' || path[i] == '\\')) ++i;
        const size_t start = i;
        while (i < path.size() && path[i] != '/' && path[i] != '\\') ++i;
        if (i > start) out_segs[count++] = path.substr(start, i - start);
    }
    return count;
}

bool MatchBonePathGlob(std::string_view bone_path, std::string_view pattern) {
    std::array<std::string_view, kMaxInlinePathSegs> p_segs{};
    std::array<std::string_view, kMaxInlinePathSegs> g_segs{};
    const size_t p_len = SplitPathSegmentsInline(bone_path, p_segs);
    const size_t g_len = SplitPathSegmentsInline(pattern, g_segs);
    if (p_len == 0 || g_len == 0) return false;
    if (g_len == 1 && g_segs[0] != "**") {
        return WildcardSegmentMatchIgnoreCase(p_segs[p_len - 1], g_segs[0]);
    }
    std::array<uint8_t, kMaxInlinePathSegs + 1> prev{};
    std::array<uint8_t, kMaxInlinePathSegs + 1> curr{};
    prev[0] = 1;
    for (size_t gi = 0; gi < g_len; ++gi) {
        const std::string_view g = g_segs[gi];
        if (g == "**") {
            curr[0] = prev[0];
            for (size_t pi = 1; pi <= p_len; ++pi) {
                curr[pi] = static_cast<uint8_t>(prev[pi] | curr[pi - 1]);
            }
        } else {
            curr[0] = 0;
            for (size_t pi = 1; pi <= p_len; ++pi) {
                curr[pi] = (prev[pi - 1] && WildcardSegmentMatchIgnoreCase(p_segs[pi - 1], g)) ? 1u : 0u;
            }
        }
        std::memcpy(prev.data(), curr.data(), p_len + 1);
    }
    return prev[p_len] != 0;
}

std::string ExtractLeafBoneName(std::string_view bone_path) {
    const size_t slash = bone_path.find_last_of("/\\");
    return std::string((slash == std::string_view::npos) ? bone_path : bone_path.substr(slash + 1));
}

std::string ExtractParentBoneName(std::string_view bone_path) {
    const size_t slash = bone_path.find_last_of("/\\");
    if (slash == std::string_view::npos || slash == 0) return {};
    const std::string_view prefix = bone_path.substr(0, slash);
    const size_t prev_slash = prefix.find_last_of("/\\");
    return std::string((prev_slash == std::string_view::npos) ? prefix : prefix.substr(prev_slash + 1));
}

} // namespace

// Match bone path against positive & negative (!pattern) glob list.
bool MatchBonePatternList(std::string_view bpath, const std::vector<std::string>& patterns) {
    bool has_pos = false;
    bool pos_hit = false;
    for (const auto& raw : patterns) {
        if (raw.empty()) continue;
        if (raw[0] == '!') {
            const std::string_view neg = std::string_view(raw).substr(1);
            if (!neg.empty() && MatchBonePathGlob(bpath, neg)) return false;
        } else {
            has_pos = true;
            if (!pos_hit && MatchBonePathGlob(bpath, raw)) pos_hit = true;
        }
    }
    return has_pos ? pos_hit : false;
}

namespace {

// Match arbitrary UE path/name against optional positive & negative (!pattern) wildcard list.
// Empty pattern list matches everything.
bool MatchWildcardPatternList(
    const std::vector<std::string_view>& candidates,
    const std::vector<std::string>& patterns) {
    if (patterns.empty()) return true;
    bool has_pos = false;
    bool pos_hit = false;
    for (const auto& raw : patterns) {
        if (raw.empty()) continue;
        const bool is_neg = (raw[0] == '!');
        const std::string_view pat = is_neg ? std::string_view(raw).substr(1) : std::string_view(raw);
        if (pat.empty()) continue;
        bool hit = false;
        for (const auto& c : candidates) {
            if (!c.empty() && WildcardSegmentMatchIgnoreCase(c, pat)) {
                hit = true;
                break;
            }
        }
        if (is_neg) {
            if (hit) return false;
        } else {
            has_pos = true;
            if (hit) pos_hit = true;
        }
    }
    return has_pos ? pos_hit : true;
}

} // namespace

// ============================================================================
// 1. SpfUeAnimChain (Author Secondary PPABP + UE-Native Global Physics Bridge)
// ============================================================================

bool SpfUeAnimChain::SyncComponentLayers(
    const UeRegisteredComponent& reg,
    const ModProgram& prog,
    const SectionAppearanceState& app_state) {
    if (reg.is_poseable_mesh || !backend_) return false;

    if (prog.physics_layers.empty()) {
        auto dit = desired_layers_by_mod_.find(reg.component);
        if (dit == desired_layers_by_mod_.end() || dit->second.find(prog.mod_id) == dit->second.end()) {
            return false; // Mod has no physics layers: NEVER disturb another stacked mod's PPABP!
        }
        dit->second.erase(prog.mod_id);
        if (dit->second.empty()) desired_layers_by_mod_.erase(dit);
        return ReconcileComponentLayers(reg);
    }

    std::vector<DesiredLayer> mine;
    mine.reserve(prog.physics_layers.size());
    for (const auto& decl : prog.physics_layers) {
        auto enabled = app_state.physics_enabled.find(decl.id);
        if (decl.ppabp_path.empty() || (enabled != app_state.physics_enabled.end() && !enabled->second)) continue;
        DesiredLayer dl;
        dl.owner_mod_id = prog.mod_id;
        dl.layer_id = decl.id;
        dl.ppabp_path = decl.ppabp_path;
        dl.link_tag = decl.link_tag;
        dl.priority = decl.priority;
        dl.phase = decl.phase == PhysicsPhase::Auto ? PhysicsPhase::Post : decl.phase;
        dl.allow_when_disabled = decl.allow_when_disabled;
        dl.reset_on_teleport = decl.reset_on_teleport;
        mine.push_back(std::move(dl));
    }

    if (mine.empty()) {
        if (auto dit = desired_layers_by_mod_.find(reg.component); dit != desired_layers_by_mod_.end()) {
            dit->second.erase(prog.mod_id);
            if (dit->second.empty()) desired_layers_by_mod_.erase(dit);
        }
    } else {
        desired_layers_by_mod_[reg.component][prog.mod_id] = std::move(mine);
    }
    return ReconcileComponentLayers(reg);
}

void SpfUeAnimChain::PruneUnmatchedModLayers(const UeRegisteredComponent& reg) {
    auto dit = desired_layers_by_mod_.find(reg.component);
    if (dit == desired_layers_by_mod_.end()) return;
    bool pruned = false;
    for (auto mit = dit->second.begin(); mit != dit->second.end(); ) {
        if (!reg.HasMod(mit->first)) {
            mit = dit->second.erase(mit);
            pruned = true;
        } else {
            ++mit;
        }
    }
    if (dit->second.empty()) desired_layers_by_mod_.erase(dit);
    if (pruned) ReconcileComponentLayers(reg);
}

bool SpfUeAnimChain::ReconcileComponentLayers(const UeRegisteredComponent& reg) {
    if (reg.is_poseable_mesh || !backend_) return false;

    const DesiredLayer* best_primary = nullptr;
    bool force_primary = false;
    std::vector<std::pair<std::string, const DesiredLayer*>> best_addons; // (lower_tag, winner)

    auto consider_layers = [&](const std::vector<DesiredLayer>& list) {
        for (const auto& dl : list) {
            if (dl.link_tag.empty()) {
                if (!best_primary || dl.priority >= best_primary->priority) {
                    best_primary = &dl;
                }
                force_primary |= dl.allow_when_disabled;
            } else {
                const std::string low_tag = ToLowerAscii(dl.link_tag);
                auto it = std::find_if(best_addons.begin(), best_addons.end(),
                                       [&](const auto& kv) { return kv.first == low_tag; });
                if (it == best_addons.end()) {
                    best_addons.emplace_back(low_tag, &dl);
                } else if (dl.priority >= it->second->priority) {
                    it->second = &dl;
                }
            }
        }
    };

    if (const auto dit = desired_layers_by_mod_.find(reg.component); dit != desired_layers_by_mod_.end()) {
        if (!reg.matched_mod_ids.empty()) {
            for (const auto& mid : reg.matched_mod_ids) {
                if (const auto mit = dit->second.find(mid); mit != dit->second.end()) {
                    consider_layers(mit->second);
                }
            }
        } else {
            for (const auto& [_, list] : dit->second) {
                consider_layers(list);
            }
        }
    }

    auto cit = chains_.find(reg.component);
    if (!best_primary && best_addons.empty()) {
        if (cit == chains_.end()) return false;
        const bool had_force = std::any_of(cit->second.begin(), cit->second.end(), [](const ChainSlot& s) {
            return s.link_tag.empty() && s.allow_when_disabled;
        });
        for (const auto& s : cit->second) {
            if (!s.link_tag.empty() && s.enabled) {
                backend_->UnlinkPostProcessAnimGraphByTag(reg.component, s.link_tag);
            }
        }
        for (const auto& s : cit->second) {
            if (s.link_tag.empty() && s.anim_instance != 0) {
                backend_->DestroySecondaryAnimInstance(reg.component, s.anim_instance);
            }
        }
        chains_.erase(cit);
        if (had_force && !forced_ppabp_comps_.count(reg.component)) {
            backend_->RestoreDisablePostProcessBlueprint(reg.component);
        }
        pending_author_layer_retry_.erase(reg.component);
        author_layer_retry_counts_.erase(reg.component);
        if (native_physics_.count(reg.component) == 0) {
            last_ppabp_ptr_.erase(reg.component);
        }
        return true;
    }

    auto& slots = chains_[reg.component];
    bool layer_changed = false;
    bool primary_remounted = false;

    // Locate existing primary slot (link_tag.empty()) and existing addon slots.
    ChainSlot prev_primary{};
    bool had_prev_primary = false;
    std::vector<ChainSlot> prev_addons;
    for (auto& s : slots) {
        if (s.link_tag.empty()) {
            prev_primary = std::move(s);
            had_prev_primary = true;
        } else {
            prev_addons.push_back(std::move(s));
        }
    }
    slots.clear();

    // 1) Reconcile primary PPABP slot (OverridePostProcessAnimBP)
    if (had_prev_primary && (!best_primary || prev_primary.ppabp_path != best_primary->ppabp_path)) {
        for (const auto& ad : prev_addons) {
            if (ad.enabled) backend_->UnlinkPostProcessAnimGraphByTag(reg.component, ad.link_tag);
        }
        prev_addons.clear();
        if (prev_primary.anim_instance != 0) {
            backend_->DestroySecondaryAnimInstance(reg.component, prev_primary.anim_instance);
        }
        had_prev_primary = false;
        prev_primary = {};
        layer_changed = true;
        primary_remounted = true;
    }

    if (best_primary) {
        ChainSlot slot = had_prev_primary ? std::move(prev_primary) : ChainSlot{};
        const bool restore = had_prev_primary && slot.allow_when_disabled && !force_primary;
        slot.owner_mod_id = best_primary->owner_mod_id;
        slot.layer_id = best_primary->layer_id;
        slot.ppabp_path = best_primary->ppabp_path;
        slot.link_tag.clear();
        slot.priority = best_primary->priority;
        slot.phase = best_primary->phase;
        slot.allow_when_disabled = force_primary;
        slot.reset_on_teleport = best_primary->reset_on_teleport;

        const bool need_mount = (slot.anim_instance == 0) ||
                                !backend_->IsAuthorPpabpActiveOnComponent(reg.component, slot.anim_instance);
        if (need_mount) {
            if (force_primary) backend_->SetDisablePostProcessBlueprint(reg.component, false);
            slot.anim_instance = backend_->CreateSecondaryAnimInstance(reg.component, slot.ppabp_path);
            if (slot.anim_instance != 0 && slot.reset_on_teleport) {
                backend_->ResetAuthorDynamics(reg.component, slot.anim_instance);
            }
            layer_changed = true;
            primary_remounted = true;
        }
        slot.enabled = (slot.anim_instance != 0);
        if (force_primary && slot.enabled) {
            backend_->SetDisablePostProcessBlueprint(reg.component, false);
        } else if (restore && !forced_ppabp_comps_.count(reg.component)) {
            backend_->RestoreDisablePostProcessBlueprint(reg.component);
        }

        if (slot.enabled && backend_->IsAuthorPpabpActiveOnComponent(reg.component, slot.anim_instance)) {
            last_ppabp_ptr_[reg.component] = backend_->GetPostProcessAnimInstancePtr(reg.component);
            pending_author_layer_retry_.erase(reg.component);
            author_layer_retry_counts_.erase(reg.component);
        } else if (slot.enabled) {
            int& tries = author_layer_retry_counts_[reg.component];
            if (tries < 3) {
                ++tries;
                pending_author_layer_retry_.insert(reg.component);
            } else {
                pending_author_layer_retry_.erase(reg.component);
            }
        } else {
            pending_author_layer_retry_.erase(reg.component);
        }
        slots.push_back(std::move(slot));
    }

    // 2) Reconcile tagged addon slots (UE 5.4 PostProcessAnimInstance::LinkAnimGraphByTag)
    if (!primary_remounted) {
        for (const auto& old_ad : prev_addons) {
            const std::string low_old = ToLowerAscii(old_ad.link_tag);
            auto fit = std::find_if(best_addons.begin(), best_addons.end(),
                                    [&](const auto& kv) { return kv.first == low_old; });
            if (fit == best_addons.end() || fit->second->ppabp_path != old_ad.ppabp_path) {
                if (old_ad.enabled) {
                    backend_->UnlinkPostProcessAnimGraphByTag(reg.component, old_ad.link_tag);
                    layer_changed = true;
                }
            }
        }
    }
    for (const auto& [low_tag, dl] : best_addons) {
        const ChainSlot* prev_match = nullptr;
        if (!primary_remounted) {
            for (const auto& old_ad : prev_addons) {
                if (EqualsIgnoreCase(old_ad.link_tag, dl->link_tag) &&
                    old_ad.ppabp_path == dl->ppabp_path && old_ad.enabled && old_ad.anim_instance != 0) {
                    prev_match = &old_ad;
                    break;
                }
            }
        }
        ChainSlot ad;
        ad.owner_mod_id = dl->owner_mod_id;
        ad.layer_id = dl->layer_id;
        ad.ppabp_path = dl->ppabp_path;
        ad.link_tag = dl->link_tag;
        ad.priority = dl->priority;
        ad.phase = dl->phase;
        ad.allow_when_disabled = dl->allow_when_disabled;
        ad.reset_on_teleport = dl->reset_on_teleport;
        if (prev_match) {
            ad.anim_instance = prev_match->anim_instance;
            ad.enabled = true;
        } else {
            ad.anim_instance = backend_->LinkPostProcessAnimGraphByTag(reg.component, ad.link_tag, ad.ppabp_path);
            ad.enabled = (ad.anim_instance != 0);
            if (ad.enabled) layer_changed = true;
        }
        slots.push_back(std::move(ad));
    }

    return layer_changed;
}

bool IsNonBodyPartMeshShortName(std::string_view short_name) {
    if (short_name.empty()) return false;
    const std::string low = ToLowerAscii(short_name);
    if (low.find("body") != std::string::npos || low.find("torso") != std::string::npos) return false;
    static constexpr const char* kNonBodyTokens[] = {
        "hair", "head", "face", "hat", "shoes", "shoe", "equip", "glove", "bag", "glass", "acc_", "_acc",
    };
    for (const char* tok : kNonBodyTokens) {
        if (low.find(tok) != std::string::npos) return true;
    }
    return false;
}

namespace {

bool RuleTargetsOnlyBodyBones(const ResolvedNativePhysicsRule& r, const UeRegisteredComponent& reg) {
    if (reg.HasMod(r.mod_id)) return false;
    if (!r.kawaii_tag_patterns.empty()) return false;
    static constexpr const char* kNonBodyRuleTokens[] = {
        "hair", "pigtail", "bang", "ponytail", "hat", "head", "ear", "tail", "ribbon", "skirt", "cloth", "cape", "acc", "shoe", "glove",
    };
    for (const auto& pat : r.bone_match_patterns) {
        if (pat.empty() || pat[0] == '!') continue;
        if (pat == "*" || pat == "**") return false;
        const std::string low = ToLowerAscii(pat);
        for (const char* tok : kNonBodyRuleTokens) {
            if (low.find(tok) != std::string::npos) return false;
        }
    }
    return true;
}

std::vector<ResolvedNativePhysicsRule> EvaluateMergedPhysicsRulesForComponent(
    const SpfStateStore& store,
    const ExprEvalContext& ctx,
    const UeRegisteredComponent& reg) {
    auto rules = store.EvaluateActiveNativePhysicsRules(ctx, reg.matched_mod_id);
    if (reg.matched_mod_ids.size() > 1) {
        std::unordered_set<std::string> seen;
        seen.reserve(rules.size() + 4);
        for (const auto& r : rules) {
            seen.insert(r.mod_id + "\n" + r.rule_id);
        }
        bool added = false;
        for (size_t i = 1; i < reg.matched_mod_ids.size(); ++i) {
            auto extra = store.EvaluateActiveNativePhysicsRules(ctx, reg.matched_mod_ids[i]);
            for (auto& r : extra) {
                if (seen.insert(r.mod_id + "\n" + r.rule_id).second) {
                    rules.push_back(std::move(r));
                    added = true;
                }
            }
        }
        if (added) {
            std::stable_sort(rules.begin(), rules.end(),
                [](const ResolvedNativePhysicsRule& a, const ResolvedNativePhysicsRule& b) {
                    return a.priority > b.priority;
                });
        }
    }
    return rules;
}

} // namespace

void SpfUeAnimChain::SyncNativePhysicsRules(
    const UeRegisteredComponent& reg,
    const std::vector<ResolvedNativePhysicsRule>& rules,
    bool allow_live_reinit) {
    if (reg.is_poseable_mesh || !backend_) return;
    if (rules.empty() && native_physics_.empty() && forced_ppabp_comps_.empty() &&
        last_ppabp_ptr_.empty() && diag_cache_.empty() && !HasPendingPhysicsRetry()) return;
    if (!backend_->IsComponentAlive(reg.component)) {
        RemoveComponent(reg.component, false);
        return;
    }

    if (rules.empty()) {
        ClearNativePhysics(reg.component, allow_live_reinit);
        diag_cache_.erase(reg.component);
        return;
    }

    // Fast path 1: Reject crowd-NPC non-body part meshes (hair/head/face/hat/shoes/equip) ONLY when every
    // active physics rule is a global body-only rule (never block mod-scoped hair/skirt/accessory or tag rules!).
    bool all_global_body_only = true;
    bool has_any_tag_rule = false;
    for (const auto& r : rules) {
        if (!r.kawaii_tag_patterns.empty()) has_any_tag_rule = true;
        if (!RuleTargetsOnlyBodyBones(r, reg)) {
            all_global_body_only = false;
        }
    }
    if (all_global_body_only && IsNonBodyPartMeshShortName(reg.mesh_short_name)) {
        ClearNativePhysics(reg.component, allow_live_reinit);
        non_matching_physics_comps_.insert(reg.component);
        diag_cache_.erase(reg.component);
        return;
    }

    struct MatchedBoneInfo {
        size_t rule_idx = 0;
        std::string leaf;
        std::string parent;
    };
    std::vector<MatchedBoneInfo> pre_matched;
    bool want_force_enable = false;
    bool bones_queried = false;
    bool tag_rule_hit = false;

    auto query_and_match_bones = [&]() -> bool {
        if (bones_queried) return !pre_matched.empty() || tag_rule_hit;
        bones_queried = true;
        // Mod-scoped or global tag rules can match directly against KawaiiPhysicsTag without bone scans.
        for (const auto& rule : rules) {
            if (!rule.kawaii_tag_patterns.empty()) {
                if (reg.HasMod(rule.mod_id)) {
                    tag_rule_hit = true;
                    if (rule.allow_when_disabled) want_force_enable = true;
                } else if (!backend_->FindExistingNativePhysicsNodesByTag(reg.component, rule.kawaii_tag_patterns).empty()) {
                    tag_rule_hit = true;
                    if (rule.allow_when_disabled) want_force_enable = true;
                }
            }
        }
        const std::vector<std::string> bone_paths = backend_->GetComponentBonePaths(reg.component);
        if (bone_paths.empty()) return tag_rule_hit;
        std::unordered_set<std::string> claimed_bones;
        for (size_t ri = 0; ri < rules.size(); ++ri) {
            const auto& rule = rules[ri];
            if (rule.bone_match_patterns.empty()) continue;
            bool rule_hit = false;
            for (const auto& bpath : bone_paths) {
                if (!MatchBonePatternList(bpath, rule.bone_match_patterns)) continue;
                const std::string leaf = ExtractLeafBoneName(bpath);
                const std::string key = ToLowerAscii(leaf);
                if (claimed_bones.count(key) > 0) continue;
                claimed_bones.insert(key);
                pre_matched.push_back({ri, leaf, ExtractParentBoneName(bpath)});
                rule_hit = true;
            }
            if (rule_hit && rule.allow_when_disabled) {
                want_force_enable = true;
            }
        }
        return !pre_matched.empty() || tag_rule_hit;
    };
    (void)has_any_tag_rule;

    // Fast path 2: Check PPABP presence & O(1) cached UClass KawaiiPhysics presence BEFORE expensive GetBoneName loops!
    bool has_ppabp = backend_->HasLivePostProcessAnimInstance(reg.component);
    bool forced_ppabp_this_call = false;
    if (!has_ppabp) {
        // Only body meshes with no live PPABP yet reach here (hair/head/NPC props already filtered out,
        // and meshes with a live non-physics PPABP exit in Fast path 3 with 0 bone queries).
        // Only retry if the skeleton matches the author’s bone filters.
        if (!query_and_match_bones()) {
            ClearNativePhysics(reg.component, allow_live_reinit);
            non_matching_physics_comps_.insert(reg.component);
            diag_cache_.erase(reg.component);
            return;
        }
        non_matching_physics_comps_.erase(reg.component);
        if (want_force_enable) {
            forced_ppabp_comps_.insert(reg.component);
            if (allow_live_reinit) {
                pending_force_ppabp_comps_.erase(reg.component);
                backend_->SetDisablePostProcessBlueprint(reg.component, false);
                forced_ppabp_this_call = true;
                has_ppabp = backend_->HasLivePostProcessAnimInstance(reg.component);
            } else {
                pending_force_ppabp_comps_.insert(reg.component);
            }
        } else if (allow_live_reinit) {
            // Consistent with Pre-Hook for already-standing SceneNPCActor components whose
            // bDisablePostProcessBlueprint is ALREADY false (only bNeedInitPostProcessAnimInstance==false):
            // unlock once without overriding bDisablePostProcessBlueprint!
            if (backend_->EnsurePostProcessAnimInitializedIfNotDisabled(reg.component)) {
                has_ppabp = backend_->HasLivePostProcessAnimInstance(reg.component);
            }
        }
        if (!has_ppabp) {
            ClearNativePhysics(reg.component, allow_live_reinit);
            if (want_force_enable) {
                forced_ppabp_comps_.insert(reg.component);
                if (!allow_live_reinit) pending_force_ppabp_comps_.insert(reg.component);
            }
            int& tries = physics_retry_counts_[reg.component];
            if (tries < 3) {
                ++tries;
                pending_physics_retry_.insert(reg.component);
            }
            diag_cache_.erase(reg.component);
            return;
        }
    }

    // Fast path 3: Live PPABP exists -> check O(1) per-UClass KawaiiPhysics cache BEFORE calling GetComponentBonePaths!
    // Eliminates 100% of GetBoneName/GetParentBone ProcessEvent calls on NPCs/props whose PPABP has zero KawaiiPhysics nodes!
    if (!backend_->HasAnyNativePhysicsNodes(reg.component)) {
        ClearNativePhysics(reg.component, allow_live_reinit);
        non_matching_physics_comps_.insert(reg.component);
        diag_cache_.erase(reg.component);
        return;
    }

    if (!query_and_match_bones()) {
        ClearNativePhysics(reg.component, allow_live_reinit);
        non_matching_physics_comps_.insert(reg.component);
        diag_cache_.erase(reg.component);
        return;
    }
    non_matching_physics_comps_.erase(reg.component);

    // Force-enable PostProcessAnimBlueprint ONLY on characters with matching bones.
    // NEVER invoke SetDisablePostProcessBlueprint (which can call InitAnim(false)!) re-entrantly
    // inside OnRegister / SetSkinnedAssetAndUpdate — defer to the next clean GameThread tick!
    if (want_force_enable) {
        forced_ppabp_comps_.insert(reg.component);
        if (allow_live_reinit) {
            pending_force_ppabp_comps_.erase(reg.component);
            if (!forced_ppabp_this_call) {
                backend_->SetDisablePostProcessBlueprint(reg.component, false);
            }
        } else {
            pending_force_ppabp_comps_.insert(reg.component);
            pending_physics_retry_.insert(reg.component);
        }
    } else {
        pending_force_ppabp_comps_.erase(reg.component);
        if (forced_ppabp_comps_.erase(reg.component) > 0 && allow_live_reinit && !ShouldForceEnablePpabp(reg.component)) {
            backend_->RestoreDisablePostProcessBlueprint(reg.component);
        }
    }

    std::vector<NativePhysicsBinding> old_bindings;
    if (auto it = native_physics_.find(reg.component); it != native_physics_.end()) {
        old_bindings = std::move(it->second);
    }
    std::vector<uint8_t> old_reused(old_bindings.size(), 0);
    std::vector<NativePhysicsBinding> next_bindings;
    CompDiagCache diag;
    diag.has_ppabp = true;
    if (cdo_unlocked_comps_.count(reg.component) > 0) {
        diag.unlocked_excluded_cdo = true;
    }

    const bool had_deferred_cdo_reinit = allow_live_reinit && (pending_cdo_reinit_comps_.erase(reg.component) > 0);
    bool ran_cdo_reinit = false;
    // Node-level priority arbitration: rules[] is sorted descending by priority, so the first
    // (highest-priority) rule claiming a native KawaiiPhysics / AnimDynamics node owns it exclusively!
    std::unordered_set<UeNativePhysicsNodeHandle> claimed_nodes;

    for (size_t ri = 0; ri < rules.size(); ++ri) {
        const auto& rule = rules[ri];
        std::unordered_map<UeNativePhysicsNodeHandle, std::vector<std::string>> existing_node_bones;
        std::vector<std::pair<std::string, std::string>> rule_matched_bones;
        bool any_newly_unlocked_cdo = false;

        for (const auto& mb : pre_matched) {
            if (mb.rule_idx != ri) continue;
            diag.matched_bones.push_back(mb.leaf);
            rule_matched_bones.emplace_back(mb.leaf, mb.parent);
            bool unlocked_cdo = false;
            const auto found_nodes = backend_->FindExistingNativePhysicsNodes(
                reg.component, mb.leaf, mb.parent, rule.unlock_excluded, &unlocked_cdo);
            if (unlocked_cdo) {
                diag.unlocked_excluded_cdo = true;
                any_newly_unlocked_cdo = true;
            }
            for (const auto handle : found_nodes) {
                if (handle != 0) {
                    auto& blist = existing_node_bones[handle];
                    if (std::find(blist.begin(), blist.end(), mb.leaf) == blist.end()) {
                        blist.push_back(mb.leaf);
                    }
                }
            }
        }

        // Direct KawaiiPhysicsTag lookup (precise binding for author custom KawaiiPhysics chains!)
        if (!rule.kawaii_tag_patterns.empty()) {
            const auto tag_nodes = backend_->FindExistingNativePhysicsNodesByTag(reg.component, rule.kawaii_tag_patterns);
            for (const auto handle : tag_nodes) {
                if (handle != 0) {
                    auto& blist = existing_node_bones[handle];
                    for (const auto& tp : rule.kawaii_tag_patterns) {
                        const std::string tag_label = "tag:" + tp;
                        if (std::find(blist.begin(), blist.end(), tag_label) == blist.end()) {
                            blist.push_back(tag_label);
                        }
                        if (std::find(diag.matched_bones.begin(), diag.matched_bones.end(), tag_label) == diag.matched_bones.end()) {
                            diag.matched_bones.push_back(tag_label);
                        }
                    }
                }
            }
        }

        if (rule_matched_bones.empty() && existing_node_bones.empty()) continue;

        if (any_newly_unlocked_cdo) {
            cdo_unlocked_comps_.insert(reg.component);
        }
        if (rule.unlock_excluded) {
            live_unlock_comps_.insert(reg.component);
        }

        // Live hot-rebuild for Alf / Tinsley: after patching ExcludeBones on the CDO,
        // call ReinitPostProcessAnimInstance ONCE on a clean GameThread tick (NEVER re-entrantly inside
        // OnRegister / SetSkinnedAssetAndUpdate!) so ModifyBones rebuilds with the unlocked bones included.
        const bool need_reinit_now = (any_newly_unlocked_cdo || (had_deferred_cdo_reinit && !ran_cdo_reinit));
        if (need_reinit_now) {
            if (allow_live_reinit) {
                ran_cdo_reinit = true;
                if (backend_->ReinitPostProcessAnimInstance(reg.component)) {
                    existing_node_bones.clear();
                    for (const auto& [leaf, parent] : rule_matched_bones) {
                        const auto fresh_nodes = backend_->FindExistingNativePhysicsNodes(
                            reg.component, leaf, parent, false, nullptr);
                        for (const auto handle : fresh_nodes) {
                            if (handle != 0) {
                                auto& blist = existing_node_bones[handle];
                                if (std::find(blist.begin(), blist.end(), leaf) == blist.end()) {
                                    blist.push_back(leaf);
                                }
                            }
                        }
                    }
                    if (!rule.kawaii_tag_patterns.empty()) {
                        const auto fresh_tag_nodes = backend_->FindExistingNativePhysicsNodesByTag(
                            reg.component, rule.kawaii_tag_patterns);
                        for (const auto handle : fresh_tag_nodes) {
                            if (handle != 0) {
                                auto& blist = existing_node_bones[handle];
                                for (const auto& tp : rule.kawaii_tag_patterns) {
                                    const std::string tag_label = "tag:" + tp;
                                    if (std::find(blist.begin(), blist.end(), tag_label) == blist.end()) {
                                        blist.push_back(tag_label);
                                    }
                                }
                            }
                        }
                    }
                }
            } else {
                // Safely defer ReinitPostProcessAnimInstance to the next clean GameThread tick!
                pending_cdo_reinit_comps_.insert(reg.component);
                pending_physics_retry_.insert(reg.component);
            }
        }

        UeNativePhysicsSettings settings;
        settings.backend = rule.backend;
        settings.damping = static_cast<float>(rule.damping);
        settings.stiffness = static_cast<float>(rule.stiffness);
        // Separate UI preview world damping from gameplay world damping (EFF Secondary-Physics pattern!)
        settings.world_damping = static_cast<float>(
            reg.source == EntitySource::Ui ? rule.preview_world_damping : rule.world_damping);
        settings.world_damping_rot = static_cast<float>(
            reg.source == EntitySource::Ui ? rule.preview_world_damping : rule.world_damping_rot);
        settings.limit_angle = static_cast<float>(rule.limit_angle);
        settings.radius = static_cast<float>(rule.radius);
        settings.alpha = static_cast<float>(rule.alpha);
        settings.has_alpha = rule.has_alpha;
        settings.override_alpha = rule.override_alpha;
        settings.allow_when_disabled = rule.allow_when_disabled;
        settings.gravity_z = static_cast<float>(rule.gravity_z);
        settings.has_gravity_z = rule.has_gravity_z;
        settings.dummy_bone_length = static_cast<float>(rule.dummy_bone_length);
        settings.has_dummy_bone_length = rule.has_dummy_bone_length;
        settings.wind_scale = static_cast<float>(rule.wind_scale);
        settings.has_wind_scale = rule.has_wind_scale;
        settings.enable_wind = rule.enable_wind;
        settings.has_enable_wind = rule.has_enable_wind;
        settings.teleport_distance = static_cast<float>(rule.teleport_distance);
        settings.has_teleport_distance = rule.has_teleport_distance;
        settings.chain = rule.chain;
        settings.chain_depth = rule.chain_depth;
        settings.reset_on_teleport = rule.reset_on_teleport;

        // In-place overrides on ALL matching LOD KawaiiPhysics / AnimDynamics nodes
        for (const auto& [existing_handle, bones] : existing_node_bones) {
            if (!claimed_nodes.insert(existing_handle).second) {
                continue; // Already owned by a higher-priority [PhysicsRule*]
            }
            for (size_t oi = 0; oi < old_bindings.size(); ++oi) {
                if (!old_reused[oi] && old_bindings[oi].node_handle == existing_handle) {
                    old_reused[oi] = 1;
                    break;
                }
            }
            backend_->OverrideNativePhysicsSettings(reg.component, existing_handle, settings);
            NativePhysicsBinding b;
            b.mod_id = rule.mod_id;
            b.rule_id = rule.rule_id;
            b.profile_id = rule.profile_id;
            b.phase = rule.phase;
            b.reset_on_teleport = rule.reset_on_teleport;
            b.bone_names = bones;
            b.settings = settings;
            b.node_handle = existing_handle;
            next_bindings.push_back(std::move(b));
        }
    }

    // Cleanly restore any overridden physics nodes that are no longer active
    for (size_t oi = 0; oi < old_bindings.size(); ++oi) {
        if (old_reused[oi] || old_bindings[oi].node_handle == 0) continue;
        backend_->RestoreNativePhysicsNode(reg.component, old_bindings[oi].node_handle);
    }

    last_ppabp_ptr_[reg.component] = backend_->GetPostProcessAnimInstancePtr(reg.component);
    if (next_bindings.empty()) {
        native_physics_.erase(reg.component);
        int& tries = physics_retry_counts_[reg.component];
        if (!diag.matched_bones.empty() && tries < 3) {
            ++tries;
            pending_physics_retry_.insert(reg.component);
        } else {
            pending_physics_retry_.erase(reg.component);
        }
    } else {
        if (logged_physics_comps_.insert(reg.component).second) {
            SpfLogger::Instance().Log(
                LogLevel::Info, "PHYSICS",
                "Bound KawaiiPhysics on %s (comp=0x%llX src=%d bones=%zu nodes=%zu unlocked_cdo=%d)",
                reg.mesh_short_name.c_str(), static_cast<unsigned long long>(reg.component),
                static_cast<int>(reg.source), diag.matched_bones.size(), next_bindings.size(),
                diag.unlocked_excluded_cdo ? 1 : 0);
        }
        native_physics_[reg.component] = std::move(next_bindings);
        if (pending_cdo_reinit_comps_.count(reg.component) == 0 &&
            pending_force_ppabp_comps_.count(reg.component) == 0) {
            pending_physics_retry_.erase(reg.component);
            physics_retry_counts_.erase(reg.component);
        }
    }
    if (!diag.matched_bones.empty()) {
        diag_cache_[reg.component] = std::move(diag);
    } else {
        diag_cache_.erase(reg.component);
    }
}

void SpfUeAnimChain::ClearNativePhysics(UeComponentHandle comp, bool allow_ue_calls) {
    auto it = native_physics_.find(comp);
    if (it != native_physics_.end()) {
        if (backend_ && backend_->IsComponentAlive(comp)) {
            for (const auto& b : it->second) {
                if (b.node_handle == 0) continue;
                backend_->RestoreNativePhysicsNode(comp, b.node_handle);
            }
        }
        native_physics_.erase(it);
    }
    if (forced_ppabp_comps_.erase(comp) > 0 && allow_ue_calls && backend_ &&
        !ShouldForceEnablePpabp(comp) && backend_->IsComponentAlive(comp)) {
        backend_->RestoreDisablePostProcessBlueprint(comp);
    }
    if (chains_.count(comp) == 0) {
        last_ppabp_ptr_.erase(comp);
    }
    pending_physics_retry_.erase(comp);
    pending_cdo_reinit_comps_.erase(comp);
    pending_force_ppabp_comps_.erase(comp);
    live_unlock_comps_.erase(comp);
    diag_cache_.erase(comp);
}

void SpfUeAnimChain::RemoveComponent(
    UeComponentHandle comp,
    bool allow_ue_calls,
    std::vector<UeAnimInstanceHandle>* out_deferred_primary_insts) {
    const bool had_force = ShouldForceEnablePpabp(comp);
    ClearNativePhysics(comp, allow_ue_calls);
    cdo_unlocked_comps_.erase(comp);
    live_unlock_comps_.erase(comp);
    non_matching_physics_comps_.erase(comp);
    physics_retry_counts_.erase(comp);
    pending_author_layer_retry_.erase(comp);
    author_layer_retry_counts_.erase(comp);
    logged_physics_comps_.erase(comp);
    desired_layers_by_mod_.erase(comp);
    auto it = chains_.find(comp);
    if (it != chains_.end()) {
        if (allow_ue_calls && backend_ && backend_->IsComponentAlive(comp)) {
            for (const auto& s : it->second) {
                if (!s.link_tag.empty() && s.enabled) backend_->UnlinkPostProcessAnimGraphByTag(comp, s.link_tag);
            }
            for (const auto& s : it->second) {
                if (s.link_tag.empty() && s.anim_instance != 0) backend_->DestroySecondaryAnimInstance(comp, s.anim_instance);
            }
        } else if (!allow_ue_calls && out_deferred_primary_insts) {
            for (const auto& s : it->second) {
                if (s.link_tag.empty() && s.anim_instance != 0) {
                    out_deferred_primary_insts->push_back(s.anim_instance);
                }
            }
        }
        chains_.erase(it);
    }
    forced_ppabp_comps_.erase(comp);
    if (had_force && allow_ue_calls && backend_ && backend_->IsComponentAlive(comp)) {
        backend_->RestoreDisablePostProcessBlueprint(comp);
    }
    last_ppabp_ptr_.erase(comp);
}

bool SpfUeAnimChain::HasPrimaryAuthorLayer(UeComponentHandle comp) const {
    if (const auto it = chains_.find(comp); it != chains_.end()) {
        for (const auto& s : it->second) {
            if (s.link_tag.empty() && s.anim_instance != 0) return true;
        }
    }
    return false;
}

bool SpfUeAnimChain::ShouldForceEnablePpabp(UeComponentHandle comp) const {
    if (forced_ppabp_comps_.count(comp) > 0) return true;
    if (const auto it = chains_.find(comp); it != chains_.end()) {
        for (const auto& s : it->second) {
            if (s.enabled && s.allow_when_disabled) return true;
        }
    }
    return false;
}

bool SpfUeAnimChain::NeedsLatePhysicsResync(UeComponentHandle comp) const {
    if (!backend_) return false;
    if (const auto cit = chains_.find(comp); cit != chains_.end()) {
        for (const auto& s : cit->second) {
            if (s.link_tag.empty() && s.enabled && s.anim_instance != 0 &&
                !backend_->IsAuthorPpabpActiveOnComponent(comp, s.anim_instance)) {
                const auto rit = author_layer_retry_counts_.find(comp);
                if (rit == author_layer_retry_counts_.end() || rit->second < 3 ||
                    pending_author_layer_retry_.count(comp) > 0) {
                    return true;
                }
            }
        }
    }
    if (non_matching_physics_comps_.count(comp) > 0) return false;
    if (pending_physics_retry_.count(comp) > 0 ||
        pending_cdo_reinit_comps_.count(comp) > 0 ||
        pending_force_ppabp_comps_.count(comp) > 0) {
        return true;
    }
    void* cur_ppabp = backend_->GetPostProcessAnimInstancePtr(comp);
    const auto it = last_ppabp_ptr_.find(comp);
    if (it == last_ppabp_ptr_.end()) {
        return cur_ppabp != nullptr;
    }
    return cur_ppabp != nullptr && cur_ppabp != it->second;
}

std::vector<UeComponentHandle> SpfUeAnimChain::ConsumeCdoUnlockedComponents() {
    std::vector<UeComponentHandle> out(cdo_unlocked_comps_.begin(), cdo_unlocked_comps_.end());
    cdo_unlocked_comps_.clear();
    return out;
}

void SpfUeAnimChain::NotifyTeleportOrReveal(UeComponentHandle comp) {
    if (!backend_) return;
    if (const auto it = chains_.find(comp); it != chains_.end()) {
        for (const auto& s : it->second) {
            if (s.enabled && s.anim_instance != 0 && s.reset_on_teleport) {
                backend_->ResetAuthorDynamics(comp, s.anim_instance);
            }
        }
    }
    if (const auto nit = native_physics_.find(comp); nit != native_physics_.end()) {
        for (const auto& b : nit->second) {
            if (b.node_handle != 0 && b.reset_on_teleport) {
                backend_->ResetNativePhysicsNode(b.node_handle);
            }
        }
    }
}

const std::vector<SpfUeAnimChain::NativePhysicsBinding>* SpfUeAnimChain::FindNativePhysicsBindings(
    UeComponentHandle comp) const {
    const auto it = native_physics_.find(comp);
    return (it == native_physics_.end()) ? nullptr : &it->second;
}

std::vector<PhysicsComponentDiagnostic> SpfUeAnimChain::CollectDiagnostics(
    const std::unordered_map<UeComponentHandle, UeRegisteredComponent>& components) const {
    std::vector<PhysicsComponentDiagnostic> out;
    out.reserve(diag_cache_.size());
    for (const auto& [comp, dc] : diag_cache_) {
        const auto cit = components.find(comp);
        if (cit == components.end()) continue;
        PhysicsComponentDiagnostic item;
        item.component = comp;
        item.short_name = cit->second.mesh_short_name;
        item.source = cit->second.source;
        item.matched_bones = dc.matched_bones;
        item.unlocked_excluded_cdo = dc.unlocked_excluded_cdo;
        item.has_ppabp = dc.has_ppabp;
        if (const auto nit = native_physics_.find(comp); nit != native_physics_.end()) {
            item.overridden_node_count = static_cast<int>(nit->second.size());
        }
        out.push_back(std::move(item));
    }
    std::sort(out.begin(), out.end(), [](const PhysicsComponentDiagnostic& a, const PhysicsComponentDiagnostic& b) {
        if (a.overridden_node_count != b.overridden_node_count) {
            return a.overridden_node_count > b.overridden_node_count;
        }
        return a.short_name < b.short_name;
    });
    return out;
}

// ============================================================================
// 2. SpfUeRuntime (Zero-Scan Registry + SkinnedMeshCompositor 3-Layer Arbitrator)
// ============================================================================

void SpfUeRuntime::SetBackend(IUeEngineBackend* backend) {
    backend_ = backend;
    anim_chain_.SetBackend(backend);
}

bool SpfUeRuntime::OnComponentMeshBound(
    UeComponentHandle comp,
    std::string_view mesh_ue_path,
    std::string_view short_name,
    EntitySource source,
    bool is_poseable_mesh,
    bool has_game_ppabp,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    bool is_player_pawn,
    uint64_t now_ms,
    std::string_view actor_name,
    int32_t ue_obj_index,
    int32_t ue_obj_serial) {
    if (comp == 0) return false;

    const std::string norm = NormalizeUePath(mesh_ue_path);
    auto matches = store.MatchMesh(norm, short_name);

    UeRegisteredComponent reg;
    reg.component = comp;
    reg.mesh_ue_path = norm;
    reg.mesh_short_name = std::string(short_name);
    reg.actor_name = std::string(actor_name);
    reg.role = ComputeComponentRole(source, is_player_pawn, actor_name, short_name, norm);
    reg.source = source;
    reg.is_poseable_mesh = is_poseable_mesh;
    reg.is_player_pawn = is_player_pawn;
    reg.has_game_ppabp = has_game_ppabp;
    reg.ue_obj_index = ue_obj_index;
    reg.ue_obj_serial = ue_obj_serial;
    reg.bound_time_ms = now_ms;
    reg.matched_mod_ids.reserve(matches.size());
    for (const ModProgram* mp : matches) {
        if (mp && !mp->mod_id.empty()) {
            reg.matched_mod_ids.push_back(mp->mod_id);
        }
    }
    reg.matched_mod_id = reg.matched_mod_ids.empty() ? std::string{} : reg.matched_mod_ids.front();

    ExprEvalContext ctx = env_ctx;
    reg.PopulateTargetContext(ctx);
    const bool sync_mod = !matches.empty() && (source != EntitySource::Ui || cfg_.sync_ui_preview_with_world);
    // ApplyComponentState evaluates profiles for managed characters. Do it here only for other meshes.
    const auto global_phys = !sync_mod && !is_poseable_mesh && store.HasPhysicsRules() &&
        (source != EntitySource::Ui || cfg_.sync_ui_preview_with_world)
        ? store.EvaluateActiveNativePhysicsRules(ctx, matches.empty() ? std::string{} : matches.front()->mod_id)
        : std::vector<ResolvedNativePhysicsRule>{};
    // Keep eligible targets registered even when a preset is currently off.
    const bool use_materials = store.HasGlobalMaterialRules() &&
        (!cfg_.material_mods_only || !matches.empty());
    const bool use_global_attachments = store.HasGlobalAttachments() &&
        (source != EntitySource::Ui || cfg_.sync_ui_preview_with_world);
    if (matches.empty() && global_phys.empty() && !use_materials && !use_global_attachments) {
        // Mesh changed to an unmodded asset with no active global rules: clean up previous bindings
        if (components_.count(comp) > 0) OnComponentUnregistered(comp);
        return false;
    }

    if (const auto old = components_.find(comp); old != components_.end()) {
        const bool aba_recycled =
            (old->second.ue_obj_index >= 0 && reg.ue_obj_index >= 0 &&
             (old->second.ue_obj_index != reg.ue_obj_index || old->second.ue_obj_serial != reg.ue_obj_serial));
        if (aba_recycled || old->second.mesh_ue_path != norm || old->second.matched_mod_ids != reg.matched_mod_ids) {
            OnComponentUnregistered(comp, true);
        }
    }
    components_[comp] = reg;
    ++entity_count_revision_;
    if (backend_) backend_->RegisterTrackedComponent(comp);
    section_verify_state_.erase(comp);

    // Frame-0 instant sync (Player, NPC, Cutscene PlotProxy, Dealer, UI Preview, UPoseableMeshComponent!)
    // Pass allow_live_reinit=false because OnComponentMeshBound runs inside UE's OnRegister / SetSkinnedAssetAndUpdate
    // hooks: never call SetDisablePostProcessBlueprint / ReinitPostProcessAnimInstance (InitAnim) re-entrantly!
    if (!store.IsGlobalPaused()) {
        if (sync_mod) {
            bool needs_morph_compat = false;
            for (const ModProgram* mp : matches) {
                if (mp && (!mp->morph_bindings.empty() || !mp->animations.empty())) {
                    needs_morph_compat = true;
                    break;
                }
            }
            if (needs_morph_compat && backend_) {
                backend_->EnsureMorphTargetCompatible(comp);
            }
            for (const ModProgram* mp : matches) {
                if (mp) {
                    ApplyComponentState(components_[comp], *mp, store, env_ctx, nullptr, kDirtyAll, true, false);
                }
            }
        }
        if (use_materials && (source != EntitySource::Ui || cfg_.sync_ui_preview_with_world)) {
            const auto rules = store.EvaluateGlobalMaterialRulesForMods(ctx, reg.matched_mod_ids);
            ApplyGlobalMaterialRulesToComponent(components_[comp], rules);
        }
        if (use_global_attachments) {
            const auto ga_evals = store.EvaluateGlobalAttachments(ctx);
            SyncGlobalAttachmentsForComponent(components_[comp], ga_evals);
        }
        if (!global_phys.empty()) {
            anim_chain_.SyncNativePhysicsRules(components_[comp], global_phys, false);
        }
    }
    return true;
}

namespace {

std::vector<const AnimationDecl*> ExpandAnimWithSyncs(
    const ModProgram& prog, const std::string& root_anim_id) {
    std::vector<const AnimationDecl*> out;
    auto find_anim_idx = [&](const std::string& key) -> int {
        const std::string low = ToLowerAscii(key);
        auto it = prog.anim_to_index.find(low);
        if (it != prog.anim_to_index.end()) return it->second;
        if (low.size() > 9 && low.compare(0, 9, "animation") == 0) {
            it = prog.anim_to_index.find(low.substr(9));
            if (it != prog.anim_to_index.end()) return it->second;
        }
        return -1;
    };
    const int root_idx = find_anim_idx(root_anim_id);
    if (root_idx < 0 || static_cast<size_t>(root_idx) >= prog.animations.size()) return out;
    std::vector<size_t> q;
    std::vector<uint8_t> visited(prog.animations.size(), 0u);
    const size_t root_i = static_cast<size_t>(root_idx);
    q.push_back(root_i);
    visited[root_i] = 1u;
    for (size_t qi = 0; qi < q.size(); ++qi) {
        const auto& cur = prog.animations[q[qi]];
        out.push_back(&cur);
        for (const auto& sid : cur.sync_anims) {
            const int next_idx = find_anim_idx(sid);
            if (next_idx < 0) continue;
            const size_t next_i = static_cast<size_t>(next_idx);
            if (next_i < prog.animations.size() && !visited[next_i]) {
                visited[next_i] = 1u;
                q.push_back(next_i);
            }
        }
    }
    return out;
}

} // namespace

UeComponentHandle SpfUeRuntime::ResolveTargetMeshComp(
    UeComponentHandle body_comp,
    MeshComponentTarget target,
    bool require_anim_instance) const {
    if (target == MeshComponentTarget::Body || !backend_ || body_comp == 0) return body_comp;
    const UeComponentHandle sib = backend_->ResolveSiblingMeshComponent(body_comp, target);
    if (sib == 0) return require_anim_instance ? body_comp : 0;
    if (require_anim_instance && !backend_->HasLiveAnimInstance(sib)) {
        // Face01/Hair01 uses LeaderPose with no own AnimInstance: fall back cleanly to Body AnimInstance!
        return body_comp;
    }
    return sib;
}

void SpfUeRuntime::OnComponentUnregistered(UeComponentHandle comp, bool in_ue_lifecycle_hook) {
    const auto cancelled_slots = transitions_.CancelComponentAndCollectSlots(comp);
    if (!in_ue_lifecycle_hook && backend_ && !cancelled_slots.empty() && backend_->IsComponentAlive(comp)) {
        for (int sl : cancelled_slots) {
            backend_->RestoreMaterialSlot(comp, sl);
        }
    }
    pending_author_layers_.erase(comp);
    if (active_drag_comp_ == comp) active_drag_comp_ = 0;
    for (auto& entry : interaction_owners_) {
        if (entry.second == comp) entry.second = 0;
    }
    if (auto it = owned_animations_.find(comp); it != owned_animations_.end()) {
        if (backend_) {
            for (const auto& a : it->second) {
                const UeComponentHandle tc = a.target_comp ? a.target_comp : comp;
                if (tc == 0) continue;
                if (!in_ue_lifecycle_hook) {
                    if (backend_->IsComponentAlive(tc)) {
                        backend_->StopCharacterAnimationAsset(tc, a.path, a.blend_out);
                    }
                } else if (tc != comp) {
                    // Defer sibling Face/Hair montage stop to next clean GameThread tick (zero ProcessEvent in OnRegister!).
                    pending_sibling_anim_stops_.push_back({tc, a.path, a.blend_out});
                }
            }
        }
        owned_animations_.erase(it);
    }
    SiblingTargetHandles prev_sib{};
    if (auto sit = last_sibling_targets_.find(comp); sit != last_sibling_targets_.end()) {
        prev_sib = sit->second;
        last_sibling_targets_.erase(sit);
    }
    if (backend_) {
        if (auto lit = last_applied_by_mod_.find(comp); lit != last_applied_by_mod_.end()) {
            if (!in_ue_lifecycle_hook) {
                UeComponentHandle face_mcomp = prev_sib.face_morph_comp;
                UeComponentHandle hair_mcomp = prev_sib.hair_morph_comp;
                UeComponentHandle face_acomp = prev_sib.face_anim_comp;
                UeComponentHandle hair_acomp = prev_sib.hair_anim_comp;
                bool face_m_probed = (face_mcomp != 0), hair_m_probed = (hair_mcomp != 0);
                bool face_a_probed = (face_acomp != 0), hair_a_probed = (hair_acomp != 0);
                const bool body_alive = backend_->IsComponentAlive(comp);
                for (const auto& [_, mod_state] : lit->second) {
                    if (body_alive && !mod_state.face_morph_values.empty()) {
                        if (!face_m_probed) { face_mcomp = ResolveTargetMeshComp(comp, MeshComponentTarget::Face, false); face_m_probed = true; }
                        if (face_mcomp != 0 && backend_->IsComponentAlive(face_mcomp)) {
                            for (const auto& [mn, w] : mod_state.face_morph_values) {
                                if (std::fabs(w) > 1e-4) backend_->SetMorphTargetWeight(face_mcomp, mn, 0.0f);
                            }
                        }
                    }
                    if (body_alive && !mod_state.hair_morph_values.empty()) {
                        if (!hair_m_probed) { hair_mcomp = ResolveTargetMeshComp(comp, MeshComponentTarget::Hair, false); hair_m_probed = true; }
                        if (hair_mcomp != 0 && backend_->IsComponentAlive(hair_mcomp)) {
                            for (const auto& [mn, w] : mod_state.hair_morph_values) {
                                if (std::fabs(w) > 1e-4) backend_->SetMorphTargetWeight(hair_mcomp, mn, 0.0f);
                            }
                        }
                    }
                    if (body_alive && (!mod_state.face_anim_vars.empty() || !mod_state.face_anim_vec_vars.empty())) {
                        if (!face_a_probed) { face_acomp = ResolveTargetMeshComp(comp, MeshComponentTarget::Face, true); face_a_probed = true; }
                        if (face_acomp != 0 && face_acomp != comp && backend_->IsComponentAlive(face_acomp)) {
                            for (const auto& [pn, v] : mod_state.face_anim_vars) {
                                if (std::fabs(v) > 1e-4) backend_->SetAnimInstanceScalarProperty(face_acomp, pn, 0.0);
                            }
                            for (const auto& [pn, _v] : mod_state.face_anim_vec_vars) {
                                backend_->SetAnimInstanceVectorProperty(face_acomp, pn, 0.0f, 0.0f, 0.0f);
                            }
                        }
                    }
                    if (body_alive && (!mod_state.hair_anim_vars.empty() || !mod_state.hair_anim_vec_vars.empty())) {
                        if (!hair_a_probed) { hair_acomp = ResolveTargetMeshComp(comp, MeshComponentTarget::Hair, true); hair_a_probed = true; }
                        if (hair_acomp != 0 && hair_acomp != comp && backend_->IsComponentAlive(hair_acomp)) {
                            for (const auto& [pn, v] : mod_state.hair_anim_vars) {
                                if (std::fabs(v) > 1e-4) backend_->SetAnimInstanceScalarProperty(hair_acomp, pn, 0.0);
                            }
                            for (const auto& [pn, _v] : mod_state.hair_anim_vec_vars) {
                                backend_->SetAnimInstanceVectorProperty(hair_acomp, pn, 0.0f, 0.0f, 0.0f);
                            }
                        }
                    }
                }
            } else {
                // Live costume swap inside OnRegister / SetSkinnedAssetAndUpdate: queue deferred sibling resets
                // using already-cached sibling handles (zero ProcessEvent re-entrancy!).
                auto queue_sibling_reset = [&](UeComponentHandle sib,
                                               const std::unordered_map<std::string, double>& morphs,
                                               const std::unordered_map<std::string, double>& sc_vars,
                                               const std::unordered_map<std::string, std::array<float, 3>>& vec_vars) {
                    if (sib == 0 || sib == comp) return;
                    DeferredSiblingZeroReset req;
                    req.target_comp = sib;
                    for (const auto& [mn, w] : morphs) {
                        if (std::fabs(w) > 1e-4) req.morph_names.push_back(mn);
                    }
                    for (const auto& [pn, v] : sc_vars) {
                        if (std::fabs(v) > 1e-4) req.scalar_var_names.push_back(pn);
                    }
                    for (const auto& [pn, v3] : vec_vars) {
                        if (std::fabs(v3[0]) > 1e-4f || std::fabs(v3[1]) > 1e-4f || std::fabs(v3[2]) > 1e-4f) {
                            req.vec_var_names.push_back(pn);
                        }
                    }
                    if (!req.morph_names.empty() || !req.scalar_var_names.empty() || !req.vec_var_names.empty()) {
                        pending_sibling_zero_resets_.push_back(std::move(req));
                    }
                };
                static const std::unordered_map<std::string, double> kEmptyMap;
                static const std::unordered_map<std::string, std::array<float, 3>> kEmptyVecMap;
                for (const auto& [_, mod_state] : lit->second) {
                    if (!mod_state.face_morph_values.empty()) {
                        queue_sibling_reset(prev_sib.face_morph_comp, mod_state.face_morph_values, kEmptyMap, kEmptyVecMap);
                    }
                    if (!mod_state.hair_morph_values.empty()) {
                        queue_sibling_reset(prev_sib.hair_morph_comp, mod_state.hair_morph_values, kEmptyMap, kEmptyVecMap);
                    }
                    if (!mod_state.face_anim_vars.empty() || !mod_state.face_anim_vec_vars.empty()) {
                        queue_sibling_reset(prev_sib.face_anim_comp, kEmptyMap, mod_state.face_anim_vars, mod_state.face_anim_vec_vars);
                    }
                    if (!mod_state.hair_anim_vars.empty() || !mod_state.hair_anim_vec_vars.empty()) {
                        queue_sibling_reset(prev_sib.hair_anim_comp, kEmptyMap, mod_state.hair_anim_vars, mod_state.hair_anim_vec_vars);
                    }
                }
            }
        }
    }
    if (!in_ue_lifecycle_hook) {
        DestroyAllAttachments(comp);
    } else {
        if (auto ait = attachments_.find(comp); ait != attachments_.end()) {
            for (const auto& rec : ait->second) {
                if (rec.child_component != 0) {
                    global_niagara_param_cache_.erase(rec.child_component);
                    // Defer child destruction to the next clean GameThread tick (outside OnRegister/SetSkinnedAssetAndUpdate)
                    // so pooled actors (SPPresentalRole / PlotActor / SceneNPCActor) never orphan old attachments!
                    pending_destroy_attachments_.push_back({rec.child_component, rec.is_niagara});
                }
            }
            attachments_.erase(ait);
            RecountActiveGroundTraces();
        }
    }
    std::vector<UeAnimInstanceHandle> deferred_ppabps;
    anim_chain_.RemoveComponent(comp, !in_ue_lifecycle_hook, in_ue_lifecycle_hook ? &deferred_ppabps : nullptr);
    for (UeAnimInstanceHandle inst : deferred_ppabps) {
        pending_ppabp_restores_.push_back({comp, inst});
    }
    if (backend_) backend_->UnregisterTrackedComponent(comp);
    global_mat_modified_slots_.erase(comp);
    last_global_mat_rules_.erase(comp);
    cached_mat_headers_.erase(comp);
    last_applied_by_mod_.erase(comp);
    composited_sections_.erase(comp);
    section_verify_state_.erase(comp);
    if (components_.erase(comp) > 0u) {
        ++entity_count_revision_;
    }
}

bool SpfUeRuntime::ComputeCompositedSectionVisibility(
    const UeRegisteredComponent& reg,
    int section_index,
    bool& out_visible) const {
    const auto lit = last_applied_by_mod_.find(reg.component);
    if (lit == last_applied_by_mod_.end()) return false;
    bool managed = false;
    bool vis = true;
    auto check_mod = [&](const std::string& mid) {
        const auto mit = lit->second.find(mid);
        if (mit == lit->second.end()) return;
        const auto sit = mit->second.section_visible.find(section_index);
        if (sit == mit->second.section_visible.end()) return;
        managed = true;
        if (!sit->second) vis = false; // Hide wins across stacked mods!
    };
    if (!reg.matched_mod_ids.empty()) {
        for (const auto& mid : reg.matched_mod_ids) check_mod(mid);
    } else {
        for (const auto& [mid, _] : lit->second) check_mod(mid);
    }
    if (managed) out_visible = vis;
    return managed;
}

bool SpfUeRuntime::FilterGameShowMaterialSection(
    UeComponentHandle comp,
    int section_index,
    bool& io_visible) const {
    if (!cfg_.enable_zero_flicker_guard) return true;
    // Prefer Layer-2 composited visibility (respects active dissolve transitions & multi-mod stacking!)
    if (const auto cit = composited_sections_.find(comp); cit != composited_sections_.end()) {
        const auto sit = cit->second.find(section_index);
        if (sit != cit->second.end()) {
            if (io_visible != sit->second) {
                io_visible = sit->second;
                return false;
            }
            return true;
        }
    }
    if (const auto reg_it = components_.find(comp); reg_it != components_.end()) {
        bool desired = io_visible;
        if (ComputeCompositedSectionVisibility(reg_it->second, section_index, desired)) {
            if (io_visible != desired) {
                io_visible = desired;
                return false;
            }
            return true;
        }
    }
    return true; // Unmanaged game section: pass straight through!
}

void SpfUeRuntime::OverrideLiveSectionVisibility(UeComponentHandle comp, int section_index, bool visible) {
    if (comp == 0 || section_index < 0) return;
    if (auto cit = composited_sections_.find(comp); cit != composited_sections_.end()) {
        cit->second[section_index] = visible;
    }
    if (auto lit = last_applied_by_mod_.find(comp); lit != last_applied_by_mod_.end()) {
        for (auto& [_, app_state] : lit->second) {
            if (auto sit = app_state.section_visible.find(section_index); sit != app_state.section_visible.end()) {
                sit->second = visible;
            }
        }
    }
}

void SpfUeRuntime::OnGameShowAllMaterialSections(
    UeComponentHandle comp,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx) {
    if (!cfg_.enable_zero_flicker_guard || store.IsGlobalPaused()) return;
    auto it = components_.find(comp);
    if (it == components_.end() || it->second.matched_mod_ids.empty()) return;
    for (const auto& mid : it->second.matched_mod_ids) {
        if (const ModProgram* prog = store.FindProgram(mid)) {
            ApplyComponentState(it->second, *prog, store, env_ctx, nullptr, kDirtySections, true);
        }
    }
}

void SpfUeRuntime::OnGameSkeletalMeshReset(
    UeComponentHandle comp,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx) {
    if (store.IsGlobalPaused()) return;
    auto it = components_.find(comp);
    if (it == components_.end()) return;
    if (it->second.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world) return;
    section_verify_state_.erase(comp);
    cached_mat_headers_.erase(comp);
    if (!it->second.matched_mod_ids.empty() && cfg_.enable_zero_flicker_guard) {
        for (const auto& mid : it->second.matched_mod_ids) {
            if (const ModProgram* prog = store.FindProgram(mid)) {
                ApplyComponentState(it->second, *prog, store, env_ctx, nullptr, kDirtySections | kDirtyMaterials | kDirtyPhysics, true, false);
            }
        }
    } else if (store.HasPhysicsRules() && !it->second.is_poseable_mesh) {
        ExprEvalContext ctx = env_ctx;
        it->second.PopulateTargetContext(ctx);
        const auto rules = EvaluateMergedPhysicsRulesForComponent(store, ctx, it->second);
        anim_chain_.SyncNativePhysicsRules(it->second, rules, false);
    }
    {
        ExprEvalContext ctx = env_ctx;
        it->second.PopulateTargetContext(ctx);
        const auto gm_rules = store.EvaluateGlobalMaterialRulesForMods(ctx, it->second.matched_mod_ids);
        ApplyGlobalMaterialRulesToComponent(it->second, gm_rules);
    }
}

void SpfUeRuntime::OnPostProcessAnimChanged(
    UeComponentHandle comp,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx) {
    if (!backend_ || store.IsGlobalPaused()) return;
    auto it = components_.find(comp);
    if (it == components_.end() || it->second.is_poseable_mesh ||
        (it->second.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world)) return;
    for (const auto& mid : it->second.matched_mod_ids) {
        if (const auto* prog = store.FindProgram(mid)) {
            if (!prog->physics_layers.empty()) {
                pending_author_layers_.insert(comp);
            }
            if (!prog->anim_vars.empty()) {
                ApplyComponentState(it->second, *prog, store, env_ctx, nullptr, kDirtyAnimVars, true, false);
            }
        }
    }
    if (!store.HasPhysicsRules()) return;
    ExprEvalContext ctx = env_ctx;
    it->second.PopulateTargetContext(ctx);
    const auto rules = EvaluateMergedPhysicsRulesForComponent(store, ctx, it->second);
    anim_chain_.SyncNativePhysicsRules(it->second, rules, false);
}

bool SpfUeRuntime::ShouldKeepPostProcessAnimEnabled(UeComponentHandle comp) const {
    return anim_chain_.ShouldForceEnablePpabp(comp);
}

size_t SpfUeRuntime::PruneDeadComponents() {
    if (!backend_ || components_.empty()) return 0;
    std::vector<UeComponentHandle> dead;
    for (const auto& [comp, _] : components_) {
        if (!backend_->IsComponentAlive(comp)) {
            dead.push_back(comp);
        }
    }
    for (UeComponentHandle comp : dead) {
        OnComponentUnregistered(comp, true);
    }
    return dead.size();
}

size_t SpfUeRuntime::VerifyAndHealLatePhysics(
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx) {
    if (!backend_ || store.IsGlobalPaused() ||
        (pending_author_layers_.empty() && !anim_chain_.HasActiveAuthorLayers() && !store.HasPhysicsRules())) {
        return 0;
    }
    PruneDeadComponents();
    size_t healed = 0;
    if (!pending_author_layers_.empty()) {
        std::unordered_set<UeComponentHandle> pending;
        pending.swap(pending_author_layers_);
        for (auto comp : pending) {
            auto it = components_.find(comp);
            if (it == components_.end() || (it->second.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world)) continue;
            bool any_applied = false;
            for (const auto& mid : it->second.matched_mod_ids) {
                if (const auto* prog = store.FindProgram(mid)) {
                    ApplyComponentState(it->second, *prog, store, env_ctx, nullptr, kDirtyPhysics | kDirtyAnimVars, true);
                    any_applied = true;
                }
            }
            if (any_applied) ++healed;
        }
    }
    if (!store.HasPhysicsRules() && !anim_chain_.HasActiveAuthorLayers()) return healed;
    for (auto& [comp, reg] : components_) {
        if (reg.is_poseable_mesh || (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world)) continue;
        if (!anim_chain_.NeedsLatePhysicsResync(comp)) continue;
        // Re-mount author PPABP if the game silently wiped OverridePostProcessAnimBP (e.g. Formation / Cutscene / LOD)
        // or if a baked PPABP had not spawned yet during initial bind!
        bool handled_author_layer = false;
        for (const auto& mid : reg.matched_mod_ids) {
            if (const auto* prog = store.FindProgram(mid);
                prog && (!prog->physics_layers.empty() || !prog->anim_vars.empty())) {
                ApplyComponentState(reg, *prog, store, env_ctx, nullptr, kDirtyPhysics | kDirtyAnimVars, true);
                handled_author_layer = true;
            }
        }
        if (handled_author_layer) {
            ++healed;
            continue;
        }
        if (!store.HasPhysicsRules()) continue;
        ExprEvalContext ctx = env_ctx;
        reg.PopulateTargetContext(ctx);
        const auto rules = EvaluateMergedPhysicsRulesForComponent(store, ctx, reg);
        if (!rules.empty()) {
            anim_chain_.SyncNativePhysicsRules(reg, rules);
            ++healed;
        } else {
            anim_chain_.ClearPendingPhysicsRetries(comp);
        }
    }
    return healed;
}

size_t SpfUeRuntime::VerifyAndHealSectionVisibility(
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    uint64_t now_ms) {
    if (!backend_ || !cfg_.enable_zero_flicker_guard || store.IsGlobalPaused()) return 0;
    PruneDeadComponents();

    size_t healed = 0;
    for (auto& [comp, reg] : components_) {
        if (reg.matched_mod_id.empty()) continue;
        if (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world) continue;

        const auto cit = composited_sections_.find(comp);
        if (cit == composited_sections_.end() || cit->second.empty()) continue;

        std::vector<int> hidden_secs;
        hidden_secs.reserve(cit->second.size());
        for (const auto& [sec_idx, vis] : cit->second) {
            if (!vis && !transitions_.HasActiveFor(comp, sec_idx)) {
                hidden_secs.push_back(sec_idx);
            }
        }
        auto& vs = section_verify_state_[comp];
        if (hidden_secs.empty()) {
            vs.consecutive_drifts = 0;
            vs.logged_backoff = false;
            continue;
        }

        const bool freshly_bound =
            (reg.bound_time_ms != 0 && now_ms >= reg.bound_time_ms && (now_ms - reg.bound_time_ms) < 4000u);
        const uint64_t interval_ms = (vs.consecutive_drifts >= 5u) ? 600u : (freshly_bound ? 0u : 250u);
        if (interval_ms > 0u && vs.last_probe_ms != 0 && now_ms >= vs.last_probe_ms &&
            (now_ms - vs.last_probe_ms) < interval_ms) {
            continue;
        }
        vs.last_probe_ms = now_ms;

        std::sort(hidden_secs.begin(), hidden_secs.end());
        int drifted_sec = -1;
        bool any_query_ok = false;
        if (freshly_bound) {
            // During bounded post-bind verification, check ALL hidden sections so partial visibility-group
            // resets (e.g. Silver Palace SPAvatarPart_SkeletalMesh ShowInFightState) are caught on pass #1!
            for (int sec : hidden_secs) {
                bool actual_vis = false;
                if (backend_->QueryMaterialSectionVisible(comp, 0, sec, actual_vis)) {
                    any_query_ok = true;
                    if (actual_vis) {
                        drifted_sec = sec;
                        break;
                    }
                }
            }
        } else {
            const int probe_sec = hidden_secs[vs.probe_cursor % hidden_secs.size()];
            ++vs.probe_cursor;
            bool actual_vis = false;
            if (backend_->QueryMaterialSectionVisible(comp, 0, probe_sec, actual_vis)) {
                any_query_ok = true;
                if (actual_vis) drifted_sec = probe_sec;
            }
        }
        if (!any_query_ok) {
            continue; // Backend does not support live section visibility queries
        }
        if (drifted_sec < 0) {
            vs.consecutive_drifts = 0;
            vs.logged_backoff = false;
            continue;
        }
        const int probe_sec = drifted_sec;

        // Silent UE LODInfo wipe or PostLoad->OnRegister race detected! Re-apply ALL managed sections across ALL LODs.
        if (reg.matched_mod_ids.empty()) continue;
        ++vs.consecutive_drifts;
        ++total_section_heals_;
        ++healed;
        if (vs.consecutive_drifts == 1u) {
            SpfLogger::Instance().Log(
                LogLevel::Info, "UE54",
                "Healed section visibility drift on comp=0x%llX mod=%s (sec=%d reset to visible; re-applying all LODs)",
                static_cast<unsigned long long>(comp), reg.matched_mod_id.c_str(), probe_sec);
        } else if (vs.consecutive_drifts == 5u && !vs.logged_backoff) {
            vs.logged_backoff = true;
            SpfLogger::Instance().Log(
                LogLevel::Debug, "UE54",
                "Component comp=0x%llX mod=%s not holding hidden state yet (unregistered/empty LODInfo); backing off probe to 600ms",
                static_cast<unsigned long long>(comp), reg.matched_mod_id.c_str());
        }
        for (const auto& mid : reg.matched_mod_ids) {
            if (const ModProgram* prog = store.FindProgram(mid)) {
                ApplyComponentState(reg, *prog, store, env_ctx, nullptr, kDirtySections, true);
            }
        }
    }
    return healed;
}

void SpfUeRuntime::UpdateComponentPlayerPawnFlag(UeComponentHandle comp, bool is_player_pawn) {
    if (auto it = components_.find(comp); it != components_.end()) {
        it->second.is_player_pawn = is_player_pawn;
        it->second.role = ComputeComponentRole(
            it->second.source, is_player_pawn, it->second.actor_name,
            it->second.mesh_short_name, it->second.mesh_ue_path);
    }
}

void SpfUeRuntime::ApplyCommands(
    const std::vector<RuntimeCommand>& cmds,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    bool skip_hidden_continuous) {
    if (cmds.empty() || !backend_) return;

    // Zero-alloc 60Hz fast path: curve/spring ticks overwhelmingly emit 1-2 unscoped MorphsDirty/MaterialsDirty
    // commands for a single mod_id. Skip full-table PruneDeadComponents() & 3 unordered_maps on every 60Hz frame!
    {
        bool simple_single_mod = true;
        bool shared_flag = false;
        uint32_t fast_mask = 0u;
        const std::string& first_mod = cmds[0].mod_id;
        for (const auto& cmd : cmds) {
            if (!cmd.scope_key.empty() || cmd.mod_id != first_mod) {
                simple_single_mod = false;
                break;
            }
            if (cmd.kind == RuntimeCommand::Kind::MorphsDirty) {
                fast_mask |= (kDirtyMorphs | kDirtyAnimVars);
            } else if (cmd.kind == RuntimeCommand::Kind::MaterialsDirty) {
                fast_mask |= kDirtyMaterials;
            } else {
                simple_single_mod = false;
                break;
            }
            if (!cmd.interaction_only) shared_flag = true;
        }
        if (simple_single_mod && fast_mask != 0u) {
            const ModProgram* prog = store.FindProgram(first_mod);
            bool has_global_mat = false;
            if (prog && (fast_mask & kDirtyMaterials) != 0u) {
                for (const auto& mo : prog->material_overrides) {
                    if (mo.scope == RuleScope::Global) {
                        has_global_mat = true;
                        break;
                    }
                }
            }
            if (prog && prog->kind == ModKind::CharacterMod && !has_global_mat) {
                if (!shared_flag) {
                    const auto who = interaction_owners_.find(first_mod);
                    if (who != interaction_owners_.end()) {
                        auto target = components_.find(who->second);
                        if (target != components_.end() && target->second.HasMod(first_mod) &&
                            (target->second.source != EntitySource::Ui || cfg_.sync_ui_preview_with_world)) {
                            if (!backend_->IsComponentAlive(target->first)) {
                                OnComponentUnregistered(target->first);
                            } else if (skip_hidden_continuous && backend_->IsComponentHiddenFast(target->first)) {
                                target->second.slept_while_hidden = true;
                                target->second.deferred_hidden_dirty_mask |= fast_mask;
                                ++tick_perf_.hidden_skips;
                            } else {
                                uint32_t eff_mask = fast_mask;
                                if (target->second.slept_while_hidden) {
                                    eff_mask |= target->second.deferred_hidden_dirty_mask;
                                    target->second.deferred_hidden_dirty_mask = 0u;
                                    target->second.slept_while_hidden = false;
                                }
                                ApplyComponentState(target->second, *prog, store, env_ctx, nullptr, eff_mask, false);
                            }
                        }
                        return;
                    }
                }
                std::vector<UeComponentHandle> dead_fast;
                for (auto& [comp, reg] : components_) {
                    if (!reg.HasMod(first_mod)) continue;
                    if (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world) continue;
                    if (!backend_->IsComponentAlive(comp)) {
                        dead_fast.push_back(comp);
                        continue;
                    }
                    if (skip_hidden_continuous && backend_->IsComponentHiddenFast(comp)) {
                        reg.slept_while_hidden = true;
                        reg.deferred_hidden_dirty_mask |= fast_mask;
                        ++tick_perf_.hidden_skips;
                        continue;
                    }
                    uint32_t eff_mask = fast_mask;
                    if (reg.slept_while_hidden) {
                        eff_mask |= reg.deferred_hidden_dirty_mask;
                        reg.deferred_hidden_dirty_mask = 0u;
                        reg.slept_while_hidden = false;
                    }
                    ApplyComponentState(reg, *prog, store, env_ctx, nullptr, eff_mask, false);
                }
                for (UeComponentHandle dc : dead_fast) OnComponentUnregistered(dc);
                return;
            }
        }
    }
    PruneDeadComponents();

    std::unordered_map<std::string, uint32_t> dirty_mod_masks;
    std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> dirty_scoped_masks;
    bool global_physics_dirty = false;
    bool global_materials_dirty = false;
    bool global_attachments_dirty = false;
    bool mpc_dirty = false;
    std::unordered_map<std::string, PendingTransitionSpec> pending_tr_by_mod;
    PendingTransitionSpec global_pending_tr;

    // Coalescing a slider update with a drag must still refresh all copies.
    constexpr uint32_t shared = 1u << 31;
    auto record_dirty = [&](const RuntimeCommand& cmd, uint32_t bits) {
        if (!cmd.scope_key.empty()) {
            dirty_scoped_masks[cmd.mod_id][cmd.scope_key] |= bits;
        } else {
            dirty_mod_masks[cmd.mod_id] |= bits;
            if (!cmd.interaction_only) dirty_mod_masks[cmd.mod_id] |= shared;
        }
    };
    for (const auto& cmd : cmds) {
        if (cmd.kind == RuntimeCommand::Kind::RunTransition) {
            if (const TransitionDecl* tr = store.FindTransition(cmd.mod_id, cmd.target_id)) {
                const double dur = (cmd.duration_override > 0.0) ? cmd.duration_override : 0.5;
                const ModProgram* tr_prog = store.FindProgram(cmd.mod_id);
                if (tr_prog && tr_prog->kind == ModKind::LogicMod) {
                    // First/highest-priority global dissolve rule wins (never overwritten by lower priority!)
                    if (!global_pending_tr.decl) {
                        global_pending_tr.decl = tr;
                        global_pending_tr.duration = dur;
                    }
                } else {
                    pending_tr_by_mod.try_emplace(cmd.mod_id, PendingTransitionSpec{tr, dur});
                }
            }
        } else if (cmd.kind == RuntimeCommand::Kind::SectionsDirty) {
            record_dirty(cmd, kDirtySections | kDirtyMorphs | kDirtyMaterials);
        } else if (cmd.kind == RuntimeCommand::Kind::MorphsDirty) {
            record_dirty(cmd, kDirtyMorphs | kDirtyAnimVars);
        } else if (cmd.kind == RuntimeCommand::Kind::MaterialsDirty) {
            record_dirty(cmd, kDirtyMaterials);
            if (const ModProgram* p = store.FindProgram(cmd.mod_id)) {
                for (const auto& mo : p->material_overrides) {
                    if (mo.scope == RuleScope::Global) {
                        global_materials_dirty = true;
                        break;
                    }
                }
            }
        } else if (cmd.kind == RuntimeCommand::Kind::AttachmentsDirty) {
            record_dirty(cmd, kDirtyAttachments);
            if (const ModProgram* p = store.FindProgram(cmd.mod_id)) {
                if (p->has_global_attachments) {
                    global_attachments_dirty = true;
                }
            }
        } else if (cmd.kind == RuntimeCommand::Kind::PhysicsDirty) {
            record_dirty(cmd, kDirtyPhysics);
            if (const ModProgram* p = store.FindProgram(cmd.mod_id)) {
                // Only trigger world-wide physics sweep if this mod actually declares global physics rules!
                if (p->has_global_physics_rules) {
                    global_physics_dirty = true;
                }
            }
        } else if (cmd.kind == RuntimeCommand::Kind::MpcDirty) {
            mpc_dirty = true;
        } else if (cmd.kind == RuntimeCommand::Kind::AnimationsDirty) {
            record_dirty(cmd, kDirtyAnimations);
        } else if (cmd.kind == RuntimeCommand::Kind::PlayAnim || cmd.kind == RuntimeCommand::Kind::StopAnim) {
            const ModProgram* prog = store.FindProgram(cmd.mod_id);
            if (!prog) continue;
            const auto expanded_anims = ExpandAnimWithSyncs(*prog, cmd.target_id);
            if (expanded_anims.empty()) continue;
            const ModRuntimeState* st = store.FindState(prog->mod_id);
            auto eval_when_for_comp = [&](const AnimationDecl& anim, const UeRegisteredComponent& reg) -> bool {
                if (anim.when_expr.IsEmpty() || !st) return true;
                ExprEvalContext actx = env_ctx;
                reg.PopulateTargetContext(actx);
                actx.vars = st->effective.data();
                actx.var_count = st->effective.size();
                actx.interacts = st->interact_states.data();
                actx.interact_count = st->interact_states.size();
                actx.anims = st->anim_states.data();
                actx.anim_count = st->anim_states.size();
                double gv = 0.0;
                std::string err;
                return EvalExpression(anim.when_expr, actx, gv, err) && (std::fabs(gv) >= 1e-12);
            };
            auto eval_rate = [&](const AnimationDecl& anim) -> float {
                float rate = static_cast<float>(anim.play_rate);
                if (!anim.speed_expr.IsEmpty() && st) {
                    ExprEvalContext actx = env_ctx;
                    actx.vars = st->effective.data();
                    actx.var_count = st->effective.size();
                    actx.interacts = st->interact_states.data();
                    actx.interact_count = st->interact_states.size();
                    actx.anims = st->anim_states.data();
                    actx.anim_count = st->anim_states.size();
                    double sv = anim.play_rate;
                    std::string err;
                    if (EvalExpression(anim.speed_expr, actx, sv, err) && std::isfinite(sv) && sv > 0.0) {
                        rate = static_cast<float>(std::clamp(sv, 0.05, 10.0));
                    }
                }
                return rate;
            };
            for (const auto& [comp, reg] : components_) {
                if (!reg.HasMod(cmd.mod_id)) continue;
                if (cmd.interaction_only) {
                    const auto who = interaction_owners_.find(cmd.mod_id);
                    if (who != interaction_owners_.end() && who->second != comp) continue;
                }
                if (cmd.kind == RuntimeCommand::Kind::PlayAnim) {
                    if (store.IsGlobalPaused() || reg.is_poseable_mesh ||
                        (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world)) continue;
                    // Gate root animation FIRST: if root's cutscene/when= fails for this component,
                    // never trigger its sync_anim companions either!
                    const AnimationDecl& root_anim = *expanded_anims.front();
                    if (((reg.source == EntitySource::Cutscene || env_ctx.game_in_cutscene) && !root_anim.allow_in_cutscene) ||
                        !eval_when_for_comp(root_anim, reg)) {
                        continue;
                    }
                    // Build batch of eligible animations (BFS respecting intermediate parent when_expr gates)
                    std::vector<const AnimationDecl*> batch;
                    std::unordered_set<std::string> batch_ids;
                    auto find_anim_ptr = [&](const std::string& key) -> const AnimationDecl* {
                        const std::string low = ToLowerAscii(key);
                        auto it = prog->anim_to_index.find(low);
                        if (it == prog->anim_to_index.end() && low.size() > 9 && low.compare(0, 9, "animation") == 0) {
                            it = prog->anim_to_index.find(low.substr(9));
                        }
                        if (it == prog->anim_to_index.end()) return nullptr;
                        const size_t idx = static_cast<size_t>(it->second);
                        return idx < prog->animations.size() ? &prog->animations[idx] : nullptr;
                    };
                    batch.push_back(&root_anim);
                    batch_ids.insert(root_anim.id);
                    for (size_t bi = 0; bi < batch.size(); ++bi) {
                        for (const auto& sid : batch[bi]->sync_anims) {
                            const AnimationDecl* next_a = find_anim_ptr(sid);
                            if (!next_a || !batch_ids.insert(next_a->id).second) continue;
                            if ((reg.source == EntitySource::Cutscene || env_ctx.game_in_cutscene) && !next_a->allow_in_cutscene) continue;
                            if (!eval_when_for_comp(*next_a, reg)) continue;
                            batch.push_back(next_a);
                        }
                    }

                    for (const AnimationDecl* anim_ptr : batch) {
                        const auto& anim = *anim_ptr;
                        if (anim.ue_asset_path.empty()) continue;
                        const UeComponentHandle target_comp =
                            ResolveTargetMeshComp(comp, anim.target_component, true);
                        if (target_comp == 0) continue;
                        const float rate = eval_rate(anim);
                        auto& list = owned_animations_[comp];
                        // Stop any stale entry for this exact (mod_id, id) that previously played on a DIFFERENT target_comp
                        for (auto pit = list.begin(); pit != list.end(); ) {
                            const UeComponentHandle pit_comp = pit->target_comp ? pit->target_comp : comp;
                            if (pit->mod_id == prog->mod_id && pit->id == anim.id && pit_comp != target_comp) {
                                if (backend_->IsComponentAlive(pit_comp)) {
                                    backend_->StopCharacterAnimationAsset(pit_comp, pit->path, pit->blend_out);
                                }
                                pit = list.erase(pit);
                            } else {
                                ++pit;
                            }
                        }
                        // Preempt ONLY conflicting OwnedAnimation on the same (target_comp, slot_name):
                        //   - Exempt same Montage asset (allows in-place Montage_JumpToSection without blend pop!)
                        //   - Exempt active co-synced partners in this exact batch (prevents self-preemption on LeaderPose fallback!)
                        for (auto pit = list.begin(); pit != list.end(); ) {
                            const UeComponentHandle pit_comp = pit->target_comp ? pit->target_comp : comp;
                            const bool same_montage = (pit->path == anim.ue_asset_path);
                            const bool same_sync_batch = (pit->mod_id == prog->mod_id && batch_ids.count(pit->id) > 0);
                            if (pit_comp == target_comp &&
                                EqualsIgnoreCase(pit->slot_name, anim.slot_name) &&
                                !same_montage && !same_sync_batch) {
                                if (backend_->IsComponentAlive(pit_comp)) {
                                    backend_->StopCharacterAnimationAsset(pit_comp, pit->path, pit->blend_out);
                                }
                                pit = list.erase(pit);
                            } else {
                                ++pit;
                            }
                        }
                        auto it = std::find_if(list.begin(), list.end(), [&](const OwnedAnimation& a) {
                            const UeComponentHandle ac = a.target_comp ? a.target_comp : comp;
                            return ac == target_comp && a.path == anim.ue_asset_path &&
                                   EqualsIgnoreCase(a.slot_name, anim.slot_name);
                        });
                        OwnedAnimation owned{prog->mod_id, anim.id, anim.ue_asset_path, anim.slot_name,
                                             anim.section_name, target_comp,
                                             static_cast<float>(anim.blend_out), rate};
                        if (it == list.end()) list.push_back(std::move(owned));
                        else *it = std::move(owned);
                        backend_->PlayCharacterAnimationAsset(
                            target_comp, anim.ue_asset_path, anim.mode, anim.slot_name, anim.loop,
                            rate, static_cast<float>(anim.blend_in), static_cast<float>(anim.blend_out),
                            anim.phase, anim.section_name);
                    }
                } else {
                    for (const AnimationDecl* anim_ptr : expanded_anims) {
                        const auto& anim = *anim_ptr;
                        if (anim.ue_asset_path.empty()) continue;
                        auto playing = owned_animations_.find(comp);
                        if (playing == owned_animations_.end()) break;
                        auto& list = playing->second;
                        // Match strictly by (mod_id, id, path) so multi-section / stacked animations never kill each other!
                        auto it = std::find_if(list.begin(), list.end(), [&](const OwnedAnimation& a) {
                            return a.mod_id == prog->mod_id && a.id == anim.id && a.path == anim.ue_asset_path;
                        });
                        if (it == list.end()) continue;
                        const UeComponentHandle stop_comp = it->target_comp ? it->target_comp : comp;
                        list.erase(it);
                        if (list.empty()) owned_animations_.erase(playing);
                        if (stop_comp != 0 && backend_->IsComponentAlive(stop_comp)) {
                            backend_->StopCharacterAnimationAsset(stop_comp, anim.ue_asset_path, static_cast<float>(anim.blend_out));
                        }
                    }
                }
            }
        }
    }

    for (const auto& [mod_id, mask] : dirty_mod_masks) {
        const ModProgram* prog = store.FindProgram(mod_id);
        if (!prog || prog->kind != ModKind::CharacterMod) continue;
        if (!(mask & shared)) {
            const auto who = interaction_owners_.find(mod_id);
            if (who != interaction_owners_.end()) {
                auto target = components_.find(who->second);
                if (target != components_.end() && target->second.HasMod(mod_id) &&
                    (target->second.source != EntitySource::Ui || cfg_.sync_ui_preview_with_world)) {
                    ApplyComponentState(target->second, *prog, store, env_ctx, nullptr, mask & kDirtyAll, false);
                }
                continue;
            }
        }
        const PendingTransitionSpec* mod_tr = nullptr;
        if (auto tit = pending_tr_by_mod.find(mod_id); tit != pending_tr_by_mod.end()) {
            mod_tr = &tit->second;
        } else if (global_pending_tr.decl != nullptr) {
            mod_tr = &global_pending_tr;
        }
        const uint32_t dmask = mask & kDirtyAll;
        const bool continuous_only_mask = (dmask & ~(kDirtyMorphs | kDirtyAnimVars | kDirtyMaterials)) == 0u;
        // Snapshot keys so re-entrant UE callbacks (e.g. SpawnAndAttachMesh) can NEVER invalidate iterators!
        std::vector<UeComponentHandle> comp_keys;
        comp_keys.reserve(components_.size());
        for (const auto& [comp, _] : components_) comp_keys.push_back(comp);
        for (UeComponentHandle comp : comp_keys) {
            auto cit = components_.find(comp);
            if (cit == components_.end()) continue;
            auto& reg = cit->second;
            if (!reg.HasMod(mod_id)) continue;
            if (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world) continue;
            if (skip_hidden_continuous && continuous_only_mask && backend_->IsComponentHiddenFast(comp)) {
                reg.slept_while_hidden = true;
                reg.deferred_hidden_dirty_mask |= dmask;
                ++tick_perf_.hidden_skips;
                continue;
            }
            uint32_t eff_mask = dmask;
            if (reg.slept_while_hidden) {
                eff_mask |= reg.deferred_hidden_dirty_mask;
                reg.deferred_hidden_dirty_mask = 0u;
                reg.slept_while_hidden = false;
            }
            // UI preview intentionally skips dissolve transitions when rule specifies target.source != "ui"
            const PendingTransitionSpec* use_tr =
                (mod_tr != nullptr && mod_tr->decl != nullptr && reg.source != EntitySource::Ui) ? mod_tr : nullptr;
            ApplyComponentState(reg, *prog, store, env_ctx, use_tr, eff_mask, false);
        }
    }

    for (const auto& [mod_id, scope_map] : dirty_scoped_masks) {
        const ModProgram* prog = store.FindProgram(mod_id);
        if (!prog || prog->kind != ModKind::CharacterMod) continue;
        const PendingTransitionSpec* mod_tr = nullptr;
        if (auto tit = pending_tr_by_mod.find(mod_id); tit != pending_tr_by_mod.end()) {
            mod_tr = &tit->second;
        } else if (global_pending_tr.decl != nullptr) {
            mod_tr = &global_pending_tr;
        }
        std::vector<UeComponentHandle> comp_keys;
        comp_keys.reserve(components_.size());
        for (const auto& [comp, _] : components_) comp_keys.push_back(comp);
        for (UeComponentHandle comp : comp_keys) {
            auto cit = components_.find(comp);
            if (cit == components_.end()) continue;
            auto& reg = cit->second;
            if (!reg.HasMod(mod_id)) continue;
            if (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world) continue;
            const std::string skey = reg.ComputeInstanceScopeKey(prog->instance_scope);
            const auto smit = scope_map.find(skey);
            if (smit == scope_map.end()) continue;
            const PendingTransitionSpec* use_tr =
                (mod_tr != nullptr && mod_tr->decl != nullptr && reg.source != EntitySource::Ui) ? mod_tr : nullptr;
            ApplyComponentState(reg, *prog, store, env_ctx, use_tr, smit->second & kDirtyAll, false);
        }
    }

    if (global_materials_dirty && !store.IsGlobalPaused()) {
        std::vector<UeComponentHandle> comp_keys;
        comp_keys.reserve(components_.size());
        for (const auto& [comp, _] : components_) comp_keys.push_back(comp);
        for (UeComponentHandle comp : comp_keys) {
            auto cit = components_.find(comp);
            if (cit == components_.end()) continue;
            auto& reg = cit->second;
            if (cfg_.material_mods_only && reg.matched_mod_ids.empty()) continue;
            if (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world) continue;
            ExprEvalContext ctx = env_ctx;
            reg.PopulateTargetContext(ctx);
            const auto rules = store.EvaluateGlobalMaterialRulesForMods(ctx, reg.matched_mod_ids);
            ApplyGlobalMaterialRulesToComponent(reg, rules);
        }
    }

    if (global_physics_dirty && store.HasPhysicsRules() && !store.IsGlobalPaused()) {
        anim_chain_.ResetNonMatchingPhysicsCache();
        bool any_unlock_active = false;
        std::vector<UeComponentHandle> comp_keys;
        comp_keys.reserve(components_.size());
        for (const auto& [comp, _] : components_) comp_keys.push_back(comp);
        for (UeComponentHandle comp : comp_keys) {
            auto cit = components_.find(comp);
            if (cit == components_.end()) continue;
            auto& reg = cit->second;
            if (reg.is_poseable_mesh || (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world)) continue;
            ExprEvalContext ctx = env_ctx;
            reg.PopulateTargetContext(ctx);
            const auto rules = EvaluateMergedPhysicsRulesForComponent(store, ctx, reg);
            for (const auto& r : rules) {
                if (r.unlock_excluded) any_unlock_active = true;
            }
            anim_chain_.SyncNativePhysicsRules(reg, rules, true);
        }
        if (!any_unlock_active && backend_) {
            const auto unlocked_comps = anim_chain_.ConsumeCdoUnlockedComponents();
            backend_->RestoreUnlockedExcludedPhysicsBones();
            for (UeComponentHandle uc : unlocked_comps) {
                if (components_.count(uc) > 0 && backend_->IsComponentAlive(uc)) {
                    backend_->ReinitPostProcessAnimInstance(uc);
                }
            }
        }
    }

    if (global_attachments_dirty && store.HasGlobalAttachments() && !store.IsGlobalPaused()) {
        std::vector<UeComponentHandle> comp_keys;
        comp_keys.reserve(components_.size());
        for (const auto& [comp, _] : components_) comp_keys.push_back(comp);
        for (UeComponentHandle comp : comp_keys) {
            auto cit = components_.find(comp);
            if (cit == components_.end()) continue;
            auto& reg = cit->second;
            if (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world) continue;
            ExprEvalContext ctx = env_ctx;
            reg.PopulateTargetContext(ctx);
            const auto evals = store.EvaluateGlobalAttachments(ctx);
            SyncGlobalAttachmentsForComponent(reg, evals);
        }
    }

    if (mpc_dirty && !store.IsGlobalPaused()) {
        SyncMpcOverrides(store, env_ctx, false);
    }
}

void SpfUeRuntime::StepFrame(double dt) {
    if (!backend_ || dt <= 0.0) return;
    const auto outputs = transitions_.Step(dt);
    for (const auto& out : outputs) {
        if (!backend_->IsComponentAlive(out.component)) {
            transitions_.CancelComponent(out.component);
            continue;
        }
        if (out.visibility_changed) {
            backend_->SetMaterialSectionVisible(out.component, 0, out.section_index, out.effective_visible);
            composited_sections_[out.component][out.section_index] = out.effective_visible;
        }
        if (!out.progress_param.empty()) {
            backend_->SetMaterialScalarParam(
                out.component, out.section_index, out.progress_param, static_cast<float>(out.param_value));
        }
        if (out.finished && !out.dissolve_parent_path.empty()) {
            // Restore original MaterialInstance AND re-apply any active mod/global overrides on this slot!
            if (auto cit = components_.find(out.component); cit != components_.end()) {
                RecompositeMaterialSlot(cit->second, out.section_index);
            } else {
                backend_->RestoreMaterialSlot(out.component, out.section_index);
            }
        }
    }
}

void SpfUeRuntime::RecountActiveGroundTraces() {
    size_t cnt = 0;
    size_t active_unpaused_cnt = 0;
    uint32_t min_ms = 500u;
    for (const auto& [_, recs] : attachments_) {
        for (const auto& rec : recs) {
            // Also count hidden-paused non-ground-traced Niagara so it wakes up when its parent unhides!
            if (rec.is_niagara && rec.visible && (rec.ground_trace_enabled || rec.hidden_paused) &&
                rec.child_component != 0) {
                ++cnt;
                if (rec.ground_trace_enabled && !rec.hidden_paused) {
                    ++active_unpaused_cnt;
                    const uint32_t iv = static_cast<uint32_t>(
                        std::clamp(std::lround(static_cast<double>(rec.ground_trace_interval) * 1000.0), 16L, 500L));
                    if (iv < min_ms) min_ms = iv;
                }
            }
        }
    }
    active_ground_trace_count_ = cnt;
    // When every tracked Niagara sits on a hidden/pooled actor, poll at 4Hz (250ms) to detect unhide
    // instead of waking the GameThread at 20-62Hz!
    min_ground_trace_interval_ms_ = (active_unpaused_cnt > 0) ? min_ms : ((cnt > 0) ? 250u : 50u);
}

void SpfUeRuntime::RunSingleGroundTrace(
    UeComponentHandle parent_comp,
    UeAttachmentRuntimeRecord& rec,
    bool force_push) {
    if (!backend_ || !rec.is_niagara || !rec.ground_trace_enabled || rec.child_component == 0) return;
    NiagaraGroundTraceResult res;
    if (!backend_->TraceNiagaraGround(
            parent_comp, rec.child_component, rec.ground_trace_offset, rec.ground_trace_dist, res) ||
        !res.traced) {
        return;
    }

    const bool has_changed =
        force_push || !rec.ground_trace_initialized || (res.has_ground != rec.last_has_ground);
    if (has_changed) {
        backend_->SetNiagaraScalarParam(rec.child_component, "User.SpfHasGround", res.has_ground ? 1.0f : 0.0f);
    }
    if (res.has_ground) {
        const bool z_changed =
            force_push || !rec.ground_trace_initialized || !rec.last_has_ground ||
            std::fabs(res.ground_offset_z - rec.last_ground_offset_z) > 0.25f;
        if (z_changed) {
            backend_->SetNiagaraScalarParam(rec.child_component, "User.SpfGroundOffsetZ", res.ground_offset_z);
            rec.last_ground_offset_z = res.ground_offset_z;
        }
        const float dot =
            res.ground_normal[0] * rec.last_ground_normal[0] +
            res.ground_normal[1] * rec.last_ground_normal[1] +
            res.ground_normal[2] * rec.last_ground_normal[2];
        const bool nrm_changed =
            force_push || !rec.ground_trace_initialized || !rec.last_has_ground ||
            dot < 0.9995f ||
            std::fabs(res.ground_normal[0] - rec.last_ground_normal[0]) > 0.005f ||
            std::fabs(res.ground_normal[1] - rec.last_ground_normal[1]) > 0.005f ||
            std::fabs(res.ground_normal[2] - rec.last_ground_normal[2]) > 0.005f;
        if (nrm_changed) {
            backend_->SetNiagaraVectorParam(
                rec.child_component, "User.SpfGroundNormal",
                res.ground_normal[0], res.ground_normal[1], res.ground_normal[2]);
            rec.last_ground_normal = res.ground_normal;
        }
    }
    rec.last_has_ground = res.has_ground;
    rec.ground_trace_initialized = true;
}

void SpfUeRuntime::StepNiagaraGroundTraces(double dt) {
    if (!backend_ || dt <= 0.0 || active_ground_trace_count_ == 0) return;
    ScopedUsAccum trace_timer(tick_perf_.trace_us);
    const double safe_dt = std::clamp(dt, 0.0, 0.25);
    bool pruned_any = false;
    size_t traces_this_tick = 0;
    constexpr size_t kMaxTracesPerTick = 4u;
    std::vector<UeComponentHandle> dead_parents;

    // Collect parent handles in a flat list so round-robin ground_trace_cursor_ prevents >4 emitter starvation!
    std::vector<UeComponentHandle> parent_keys;
    parent_keys.reserve(attachments_.size());
    for (const auto& [pc, _] : attachments_) parent_keys.push_back(pc);
    const size_t np = parent_keys.size();
    const size_t start_pi = (np > 0) ? (ground_trace_cursor_ % np) : 0u;

    for (size_t step = 0; step < np; ++step) {
        const UeComponentHandle parent_comp = parent_keys[(start_pi + step) % np];
        auto it = attachments_.find(parent_comp);
        if (it == attachments_.end()) continue;
        auto& recs = it->second;
        if (!backend_->IsComponentAlive(parent_comp)) {
            dead_parents.push_back(parent_comp);
            pruned_any = true;
            continue;
        }
        const bool parent_hidden = backend_->IsComponentHiddenFast(parent_comp);
        for (auto rit = recs.begin(); rit != recs.end(); ) {
            auto& rec = *rit;
            if (!rec.is_niagara || !rec.visible || rec.child_component == 0) {
                ++rit;
                continue;
            }
            if (!backend_->IsComponentAlive(rec.child_component)) {
                global_niagara_param_cache_.erase(rec.child_component);
                rit = recs.erase(rit);
                pruned_any = true;
                continue;
            }
            // Pooled/hidden parent actor (e.g. BP_*_Ultimate / PlotActor / benched character):
            // Pause Niagara simulation & skip 20Hz LineTraceSingle completely; wake immediately on unhide!
            if (parent_hidden) {
                if (!rec.hidden_paused) {
                    backend_->SetNiagaraVisible(rec.child_component, false);
                    rec.hidden_paused = true;
                    rec.ground_trace_accum = 0.0;
                    rec.ground_trace_initialized = false;
                    pruned_any = true;
                }
                ++tick_perf_.hidden_skips;
                ++rit;
                continue;
            } else if (rec.hidden_paused) {
                backend_->SetNiagaraVisible(rec.child_component, true);
                rec.hidden_paused = false;
                rec.ground_trace_accum = 0.0;
                pruned_any = true;
                if (rec.ground_trace_enabled && traces_this_tick < kMaxTracesPerTick) {
                    RunSingleGroundTrace(parent_comp, rec, true);
                    ++traces_this_tick;
                }
                ++rit;
                continue;
            }
            if (!rec.ground_trace_enabled) {
                ++rit;
                continue;
            }
            rec.ground_trace_accum += safe_dt;
            const double interval = std::clamp(static_cast<double>(rec.ground_trace_interval), 0.01, 2.0);
            if ((!rec.ground_trace_initialized || (rec.ground_trace_accum + 1e-6) >= interval) &&
                traces_this_tick < kMaxTracesPerTick) {
                rec.ground_trace_accum = 0.0;
                RunSingleGroundTrace(parent_comp, rec, false);
                ++traces_this_tick;
            }
            ++rit;
        }
        if (recs.empty()) {
            attachments_.erase(it);
        }
    }
    if (np > 1) {
        ground_trace_cursor_ = (start_pi + 1u) % np;
    }
    for (UeComponentHandle dp : dead_parents) {
        OnComponentUnregistered(dp);
    }
    if (pruned_any) {
        RecountActiveGroundTraces();
    }
}

void SpfUeRuntime::CollectComponentVisibilitySummary(
    size_t& out_visible, size_t& out_hidden, size_t& out_niagara_paused) const {
    out_visible = 0;
    out_hidden = 0;
    out_niagara_paused = 0;
    for (const auto& [comp, _] : components_) {
        if (backend_ && backend_->IsComponentHiddenFast(comp)) ++out_hidden;
        else ++out_visible;
    }
    for (const auto& [_, recs] : attachments_) {
        for (const auto& rec : recs) {
            if (rec.is_niagara && rec.hidden_paused) ++out_niagara_paused;
        }
    }
}

void SpfUeRuntime::DrainDeferredLifecycleCleanups() {
    if (!backend_) {
        pending_destroy_attachments_.clear();
        pending_ppabp_restores_.clear();
        pending_sibling_anim_stops_.clear();
        pending_sibling_zero_resets_.clear();
        return;
    }
    if (!pending_destroy_attachments_.empty()) {
        std::vector<DeferredDestroyAttachment> to_destroy;
        to_destroy.swap(pending_destroy_attachments_);
        for (const auto& item : to_destroy) {
            if (item.child == 0) continue;
            global_niagara_param_cache_.erase(item.child);
            if (item.is_niagara) backend_->DestroyNiagara(item.child);
            else backend_->DestroyAttachment(item.child);
        }
    }
    if (!pending_ppabp_restores_.empty()) {
        std::vector<DeferredPpabpRestore> to_restore;
        to_restore.swap(pending_ppabp_restores_);
        for (const auto& item : to_restore) {
            if (item.comp == 0 || item.anim_inst == 0) continue;
            // Only restore original OverridePostProcessAnimBP if the newly bound mesh did NOT mount its own author PPABP!
            if (!anim_chain_.HasPrimaryAuthorLayer(item.comp) && backend_->IsComponentAlive(item.comp)) {
                backend_->DestroySecondaryAnimInstance(item.comp, item.anim_inst);
            }
        }
    }
    if (!pending_sibling_anim_stops_.empty()) {
        std::vector<DeferredSiblingAnimStop> to_stop;
        to_stop.swap(pending_sibling_anim_stops_);
        for (const auto& item : to_stop) {
            if (item.target_comp == 0 || !backend_->IsComponentAlive(item.target_comp)) continue;
            bool reowned = false;
            for (const auto& [_, olist] : owned_animations_) {
                for (const auto& oa : olist) {
                    if (oa.target_comp == item.target_comp && oa.path == item.path) {
                        reowned = true;
                        break;
                    }
                }
                if (reowned) break;
            }
            if (!reowned) {
                backend_->StopCharacterAnimationAsset(item.target_comp, item.path, item.blend_out);
            }
        }
    }
    if (!pending_sibling_zero_resets_.empty()) {
        std::vector<DeferredSiblingZeroReset> to_zero;
        to_zero.swap(pending_sibling_zero_resets_);
        for (const auto& item : to_zero) {
            if (item.target_comp == 0 || !backend_->IsComponentAlive(item.target_comp)) continue;
            auto is_morph_reowned = [&](const std::string& mname) -> bool {
                for (const auto& [owner_comp, sib] : last_sibling_targets_) {
                    if (sib.face_morph_comp != item.target_comp && sib.hair_morph_comp != item.target_comp) continue;
                    const auto lit = last_applied_by_mod_.find(owner_comp);
                    if (lit == last_applied_by_mod_.end()) continue;
                    for (const auto& [_, ms] : lit->second) {
                        if (sib.face_morph_comp == item.target_comp && ms.face_morph_values.count(mname) > 0) return true;
                        if (sib.hair_morph_comp == item.target_comp && ms.hair_morph_values.count(mname) > 0) return true;
                    }
                }
                return false;
            };
            auto is_sc_reowned = [&](const std::string& pname) -> bool {
                for (const auto& [owner_comp, sib] : last_sibling_targets_) {
                    if (sib.face_anim_comp != item.target_comp && sib.hair_anim_comp != item.target_comp) continue;
                    const auto lit = last_applied_by_mod_.find(owner_comp);
                    if (lit == last_applied_by_mod_.end()) continue;
                    for (const auto& [_, ms] : lit->second) {
                        if (sib.face_anim_comp == item.target_comp && ms.face_anim_vars.count(pname) > 0) return true;
                        if (sib.hair_anim_comp == item.target_comp && ms.hair_anim_vars.count(pname) > 0) return true;
                    }
                }
                return false;
            };
            auto is_vec_reowned = [&](const std::string& pname) -> bool {
                for (const auto& [owner_comp, sib] : last_sibling_targets_) {
                    if (sib.face_anim_comp != item.target_comp && sib.hair_anim_comp != item.target_comp) continue;
                    const auto lit = last_applied_by_mod_.find(owner_comp);
                    if (lit == last_applied_by_mod_.end()) continue;
                    for (const auto& [_, ms] : lit->second) {
                        if (sib.face_anim_comp == item.target_comp && ms.face_anim_vec_vars.count(pname) > 0) return true;
                        if (sib.hair_anim_comp == item.target_comp && ms.hair_anim_vec_vars.count(pname) > 0) return true;
                    }
                }
                return false;
            };
            for (const auto& mn : item.morph_names) {
                if (!is_morph_reowned(mn)) backend_->SetMorphTargetWeight(item.target_comp, mn, 0.0f);
            }
            for (const auto& pn : item.scalar_var_names) {
                if (!is_sc_reowned(pn)) backend_->SetAnimInstanceScalarProperty(item.target_comp, pn, 0.0);
            }
            for (const auto& pn : item.vec_var_names) {
                if (!is_vec_reowned(pn)) backend_->SetAnimInstanceVectorProperty(item.target_comp, pn, 0.0f, 0.0f, 0.0f);
            }
        }
    }
}

void SpfUeRuntime::SyncMpcOverrides(
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    bool continuous_only) {
    if (!backend_ || store.IsGlobalPaused()) return;
    if (continuous_only ? !store.HasContinuousMpcOverrides() : !store.HasMpcOverrides()) return;
    const auto overrides = store.EvaluateActiveMpcOverrides(env_ctx, continuous_only);
    // overrides is sorted descending by priority: first-claim per (mpc_path, param_name) wins!
    std::unordered_set<std::string> claimed_scalars;
    std::unordered_set<std::string> claimed_vectors;
    auto make_mpc_key = [](const std::string& path, const std::string& pname) {
        return ToLowerAscii(path) + "\x1f" + ToLowerAscii(pname);
    };
    for (const auto& ov : overrides) {
        for (const auto& [pname, val] : ov.scalars) {
            if (overrides.size() == 1 || claimed_scalars.insert(make_mpc_key(ov.mpc_asset_path, pname)).second) {
                backend_->SetMpcScalarParam(ov.mpc_asset_path, pname, val);
            }
        }
        for (const auto& [pname, rgba] : ov.vectors) {
            if (overrides.size() == 1 || claimed_vectors.insert(make_mpc_key(ov.mpc_asset_path, pname)).second) {
                backend_->SetMpcVectorParam(ov.mpc_asset_path, pname, rgba[0], rgba[1], rgba[2], rgba[3]);
            }
        }
    }
}

void SpfUeRuntime::ApplyCameraAntiFade(bool disable_fade, bool force_reassert) {
    if (!backend_) return;
    if (disable_fade) {
        camera_fade_disabled_applied_ = true;
        if (force_reassert) {
            backend_->InvalidateAntiFadeMpcCache();
        }
        backend_->ApplyNativeCameraAntiFade(true);
        for (const auto& rule : anti_fade_profile_.mpc_scalars) {
            if (!rule.asset_path.empty() && !rule.param_name.empty()) {
                backend_->SetMpcScalarParam(rule.asset_path, rule.param_name, rule.disable_value);
            }
        }
        // We just pushed every MPC rule above; clear any reapply flag raised inside ApplyNativeCameraAntiFade(true)
        // so immediate steady-state ReassertCameraAntiFade() calls incur zero redundant MPC writes.
        backend_->ConsumeAntiFadeMpcNeedsReapply();
    } else if (camera_fade_disabled_applied_) {
        camera_fade_disabled_applied_ = false;
        backend_->ApplyNativeCameraAntiFade(false);
        for (const auto& rule : anti_fade_profile_.mpc_scalars) {
            if (!rule.asset_path.empty() && !rule.param_name.empty()) {
                backend_->SetMpcScalarParam(rule.asset_path, rule.param_name, rule.restore_value);
            }
        }
    }
}

void SpfUeRuntime::ReassertCameraAntiFade() {
    if (!backend_) return;
    if (!camera_fade_disabled_applied_) {
        ApplyCameraAntiFade(true);
        return;
    }
    // Lightweight periodic re-assert: skip redundant 5x MPC string-key lookups when already applied in this world,
    // UNLESS ApplyNativeCameraAntiFade(true) just discovered & patched a late-spawned game system (e.g. SPRoleManagerSystem)
    // that had overwritten MPC_Weather during map load!
    backend_->ApplyNativeCameraAntiFade(true);
    if (backend_->ConsumeAntiFadeMpcNeedsReapply()) {
        for (const auto& rule : anti_fade_profile_.mpc_scalars) {
            if (!rule.asset_path.empty() && !rule.param_name.empty()) {
                backend_->SetMpcScalarParam(rule.asset_path, rule.param_name, rule.disable_value);
            }
        }
    }
}

void SpfUeRuntime::ApplyHideUid(bool hide_uid, bool force_rescan) {
    if (!backend_) return;
    if (hide_uid) {
        hide_uid_applied_ = true;
        backend_->ApplyNativeHideUid(true, force_rescan);
    } else if (hide_uid_applied_) {
        hide_uid_applied_ = false;
        backend_->ApplyNativeHideUid(false, false);
    }
}

void SpfUeRuntime::ReassertHideUid(bool force_rescan) {
    if (!backend_) return;
    if (!hide_uid_applied_) {
        ApplyHideUid(true, true);
        return;
    }
    backend_->ApplyNativeHideUid(true, force_rescan);
}

namespace {

uint8_t ButtonMaskFromName(std::string_view btn) {
    if (EqualsIgnoreCase(btn, "right") || EqualsIgnoreCase(btn, "rmb")) return 2u;
    if (EqualsIgnoreCase(btn, "middle") || EqualsIgnoreCase(btn, "mmb")) return 4u;
    return 1u; // default left
}

bool IsButtonDown(const MouseInputSnapshot& m, std::string_view btn) {
    if (EqualsIgnoreCase(btn, "right") || EqualsIgnoreCase(btn, "rmb")) return m.rmb;
    if (EqualsIgnoreCase(btn, "middle") || EqualsIgnoreCase(btn, "mmb")) return m.mmb;
    return m.lmb;
}

float ClosestPointOnSegment2D(
    float px, float py,
    float ax, float ay,
    float bx, float by,
    float& out_t) {
    const float abx = bx - ax;
    const float aby = by - ay;
    const float len2 = abx * abx + aby * aby;
    if (len2 < 1e-6f) {
        out_t = 0.5f;
        return std::hypot(px - ax, py - ay);
    }
    const float t = std::clamp(((px - ax) * abx + (py - ay) * aby) / len2, 0.0f, 1.0f);
    out_t = t;
    const float cx = ax + abx * t;
    const float cy = ay + aby * t;
    return std::hypot(px - cx, py - cy);
}

} // namespace

uint8_t SpfUeRuntime::TickPointerInteracts(
    const MouseInputSnapshot& mouse,
    bool allow_capture,
    SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    std::vector<RuntimeCommand>& out_cmds) {
    if (interaction_generation_ != store.Generation()) {
        active_drag_mod_.clear();
        active_drag_id_.clear();
        active_drag_comp_ = 0;
        interaction_owners_.clear();
        interaction_generation_ = store.Generation();
    }
    const bool prev_l = prev_lmb_, prev_r = prev_rmb_, prev_m = prev_mmb_;
    prev_lmb_ = mouse.lmb;
    prev_rmb_ = mouse.rmb;
    prev_mmb_ = mouse.mmb;

    auto to_frame_local = [](const Vec3f& wp, const Vec3f& org,
                             const Vec3f& ax, const Vec3f& ay, const Vec3f& az) -> Vec3f {
        const Vec3f d = wp - org;
        return {Dot3(d, ax), Dot3(d, ay), Dot3(d, az)};
    };

    auto release_active_drag = [&]() {
        if (active_drag_mod_.empty()) return;
        InteractRuntimeState* ist = store.FindMutableInteractState(active_drag_mod_, active_drag_id_);
        if (ist) {
            ist->dragging = false;
            ist->hovered = false;
            ist->state_changed = true;
        }
        // Dispatch InteractRelease BEFORE zeroing raw_offset / along / perp so release rules
        // can inspect final pull distance, flick speed, along, and perp!
        ExprEvalContext rel_ctx = env_ctx;
        if (const auto oit = components_.find(active_drag_comp_); oit != components_.end()) {
            oit->second.PopulateTargetContext(rel_ctx);
        }
        store.DispatchInteractEvent(active_drag_mod_, active_drag_id_, RuleEventKind::InteractRelease, rel_ctx, out_cmds);
        if (ist) {
            ist->raw_offset = {};
            ist->delta_offset = {};
            ist->along = 0.0f;
            ist->perp = 0.0f;
            ist->delta_along = 0.0f;
            ist->delta_perp = 0.0f;
        }
        if (!active_drag_comp_ || store.IsGlobalPaused()) store.ResetInteraction(active_drag_mod_, env_ctx);
        active_drag_mod_.clear();
        active_drag_id_.clear();
        active_drag_comp_ = 0;
    };

    if (!backend_ || store.IsGlobalPaused() || !store.AnyPointerConsumer()) {
        release_active_drag();
        return 0u;
    }

    auto find_interact_decl = [&](const std::string& mid, const std::string& iid) -> const InteractDecl* {
        const ModProgram* prog = store.FindProgram(mid);
        if (!prog) return nullptr;
        auto it = prog->interact_to_index.find(ToLowerAscii(iid));
        if (it == prog->interact_to_index.end()) return nullptr;
        return &prog->interacts[static_cast<size_t>(it->second)];
    };

    // 1) Continue active 3D drag (or release cleanly if button released / focus lost / paused)
    if (!active_drag_mod_.empty()) {
        const InteractDecl* decl = find_interact_decl(active_drag_mod_, active_drag_id_);
        InteractRuntimeState* ist = store.FindMutableInteractState(active_drag_mod_, active_drag_id_);
        auto owner = components_.find(active_drag_comp_);
        bool enabled = owner != components_.end() && decl && ist && allow_capture &&
                       backend_->IsComponentAlive(active_drag_comp_) &&
                       store.IsModInteractEnabled(active_drag_mod_) &&
                       !owner->second.is_poseable_mesh &&
                       (cfg_.sync_ui_preview_with_world || owner->second.source != EntitySource::Ui);
        if (enabled && !decl->enabled_expr.IsEmpty()) {
            const auto* st = store.FindState(active_drag_mod_);
            auto ctx = env_ctx;
            ctx.vars = st->effective.data();
            ctx.var_count = st->effective.size();
            ctx.interacts = st->interact_states.data();
            ctx.interact_count = st->interact_states.size();
            ctx.anims = st->anim_states.data();
            ctx.anim_count = st->anim_states.size();
            owner->second.PopulateTargetContext(ctx);
            double value = 0;
            std::string error;
            enabled = EvalExpression(decl->enabled_expr, ctx, value, error) && std::fabs(value) > 1e-12;
        }
        const bool still_valid = enabled &&
                                 IsButtonDown(mouse, decl->button) &&
                                 (!decl->require_cursor || mouse.cursor_visible);
        if (!still_valid) {
            release_active_drag();
            return 0u;
        }

        const float dx_px = static_cast<float>(mouse.x) - drag_start_screen_x_;
        const float dy_px = static_cast<float>(mouse.y) - drag_start_screen_y_;
        Vec3f raw{};
        if (EqualsIgnoreCase(decl->drag_space, "screen")) {
            constexpr float inv_screen = 1.0f / 1080.0f;
            raw = {dx_px * inv_screen, 0.0f, -dy_px * inv_screen};
        } else if (drag_has_basis_) {
            // Exact minimum-norm 2x3 Moore-Penrose pseudoinverse: d = J^T * (J * J^T)^(-1) * (dx_px, dy_px)
            const double bxx = drag_basis_x_.x, bxy = drag_basis_x_.y;
            const double byx = drag_basis_y_.x, byy = drag_basis_y_.y;
            const double bzx = drag_basis_z_.x, bzy = drag_basis_z_.y;
            const double g00 = bxx * bxx + byx * byx + bzx * bzx;
            const double g01 = bxx * bxy + byx * byy + bzx * bzy;
            const double g11 = bxy * bxy + byy * byy + bzy * bzy;
            const double det = g00 * g11 - g01 * g01;
            if (std::isfinite(det) && det > 1e-6) {
                const double inv_det = 1.0 / det;
                const double u0 = (g11 * dx_px - g01 * dy_px) * inv_det;
                const double u1 = (-g01 * dx_px + g00 * dy_px) * inv_det;
                raw = {
                    static_cast<float>(bxx * u0 + bxy * u1),
                    static_cast<float>(byx * u0 + byy * u1),
                    static_cast<float>(bzx * u0 + bzy * u1),
                };
            } else {
                const float inv_scale = 1.0f / std::max(0.25f, drag_px_per_cm_);
                raw = {dx_px * inv_scale, 0.0f, -dy_px * inv_scale};
            }
        } else {
            const float inv_scale = 1.0f / std::max(0.25f, drag_px_per_cm_);
            raw = {dx_px * inv_scale, 0.0f, -dy_px * inv_scale};
        }
        const float len = Length3(raw);
        if (decl->max_distance > 1e-5f && len > decl->max_distance) {
            raw = raw * (decl->max_distance / len);
        }
        const Vec3f prev_raw = ist->raw_offset;
        const float prev_along = ist->along;
        const float prev_perp = ist->perp;
        const Vec3f delta = raw - prev_raw;
        const float step_dist = Length3(delta);
        ist->delta_offset = delta;
        ist->raw_offset = raw;
        ist->along = Dot3(raw, drag_limb_axis_);
        const Vec3f perp_vec = raw - drag_limb_axis_ * ist->along;
        ist->perp = Length3(perp_vec);
        ist->delta_along = ist->along - prev_along;
        ist->delta_perp = ist->perp - prev_perp;
        if (drag_has_basis_ && !EqualsIgnoreCase(decl->drag_space, "screen")) {
            ist->world_pos = drag_start_world_pos_ +
                             drag_world_axis_x_ * raw.x +
                             drag_world_axis_y_ * raw.y +
                             drag_world_axis_z_ * raw.z;
        } else {
            ist->world_pos = drag_start_world_pos_ + raw;
        }
        if (drag_has_comp_frame_) {
            ist->local_pos = to_frame_local(
                ist->world_pos, drag_comp_origin_, drag_comp_axis_x_, drag_comp_axis_y_, drag_comp_axis_z_);
        }
        if (drag_has_bone_frame_) {
            ist->bone_pos = to_frame_local(
                ist->world_pos, drag_bone_origin_, drag_bone_axis_x_, drag_bone_axis_y_, drag_bone_axis_z_);
        }
        ist->stroke += step_dist;
        ist->hovered = true;
        ist->dragging = true;
        ExprEvalContext drag_ctx = env_ctx;
        owner->second.PopulateTargetContext(drag_ctx);
        store.DispatchInteractEvent(active_drag_mod_, active_drag_id_, RuleEventKind::InteractDrag, drag_ctx, out_cmds);

        return (decl->capture == "drag" || decl->capture == "hover") ? ButtonMaskFromName(decl->button) : 0u;
    }

    // 2) Clear previous hover flags
    for (const auto& prog : store.Programs()) {
        for (const auto& decl : prog.interacts) {
            if (InteractRuntimeState* ist = store.FindMutableInteractState(prog.mod_id, decl.id)) {
                ist->hovered = false;
                ist->dragging = false;
            }
        }
    }

    if (!allow_capture || !mouse.over_viewport || components_.empty()) return 0u;

    // 3) Hit-test all enabled [Interact*] bone spheres/capsules across active live components!
    //    Track the best winner per mouse button (0=left, 1=right, 2=middle) so overlapping zones on
    //    the same limb (e.g. left-drag slide stocking + right-drag tear stocking) NEVER starve each other!
    struct HitWinner {
        const ModProgram* prog = nullptr;
        const InteractDecl* decl = nullptr;
        UeComponentHandle comp = 0;
        int priority = -1000000;
        float dist_px = 1e9f;
        float cam_depth = 1e9f;
        float hit_t = 0.5f;
        bool has_seg_b = false;
        Vec3f seg_a{};
        Vec3f seg_b{};
        Vec2f screen_a{};
        Vec2f screen_b{};
        Vec3f world_pos{};
        float px_per_cm = 4.0f;
        bool has_basis = false;
        Vec2f basis_x{};
        Vec2f basis_y{};
        Vec2f basis_z{};
        Vec3f world_axis_x{1.0f, 0.0f, 0.0f};
        Vec3f world_axis_y{0.0f, 1.0f, 0.0f};
        Vec3f world_axis_z{0.0f, 0.0f, 1.0f};
        bool has_bone_frame = false;
        Vec3f bone_origin{};
        Vec3f bone_axis_x{1.0f, 0.0f, 0.0f};
        Vec3f bone_axis_y{0.0f, 1.0f, 0.0f};
        Vec3f bone_axis_z{0.0f, 0.0f, 1.0f};
        bool has_comp_frame = false;
        Vec3f comp_origin{};
        Vec3f comp_axis_x{1.0f, 0.0f, 0.0f};
        Vec3f comp_axis_y{0.0f, 1.0f, 0.0f};
        Vec3f comp_axis_z{0.0f, 0.0f, 1.0f};
        bool is_partial = false;
    };
    HitWinner best_by_btn[3];
    auto button_slot = [](std::string_view btn) -> int {
        if (EqualsIgnoreCase(btn, "right") || EqualsIgnoreCase(btn, "rmb")) return 1;
        if (EqualsIgnoreCase(btn, "middle") || EqualsIgnoreCase(btn, "mmb")) return 2;
        return 0;
    };

    // Fast pre-check when cursor is hidden (99% of active combat/gameplay): if every enabled interact
    // requires cursor_visible, exit immediately with 0 allocations and 0 ProcessEvents!
    if (!mouse.cursor_visible) {
        bool any_cursorless = false;
        for (const auto& prog : store.Programs()) {
            if (prog.interacts.empty() || !store.IsModInteractEnabled(prog.mod_id)) continue;
            for (const auto& decl : prog.interacts) {
                if (!decl.bone.empty() && !decl.require_cursor) {
                    any_cursorless = true;
                    break;
                }
            }
            if (any_cursorless) break;
        }
        if (!any_cursorless) return 0u;
    }

    // Per-tick visibility cull cache (reused scratch map — 0 steady-state heap allocs!)
    interact_vis_cache_scratch_.clear();
    auto is_comp_interact_visible = [&](UeComponentHandle comp, const UeRegisteredComponent& reg) -> bool {
        auto [it, inserted] = interact_vis_cache_scratch_.try_emplace(comp, static_cast<uint8_t>(1));
        if (inserted) {
            const ComponentVisibilityStatus vis = backend_->QueryComponentVisibility(comp, reg.source);
            if (vis.supported) {
                const bool ok = vis.visible_unhidden && (reg.source == EntitySource::Ui || vis.recently_rendered);
                it->second = ok ? 1u : 0u;
            }
        }
        return it->second != 0u;
    };

    bool ray_resolved = mouse.has_ray;
    bool has_ray = mouse.has_ray;
    Vec3f ray_o = mouse.ray_origin;
    Vec3f ray_d = Normalize3(mouse.ray_dir);
    auto ensure_camera_ray = [&]() {
        if (ray_resolved) return;
        ray_resolved = true;
        has_ray = backend_->DeprojectScreenToWorldRay(
            static_cast<float>(mouse.x), static_cast<float>(mouse.y), ray_o, ray_d);
    };

    for (const auto& prog : store.Programs()) {
        if (prog.interacts.empty()) continue;
        if (!store.IsModInteractEnabled(prog.mod_id)) continue;
        const ModRuntimeState* st = store.FindState(prog.mod_id);
        if (!st) continue;

        ExprEvalContext ctx = env_ctx;
        ctx.vars = st->effective.data();
        ctx.var_count = st->effective.size();
        ctx.interacts = st->interact_states.data();
        ctx.interact_count = st->interact_states.size();
        ctx.anims = st->anim_states.data();
        ctx.anim_count = st->anim_states.size();

        for (const auto& decl : prog.interacts) {
            if (decl.bone.empty()) continue;
            if (decl.require_cursor && !mouse.cursor_visible) continue;
            const int bslot = button_slot(decl.button);
            HitWinner& best = best_by_btn[bslot];
            for (const auto& [comp, reg] : components_) {
                if (reg.is_poseable_mesh || (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world)) continue;
                if (decl.scope != RuleScope::Global && !reg.HasMod(prog.mod_id)) {
                    continue;
                }
                if (!backend_->IsComponentAlive(comp)) continue;
                if (!is_comp_interact_visible(comp, reg)) continue;
                if (!decl.enabled_expr.IsEmpty()) {
                    reg.PopulateTargetContext(ctx);
                    double ev = 0.0;
                    std::string err;
                    if (!EvalExpression(decl.enabled_expr, ctx, ev, err) || std::fabs(ev) < 1e-12) continue;
                }
                BoneScreenProjection pa;
                if (!backend_->ProjectBoneToScreenEx(
                        comp, decl.bone, decl.offset, decl.drag_space, BoneProjectionMode::ScreenAndScale, pa) ||
                    !pa.valid) {
                    continue;
                }

                float dist = 0.0f;
                float ht = 0.5f;
                bool has_sb = false;
                Vec3f seg_b = pa.world_pos;
                Vec2f scr_b = {pa.screen_x, pa.screen_y};
                Vec3f wpos = pa.world_pos;
                if (!decl.bone_b.empty()) {
                    BoneScreenProjection pb;
                    if (backend_->ProjectBoneToScreenEx(
                            comp, decl.bone_b, decl.offset, decl.drag_space, BoneProjectionMode::ScreenPointOnly, pb) &&
                        pb.valid) {
                        has_sb = true;
                        seg_b = pb.world_pos;
                        scr_b = {pb.screen_x, pb.screen_y};
                        dist = ClosestPointOnSegment2D(
                            static_cast<float>(mouse.x), static_cast<float>(mouse.y),
                            pa.screen_x, pa.screen_y, pb.screen_x, pb.screen_y, ht);
                        wpos = pa.world_pos + (pb.world_pos - pa.world_pos) * ht;
                    } else {
                        dist = std::hypot(static_cast<float>(mouse.x) - pa.screen_x,
                                          static_cast<float>(mouse.y) - pa.screen_y);
                    }
                } else {
                    dist = std::hypot(static_cast<float>(mouse.x) - pa.screen_x,
                                      static_cast<float>(mouse.y) - pa.screen_y);
                }

                const float hit_rad_px = std::max(14.0f, decl.radius * std::max(0.5f, pa.pixels_per_cm));
                if (dist <= hit_rad_px) {
                    ensure_camera_ray();
                    const float cdepth = has_ray
                        ? Dot3(wpos - ray_o, ray_d)
                        : ((pa.pixels_per_cm > 1e-3f) ? (10000.0f / pa.pixels_per_cm) : 1e9f);
                    bool wins = false;
                    if (!best.decl || decl.priority > best.priority) {
                        wins = true;
                    } else if (decl.priority == best.priority) {
                        // Across overlapping characters, prefer the foreground character (closer to camera by >15 cm)!
                        if (comp != best.comp && std::fabs(cdepth - best.cam_depth) > 15.0f) {
                            wins = (cdepth < best.cam_depth);
                        } else {
                            wins = (dist < best.dist_px);
                        }
                    }
                    if (wins) {
                        best.prog = &prog;
                        best.decl = &decl;
                        best.comp = comp;
                        best.priority = decl.priority;
                        best.dist_px = dist;
                        best.cam_depth = cdepth;
                        best.hit_t = ht;
                        best.has_seg_b = has_sb;
                        best.seg_a = pa.world_pos;
                        best.seg_b = seg_b;
                        best.screen_a = {pa.screen_x, pa.screen_y};
                        best.screen_b = scr_b;
                        best.world_pos = wpos;
                        best.px_per_cm = pa.pixels_per_cm;
                        best.has_basis = pa.has_basis;
                        best.basis_x = pa.basis_x;
                        best.basis_y = pa.basis_y;
                        best.basis_z = pa.basis_z;
                        best.world_axis_x = pa.world_axis_x;
                        best.world_axis_y = pa.world_axis_y;
                        best.world_axis_z = pa.world_axis_z;
                        best.has_bone_frame = pa.has_bone_frame;
                        best.bone_origin = pa.bone_origin;
                        best.bone_axis_x = pa.bone_axis_x;
                        best.bone_axis_y = pa.bone_axis_y;
                        best.bone_axis_z = pa.bone_axis_z;
                        best.has_comp_frame = pa.has_comp_frame;
                        best.comp_origin = pa.comp_origin;
                        best.comp_axis_x = pa.comp_axis_x;
                        best.comp_axis_y = pa.comp_axis_y;
                        best.comp_axis_z = pa.comp_axis_z;
                        best.is_partial = pa.is_partial;
                    }
                }
            }
        }
    }

    // Resolve optional 3D camera ray ONCE per tick only when at least one zone is hovered!
    const bool any_hit = (best_by_btn[0].decl != nullptr || best_by_btn[1].decl != nullptr || best_by_btn[2].decl != nullptr);
    if (!any_hit) return 0u;
    ensure_camera_ray();

    auto populate_hit_surface = [&](HitWinner& w, InteractRuntimeState& ist) {
        float ht = w.hit_t;
        Vec3f hit_w = w.world_pos;
        if (has_ray) {
            if (w.has_seg_b) {
                RayHitCapsuleSurface(ray_o, ray_d, w.seg_a, w.seg_b, w.decl->radius, ht, hit_w);
            } else {
                RayHitSphereSurface(ray_o, ray_d, w.seg_a, w.decl->radius, hit_w);
            }
        }
        w.hit_t = ht;
        w.world_pos = hit_w;
        ist.hovered = true;
        ist.hit_t = ht;
        ist.world_pos = hit_w;
        if (w.has_comp_frame) {
            ist.local_pos = to_frame_local(hit_w, w.comp_origin, w.comp_axis_x, w.comp_axis_y, w.comp_axis_z);
        }
        if (w.has_bone_frame) {
            ist.bone_pos = to_frame_local(hit_w, w.bone_origin, w.bone_axis_x, w.bone_axis_y, w.bone_axis_z);
        }
        // Pose-invariant cylindrical angle & U around limb axis (anchored to bone frame so camera orbit never spins UV!)
        Vec3f cyl_axis = w.has_seg_b ? Normalize3(w.seg_b - w.seg_a)
                                     : (w.has_bone_frame ? w.bone_axis_z : w.world_axis_z);
        Vec3f ref = w.has_bone_frame ? w.bone_axis_x : (w.has_comp_frame ? w.comp_axis_x : Vec3f{1.0f, 0.0f, 0.0f});
        Vec3f cyl_fwd = ref - cyl_axis * Dot3(ref, cyl_axis);
        if (LengthSq3(cyl_fwd) < 1e-4f) {
            ref = w.has_bone_frame ? w.bone_axis_y : (w.has_comp_frame ? w.comp_axis_y : Vec3f{0.0f, 1.0f, 0.0f});
            cyl_fwd = ref - cyl_axis * Dot3(ref, cyl_axis);
        }
        if (LengthSq3(cyl_fwd) < 1e-4f) {
            ref = Vec3f{0.0f, 0.0f, 1.0f};
            cyl_fwd = ref - cyl_axis * Dot3(ref, cyl_axis);
        }
        cyl_fwd = Normalize3(cyl_fwd);
        const Vec3f cyl_right = Normalize3(Cross3(cyl_axis, cyl_fwd));
        const Vec3f center_on_axis = w.has_seg_b ? (w.seg_a + (w.seg_b - w.seg_a) * ht) : w.seg_a;
        const Vec3f radial = hit_w - center_on_axis;
        const float rx = Dot3(radial, cyl_fwd);
        const float ry = Dot3(radial, cyl_right);
        if (rx * rx + ry * ry > 1e-8f) {
            constexpr float kTwoPi = 6.2831853071795864769f;
            const float ang = std::atan2(ry, rx);
            ist.hit_angle = ang;
            ist.hit_u = std::clamp(ang / kTwoPi + 0.5f, 0.0f, 1.0f);
        }
    };

    const bool fresh_btn[3] = {
        mouse.lmb && !prev_l,
        mouse.rmb && !prev_r,
        mouse.mmb && !prev_m,
    };

    uint8_t capture_mask = 0u;
    int press_slot = -1;
    for (int bs = 0; bs < 3; ++bs) {
        auto& w = best_by_btn[bs];
        if (!w.decl || !w.prog) continue;
        InteractRuntimeState* wist = store.FindMutableInteractState(w.prog->mod_id, w.decl->id);
        if (!wist) continue;
        // Upgrade ONLY the winning hit to Full projection (exact component frame + 3-axis Jacobian)
        // when the fast ScreenAndScale pass produced a partial projection.
        if (w.is_partial) {
            BoneScreenProjection full_pa;
            if (backend_->ProjectBoneToScreenEx(
                    w.comp, w.decl->bone, w.decl->offset, w.decl->drag_space, BoneProjectionMode::Full, full_pa) &&
                full_pa.valid) {
                w.px_per_cm = full_pa.pixels_per_cm;
                w.has_basis = full_pa.has_basis;
                w.basis_x = full_pa.basis_x;
                w.basis_y = full_pa.basis_y;
                w.basis_z = full_pa.basis_z;
                w.world_axis_x = full_pa.world_axis_x;
                w.world_axis_y = full_pa.world_axis_y;
                w.world_axis_z = full_pa.world_axis_z;
                w.has_bone_frame = full_pa.has_bone_frame;
                w.bone_origin = full_pa.bone_origin;
                w.bone_axis_x = full_pa.bone_axis_x;
                w.bone_axis_y = full_pa.bone_axis_y;
                w.bone_axis_z = full_pa.bone_axis_z;
                w.has_comp_frame = full_pa.has_comp_frame;
                w.comp_origin = full_pa.comp_origin;
                w.comp_axis_x = full_pa.comp_axis_x;
                w.comp_axis_y = full_pa.comp_axis_y;
                w.comp_axis_z = full_pa.comp_axis_z;
                w.is_partial = false;
            }
        }
        populate_hit_surface(w, *wist);
        if (w.decl->capture == "drag" || w.decl->capture == "hover") {
            capture_mask |= ButtonMaskFromName(w.decl->button);
        }
        if (fresh_btn[bs] && press_slot < 0) {
            press_slot = bs;
        }
    }

    if (press_slot >= 0) {
        auto& best = best_by_btn[press_slot];
        InteractRuntimeState* wist = store.FindMutableInteractState(best.prog->mod_id, best.decl->id);
        if (wist) {
            const auto& mod = best.prog->mod_id;
            auto& owner = interaction_owners_[mod];
            if (owner != best.comp) {
                const auto old = components_.find(owner);
                owner = best.comp;
                store.ResetInteraction(mod, env_ctx);
                if (old != components_.end() && old->second.HasMod(mod)) {
                    ApplyComponentState(old->second, *best.prog, store, env_ctx, nullptr,
                                        kDirtyMorphs | kDirtyAnimVars | kDirtyMaterials | kDirtySections | kDirtyAttachments);
                }
                populate_hit_surface(best, *wist);
            }
            active_drag_mod_ = mod;
            active_drag_id_ = best.decl->id;
            active_drag_comp_ = best.comp;
            drag_start_screen_x_ = static_cast<float>(mouse.x);
            drag_start_screen_y_ = static_cast<float>(mouse.y);
            drag_start_world_pos_ = best.world_pos;
            drag_px_per_cm_ = best.px_per_cm;
            drag_has_basis_ = best.has_basis;
            drag_basis_x_ = best.basis_x;
            drag_basis_y_ = best.basis_y;
            drag_basis_z_ = best.basis_z;
            drag_world_axis_x_ = best.world_axis_x;
            drag_world_axis_y_ = best.world_axis_y;
            drag_world_axis_z_ = best.world_axis_z;
            drag_has_comp_frame_ = best.has_comp_frame;
            drag_comp_origin_ = best.comp_origin;
            drag_comp_axis_x_ = best.comp_axis_x;
            drag_comp_axis_y_ = best.comp_axis_y;
            drag_comp_axis_z_ = best.comp_axis_z;
            drag_has_bone_frame_ = best.has_bone_frame;
            drag_bone_origin_ = best.bone_origin;
            drag_bone_axis_x_ = best.bone_axis_x;
            drag_bone_axis_y_ = best.bone_axis_y;
            drag_bone_axis_z_ = best.bone_axis_z;
            // Compute pose-invariant unit limb axis (bone -> bone_b) in drag_space!
            if (best.has_seg_b && LengthSq3(best.seg_b - best.seg_a) > 1e-6f) {
                if (EqualsIgnoreCase(best.decl->drag_space, "screen")) {
                    const float sdx = best.screen_b.x - best.screen_a.x;
                    const float sdy = best.screen_b.y - best.screen_a.y;
                    drag_limb_axis_ = Normalize3({sdx, 0.0f, -sdy});
                } else {
                    const Vec3f lw = Normalize3(best.seg_b - best.seg_a);
                    drag_limb_axis_ = Normalize3({
                        Dot3(lw, best.world_axis_x),
                        Dot3(lw, best.world_axis_y),
                        Dot3(lw, best.world_axis_z),
                    });
                }
            } else {
                drag_limb_axis_ = {0.0f, 0.0f, -1.0f};
            }
            wist->dragging = true;
            if (const auto bit = components_.find(best.comp); bit != components_.end()) {
                wist->source = EntitySourceToString(bit->second.source);
            }
            wist->state_changed = true;
            wist->raw_offset = {};
            wist->delta_offset = {};
            wist->along = 0.0f;
            wist->perp = 0.0f;
            wist->delta_along = 0.0f;
            wist->delta_perp = 0.0f;
            SpfLogger::Instance().Log(
                LogLevel::Info, "INTERACT",
                "Interact drag start: mod=%s id=%s comp=0x%llX dist=%.1fpx px_per_cm=%.2f basis=%d ray=%d hit_t=%.2f hit_u=%.2f",
                active_drag_mod_.c_str(), active_drag_id_.c_str(),
                static_cast<unsigned long long>(best.comp),
                static_cast<double>(best.dist_px),
                static_cast<double>(best.px_per_cm),
                best.has_basis ? 1 : 0, has_ray ? 1 : 0,
                static_cast<double>(wist->hit_t), static_cast<double>(wist->hit_u));
            ExprEvalContext press_ctx = env_ctx;
            if (const auto bit = components_.find(best.comp); bit != components_.end()) {
                bit->second.PopulateTargetContext(press_ctx);
            }
            store.DispatchInteractEvent(active_drag_mod_, active_drag_id_, RuleEventKind::InteractPress, press_ctx, out_cmds);
        }
    }

    return capture_mask;
}

void SpfUeRuntime::ResyncAllComponents(const SpfStateStore& store, const ExprEvalContext& env_ctx, bool cutscene_only) {
    if (!backend_) return;
    PruneDeadComponents();
    if (interaction_generation_ != store.Generation() || store.IsGlobalPaused()) {
        interaction_owners_.clear();
        active_drag_mod_.clear();
        active_drag_id_.clear();
        active_drag_comp_ = 0;
        interaction_generation_ = store.Generation();
    }
    for (auto it = owned_animations_.begin(); it != owned_animations_.end();) {
        const auto cit = components_.find(it->first);
        if (cit == components_.end()) {
            it = owned_animations_.erase(it);
            continue;
        }
        const auto& reg = cit->second;
        auto& list = it->second;
        for (auto a = list.begin(); a != list.end();) {
            const bool eligible = !store.IsGlobalPaused() && !reg.is_poseable_mesh &&
                (cfg_.sync_ui_preview_with_world || reg.source != EntitySource::Ui);
            bool keep = false;
            if (eligible) {
                for (const auto& mid : reg.matched_mod_ids) {
                    const auto* prog = store.FindProgram(mid);
                    if (prog && prog->mod_id == a->mod_id &&
                        std::any_of(prog->animations.begin(), prog->animations.end(),
                        [&](const AnimationDecl& decl) {
                            if (decl.id != a->id || decl.ue_asset_path != a->path) return false;
                            if (!decl.allow_in_cutscene && (env_ctx.game_in_cutscene || reg.source == EntitySource::Cutscene)) {
                                return false;
                            }
                            const UeComponentHandle resolved_tc =
                                ResolveTargetMeshComp(it->first, decl.target_component, true);
                            const UeComponentHandle cur_tc = a->target_comp ? a->target_comp : it->first;
                            return resolved_tc == cur_tc;
                        })) {
                        keep = true;
                        break;
                    }
                }
            }
            if (keep) { ++a; continue; }
            const UeComponentHandle stop_comp = a->target_comp ? a->target_comp : it->first;
            if (stop_comp != 0 && backend_->IsComponentAlive(stop_comp)) {
                backend_->StopCharacterAnimationAsset(stop_comp, a->path, a->blend_out);
            }
            a = list.erase(a);
        }
        if (list.empty()) it = owned_animations_.erase(it);
        else ++it;
    }
    DrainDeferredLifecycleCleanups();
    if (!cutscene_only) {
        anim_chain_.ResetNonMatchingPhysicsCache();
        cached_mat_headers_.clear();
    }
    if (store.IsGlobalPaused() || !cutscene_only) {
        const auto dissolve_slots = transitions_.ConsumeAllDissolveSlots();
        for (const auto& [dcomp, dslot] : dissolve_slots) {
            if (dcomp != 0 && dslot >= 0 && backend_->IsComponentAlive(dcomp)) {
                backend_->RestoreMaterialSlot(dcomp, dslot);
            }
        }
    }
    if (store.IsGlobalPaused()) {
        pending_author_layers_.clear();
    }
    bool any_unlock_active = false;
    std::vector<UeComponentHandle> expired;
    // Snapshot keys before iterating so re-entrant UE lifecycle callbacks never invalidate iterators!
    std::vector<UeComponentHandle> comp_keys;
    comp_keys.reserve(components_.size());
    for (const auto& [c, _] : components_) comp_keys.push_back(c);

    for (UeComponentHandle comp : comp_keys) {
        auto cit = components_.find(comp);
        if (cit == components_.end()) continue;
        auto& reg = cit->second;
        if (!reg.matched_mod_ids.empty()) {
            std::vector<std::string> surviving;
            surviving.reserve(reg.matched_mod_ids.size());
            for (const auto& mid : reg.matched_mod_ids) {
                if (store.FindProgram(mid)) surviving.push_back(mid);
            }
            if (surviving.size() != reg.matched_mod_ids.size()) {
                reg.matched_mod_ids = std::move(surviving);
                reg.matched_mod_id = reg.matched_mod_ids.empty() ? std::string{} : reg.matched_mod_ids.front();
                anim_chain_.PruneUnmatchedModLayers(reg);
                if (auto lit = last_applied_by_mod_.find(comp); lit != last_applied_by_mod_.end()) {
                    for (auto mit = lit->second.begin(); mit != lit->second.end(); ) {
                        if (!store.FindProgram(mit->first)) mit = lit->second.erase(mit);
                        else ++mit;
                    }
                    if (lit->second.empty()) last_applied_by_mod_.erase(lit);
                }
                ++entity_count_revision_;
            }
            if (reg.matched_mod_ids.empty() && !store.HasGlobalPhysicsRules() &&
                !store.HasGlobalAttachments() &&
                (!store.HasGlobalMaterialRules() || cfg_.material_mods_only)) {
                RestoreGlobalMaterialSlotsForComponent(comp);
                expired.push_back(comp);
                continue;
            }
        }
        if (reg.matched_mod_ids.empty() && !store.HasGlobalPhysicsRules() &&
            !store.HasGlobalAttachments() &&
            (!store.HasGlobalMaterialRules() || cfg_.material_mods_only)) {
            RestoreGlobalMaterialSlotsForComponent(comp);
            expired.push_back(comp);
            continue;
        }
        if (store.IsGlobalPaused() || (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world)) {
            // F11 global pause: cleanly restore managed sections, materials, morphs & AnimVars, hide attachments,
            // and restore secondary PPABP layers + native physics across ALL stacked mods!
            std::unordered_set<int> slots_to_restore;
            const auto lit = last_applied_by_mod_.find(comp);
            if (lit != last_applied_by_mod_.end()) {
                for (const auto& [_, mod_state] : lit->second) {
                    for (const auto& [sec, _s] : mod_state.section_visible) {
                        backend_->SetMaterialSectionVisible(comp, 0, sec, true);
                        composited_sections_[comp][sec] = true;
                    }
                    for (const auto& m : mod_state.mat_assets) { if (m.slot_index >= 0) slots_to_restore.insert(m.slot_index); }
                    for (const auto& m : mod_state.mat_opacities) { if (m.slot_index >= 0) slots_to_restore.insert(m.slot_index); }
                    for (const auto& m : mod_state.mat_textures) { if (m.slot_index >= 0) slots_to_restore.insert(m.slot_index); }
                    for (const auto& m : mod_state.mat_scalars) { if (m.slot_index >= 0) slots_to_restore.insert(m.slot_index); }
                    for (const auto& m : mod_state.mat_vectors) { if (m.slot_index >= 0) slots_to_restore.insert(m.slot_index); }
                    for (const auto& [mname, _m] : mod_state.morph_values) {
                        backend_->SetMorphTargetWeight(comp, mname, 0.0f);
                    }
                    if (!mod_state.face_morph_values.empty()) {
                        if (UeComponentHandle fc = ResolveTargetMeshComp(comp, MeshComponentTarget::Face, false);
                            fc != 0 && backend_->IsComponentAlive(fc)) {
                            for (const auto& [mname, _m] : mod_state.face_morph_values) {
                                backend_->SetMorphTargetWeight(fc, mname, 0.0f);
                            }
                        }
                    }
                    if (!mod_state.hair_morph_values.empty()) {
                        if (UeComponentHandle hc = ResolveTargetMeshComp(comp, MeshComponentTarget::Hair, false);
                            hc != 0 && backend_->IsComponentAlive(hc)) {
                            for (const auto& [mname, _m] : mod_state.hair_morph_values) {
                                backend_->SetMorphTargetWeight(hc, mname, 0.0f);
                            }
                        }
                    }
                    if (!reg.is_poseable_mesh) {
                        for (const auto& [pname, _a] : mod_state.anim_vars) {
                            backend_->SetAnimInstanceScalarProperty(comp, pname, 0.0);
                        }
                        for (const auto& [pname, _v] : mod_state.anim_vec_vars) {
                            backend_->SetAnimInstanceVectorProperty(comp, pname, 0.0f, 0.0f, 0.0f);
                        }
                        if (!mod_state.face_anim_vars.empty() || !mod_state.face_anim_vec_vars.empty()) {
                            if (UeComponentHandle fc = ResolveTargetMeshComp(comp, MeshComponentTarget::Face, true);
                                fc != 0 && backend_->IsComponentAlive(fc)) {
                                for (const auto& [pname, _a] : mod_state.face_anim_vars) {
                                    backend_->SetAnimInstanceScalarProperty(fc, pname, 0.0);
                                }
                                for (const auto& [pname, _v] : mod_state.face_anim_vec_vars) {
                                    backend_->SetAnimInstanceVectorProperty(fc, pname, 0.0f, 0.0f, 0.0f);
                                }
                            }
                        }
                        if (!mod_state.hair_anim_vars.empty() || !mod_state.hair_anim_vec_vars.empty()) {
                            if (UeComponentHandle hc = ResolveTargetMeshComp(comp, MeshComponentTarget::Hair, true);
                                hc != 0 && backend_->IsComponentAlive(hc)) {
                                for (const auto& [pname, _a] : mod_state.hair_anim_vars) {
                                    backend_->SetAnimInstanceScalarProperty(hc, pname, 0.0);
                                }
                                for (const auto& [pname, _v] : mod_state.hair_anim_vec_vars) {
                                    backend_->SetAnimInstanceVectorProperty(hc, pname, 0.0f, 0.0f, 0.0f);
                                }
                            }
                        }
                    }
                }
            }
            if (auto git = global_mat_modified_slots_.find(comp); git != global_mat_modified_slots_.end()) {
                for (int sl : git->second) slots_to_restore.insert(sl);
                global_mat_modified_slots_.erase(git);
            }
            last_global_mat_rules_.erase(comp);
            for (int sl : slots_to_restore) {
                backend_->RestoreMaterialSlot(comp, sl);
            }
            const auto ait = attachments_.find(comp);
            if (ait != attachments_.end()) {
                for (auto& rec : ait->second) {
                    if (rec.child_component == 0) continue;
                    if (rec.is_niagara) backend_->SetNiagaraVisible(rec.child_component, false);
                    else backend_->SetAttachmentVisible(rec.child_component, false);
                    rec.visible = false;
                    rec.ground_trace_initialized = false;
                    rec.ground_trace_accum = 0.0;
                }
            }
            anim_chain_.RemoveComponent(comp, true);
        } else {
            // Honor cutscene_only: non-cutscene world/NPC components use diff-only apply (0 redundant ProcessEvents
            // unless expressions depend on game.in_cutscene!) and skip redundant live physics re-init on camera cuts!
            const bool force_comp_apply = !cutscene_only || (reg.source == EntitySource::Cutscene);
            bool synced_native_phys = false;
            const std::vector<std::string> mod_ids_copy = reg.matched_mod_ids;
            for (const auto& mid : mod_ids_copy) {
                if (const ModProgram* prog = store.FindProgram(mid)) {
                    auto cur_cit = components_.find(comp);
                    if (cur_cit == components_.end()) break;
                    if (cur_cit->second.source != EntitySource::Ui || cfg_.sync_ui_preview_with_world) {
                        ApplyComponentState(cur_cit->second, *prog, store, env_ctx, nullptr, kDirtyAll, force_comp_apply, true);
                        synced_native_phys = true;
                    }
                }
            }
            cit = components_.find(comp);
            if (cit == components_.end()) continue;
            auto& cur_reg = cit->second;
            if (cur_reg.source != EntitySource::Ui || cfg_.sync_ui_preview_with_world) {
                ExprEvalContext ctx = env_ctx;
                cur_reg.PopulateTargetContext(ctx);
                const auto gm_rules = store.EvaluateGlobalMaterialRulesForMods(ctx, cur_reg.matched_mod_ids);
                ApplyGlobalMaterialRulesToComponent(cur_reg, gm_rules);
                if (store.HasGlobalAttachments()) {
                    const auto ga_evals = store.EvaluateGlobalAttachments(ctx);
                    SyncGlobalAttachmentsForComponent(cur_reg, ga_evals);
                } else if (auto ait = attachments_.find(comp); ait != attachments_.end()) {
                    // Destroy & erase orphaned global attachments when all global attachment mods were removed on F10!
                    auto& recs = ait->second;
                    for (auto rit = recs.begin(); rit != recs.end(); ) {
                        if (rit->is_global) {
                            if (rit->child_component != 0) {
                                global_niagara_param_cache_.erase(rit->child_component);
                                if (rit->is_niagara) backend_->DestroyNiagara(rit->child_component);
                                else backend_->DestroyAttachment(rit->child_component);
                            }
                            rit = recs.erase(rit);
                        } else {
                            ++rit;
                        }
                    }
                    if (recs.empty()) attachments_.erase(ait);
                }
            }
            cit = components_.find(comp);
            if (cit == components_.end()) continue;
            auto& phys_reg = cit->second;
            if (!synced_native_phys && !phys_reg.is_poseable_mesh &&
                (cfg_.sync_ui_preview_with_world || phys_reg.source != EntitySource::Ui)) {
                if (!cutscene_only || phys_reg.source == EntitySource::Cutscene || !phys_reg.matched_mod_ids.empty() ||
                    store.HasGlobalPhysicsRules()) {
                    ExprEvalContext ctx = env_ctx;
                    phys_reg.PopulateTargetContext(ctx);
                    const auto rules = EvaluateMergedPhysicsRulesForComponent(store, ctx, phys_reg);
                    for (const auto& r : rules) {
                        if (r.unlock_excluded) any_unlock_active = true;
                    }
                    anim_chain_.SyncNativePhysicsRules(phys_reg, rules, force_comp_apply);
                }
            }
        }
    }
    for (auto comp : expired) OnComponentUnregistered(comp);
    RecountActiveGroundTraces();
    if (store.IsGlobalPaused() || (!cutscene_only && !any_unlock_active && !anim_chain_.HasAnyLiveUnlockRule())) {
        const auto unlocked_comps = anim_chain_.ConsumeCdoUnlockedComponents();
        backend_->RestoreUnlockedExcludedPhysicsBones();
        for (UeComponentHandle uc : unlocked_comps) {
            if (components_.count(uc) > 0 && backend_->IsComponentAlive(uc)) {
                backend_->ReinitPostProcessAnimInstance(uc);
            }
        }
    }
    if (!store.IsGlobalPaused() && store.HasMpcOverrides()) {
        SyncMpcOverrides(store, env_ctx, false);
    }
}

void SpfUeRuntime::RecompositeMaterialSlot(
    const UeRegisteredComponent& reg,
    int slot_index,
    const std::vector<GlobalMaterialRuleEvaluation>* global_rules_override) {
    if (!backend_ || slot_index < 0) return;
    backend_->RestoreMaterialSlot(reg.component, slot_index);

    // 1) Replay all remaining active CharacterMod overrides on this slot in deterministic matched_mod_ids order.
    if (const auto lit = last_applied_by_mod_.find(reg.component); lit != last_applied_by_mod_.end()) {
        auto replay_mod = [&](const std::string& mid) {
            const auto mit = lit->second.find(mid);
            if (mit == lit->second.end()) return;
            const auto& st = mit->second;
            for (const auto& ma : st.mat_assets) {
                if (ma.slot_index == slot_index) backend_->SetMaterialAsset(reg.component, slot_index, ma.material_ue_path);
            }
            for (const auto& op : st.mat_opacities) {
                if (op.slot_index == slot_index) {
                    backend_->SetMaterialSlotOpacity(
                        reg.component, slot_index, op.opacity, op.translucent_mode,
                        op.translucent_parent_path, op.opacity_param_name);
                }
            }
            for (const auto& tx : st.mat_textures) {
                if (tx.slot_index == slot_index) {
                    backend_->SetMaterialTextureParam(reg.component, slot_index, tx.param_name, tx.texture_ue_path);
                }
            }
            for (const auto& sc : st.mat_scalars) {
                if (sc.slot_index == slot_index) {
                    backend_->SetMaterialScalarParam(reg.component, slot_index, sc.param_name, static_cast<float>(sc.value));
                }
            }
            for (const auto& vc : st.mat_vectors) {
                if (vc.slot_index == slot_index) {
                    backend_->SetMaterialVectorParam(
                        reg.component, slot_index, vc.param_name,
                        vc.rgba[0], vc.rgba[1], vc.rgba[2], vc.rgba[3]);
                }
            }
        };
        if (!reg.matched_mod_ids.empty()) {
            for (const auto& mid : reg.matched_mod_ids) replay_mod(mid);
        } else {
            for (const auto& [mid, _] : lit->second) replay_mod(mid);
        }
    }

    // 2) Replay any active global material rules matching (reg, slot_index).
    const std::vector<GlobalMaterialRuleEvaluation>* grules = global_rules_override;
    if (!grules) {
        if (const auto git = last_global_mat_rules_.find(reg.component); git != last_global_mat_rules_.end()) {
            grules = &git->second;
        }
    }
    if (!grules || grules->empty()) return;
    const std::vector<std::string_view> mesh_cands = {reg.mesh_ue_path, reg.mesh_short_name};
    std::vector<UeMaterialSlotInfo> inspected_slots;
    bool did_inspect = false;
    auto ensure_inspected = [&]() -> bool {
        if (did_inspect) return !inspected_slots.empty();
        did_inspect = true;
        return backend_->InspectComponentMaterialHeaders(reg.component, inspected_slots) && !inspected_slots.empty();
    };
    for (const auto& rule : *grules) {
        if (!MatchWildcardPatternList(mesh_cands, rule.mesh_match_patterns)) continue;
        if (rule.slot_index >= 0 && rule.slot_index != slot_index) continue;
        if (!rule.material_match_patterns.empty() || !rule.parent_match_patterns.empty()) {
            if (!ensure_inspected()) continue;
            bool slot_matched = false;
            for (const auto& si : inspected_slots) {
                if (si.slot_index != slot_index) continue;
                const std::vector<std::string_view> slot_cands = {
                    si.material_name, si.material_path, si.parent_path, si.slot_name};
                if (!MatchWildcardPatternList(slot_cands, rule.material_match_patterns)) continue;
                if (!rule.parent_match_patterns.empty()) {
                    const std::vector<std::string_view> parent_cands = {si.parent_path};
                    if (!MatchWildcardPatternList(parent_cands, rule.parent_match_patterns)) continue;
                }
                slot_matched = true;
                break;
            }
            if (!slot_matched) continue;
        }
        if (!rule.material_ue_path.empty()) backend_->SetMaterialAsset(reg.component, slot_index, rule.material_ue_path);
        if (rule.has_opacity) {
            backend_->SetMaterialSlotOpacity(
                reg.component, slot_index, rule.opacity, rule.translucent_mode,
                rule.translucent_parent_path, rule.opacity_param_name);
        }
        for (const auto& tx : rule.textures) backend_->SetMaterialTextureParam(reg.component, slot_index, tx.first, tx.second);
        for (const auto& sc : rule.scalars) backend_->SetMaterialScalarParam(reg.component, slot_index, sc.first, static_cast<float>(sc.second));
        for (const auto& vc : rule.vectors) {
            backend_->SetMaterialVectorParam(
                reg.component, slot_index, vc.first, vc.second[0], vc.second[1], vc.second[2], vc.second[3]);
        }
    }
}

void SpfUeRuntime::RestoreGlobalMaterialSlotsForComponent(UeComponentHandle comp) {
    if (!backend_) return;
    last_global_mat_rules_.erase(comp);
    auto it = global_mat_modified_slots_.find(comp);
    if (it == global_mat_modified_slots_.end()) return;
    const auto slots_to_restore = std::move(it->second);
    global_mat_modified_slots_.erase(it);
    const auto cit = components_.find(comp);
    for (int slot : slots_to_restore) {
        if (cit != components_.end() && !cit->second.matched_mod_ids.empty()) {
            const std::vector<GlobalMaterialRuleEvaluation> empty_rules;
            RecompositeMaterialSlot(cit->second, slot, &empty_rules);
        } else {
            backend_->RestoreMaterialSlot(comp, slot);
        }
    }
}

void SpfUeRuntime::ApplyGlobalMaterialRulesToComponent(
    const UeRegisteredComponent& reg,
    const std::vector<GlobalMaterialRuleEvaluation>& rules) {
    if (!backend_) return;
    if (rules.empty() || (cfg_.material_mods_only && reg.matched_mod_id.empty())) {
        RestoreGlobalMaterialSlotsForComponent(reg.component);
        return;
    }
    last_global_mat_rules_[reg.component] = rules;

    // Reuse per-component lightweight slot header cache across consecutive slider ticks (0 per-frame FName/path allocs!).
    const std::vector<UeMaterialSlotInfo>* inspected_slots_ptr = nullptr;
    auto ensure_inspected = [&]() -> bool {
        if (inspected_slots_ptr) return !inspected_slots_ptr->empty();
        auto cit = cached_mat_headers_.find(reg.component);
        if (cit != cached_mat_headers_.end() && cit->second.mesh_ue_path == reg.mesh_ue_path &&
            !cit->second.slots.empty()) {
            inspected_slots_ptr = &cit->second.slots;
            return true;
        }
        CachedMaterialHeaders hdr;
        hdr.mesh_ue_path = reg.mesh_ue_path;
        if (!backend_->InspectComponentMaterialHeaders(reg.component, hdr.slots) || hdr.slots.empty()) {
            return false;
        }
        auto [it, _] = cached_mat_headers_.insert_or_assign(reg.component, std::move(hdr));
        inspected_slots_ptr = &it->second.slots;
        return !inspected_slots_ptr->empty();
    };

    std::unordered_set<int> next_modified;
    const std::vector<std::string_view> mesh_cands = {reg.mesh_ue_path, reg.mesh_short_name};

    for (const auto& rule : rules) {
        if (!MatchWildcardPatternList(mesh_cands, rule.mesh_match_patterns)) continue;

        std::vector<int> target_slots;
        if (rule.slot_index < 0 || !rule.material_match_patterns.empty() || !rule.parent_match_patterns.empty()) {
            if (!ensure_inspected()) continue;
            for (const auto& si : *inspected_slots_ptr) {
                if (rule.slot_index >= 0 && si.slot_index != rule.slot_index) continue;
                const std::vector<std::string_view> slot_cands = {
                    si.material_name, si.material_path, si.parent_path, si.slot_name};
                if (!MatchWildcardPatternList(slot_cands, rule.material_match_patterns)) continue;
                if (!rule.parent_match_patterns.empty()) {
                    const std::vector<std::string_view> parent_cands = {si.parent_path};
                    if (!MatchWildcardPatternList(parent_cands, rule.parent_match_patterns)) continue;
                }
                target_slots.push_back(si.slot_index);
            }
        } else {
            target_slots.push_back(rule.slot_index);
        }

        for (int sl : target_slots) {
            bool touched = false;
            if (!rule.material_ue_path.empty()) {
                backend_->SetMaterialAsset(reg.component, sl, rule.material_ue_path);
                touched = true;
            }
            if (rule.has_opacity) {
                backend_->SetMaterialSlotOpacity(
                    reg.component, sl, rule.opacity, rule.translucent_mode,
                    rule.translucent_parent_path, rule.opacity_param_name);
                touched = true;
            }
            for (const auto& tx : rule.textures) {
                backend_->SetMaterialTextureParam(reg.component, sl, tx.first, tx.second);
                touched = true;
            }
            for (const auto& sc : rule.scalars) {
                backend_->SetMaterialScalarParam(reg.component, sl, sc.first, static_cast<float>(sc.second));
                touched = true;
            }
            for (const auto& vc : rule.vectors) {
                backend_->SetMaterialVectorParam(
                    reg.component, sl, vc.first,
                    vc.second[0], vc.second[1], vc.second[2], vc.second[3]);
                touched = true;
            }
            if (touched) next_modified.insert(sl);
        }
    }

    // Cleanly restore any slots that were previously modified by a global rule and are no longer targeted
    if (auto prev_it = global_mat_modified_slots_.find(reg.component); prev_it != global_mat_modified_slots_.end()) {
        for (int old_sl : prev_it->second) {
            if (next_modified.count(old_sl) == 0) {
                RecompositeMaterialSlot(reg, old_sl, &rules);
            }
        }
    }
    if (next_modified.empty()) {
        global_mat_modified_slots_.erase(reg.component);
    } else {
        global_mat_modified_slots_[reg.component] = std::move(next_modified);
    }
}

void SpfUeRuntime::ApplyComponentState(
    UeRegisteredComponent& reg,
    const ModProgram& prog,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx,
    const PendingTransitionSpec* pending_transition,
    uint32_t dirty_mask,
    bool force_apply,
    bool allow_live_reinit) {
    if (!backend_ || dirty_mask == kDirtyNone) return;
    ExprEvalContext ctx = env_ctx;
    reg.PopulateTargetContext(ctx);

    // Map dirty_mask -> domain_mask so 60Hz morph/spring ticks evaluate ONLY morphs & AnimVars!
    uint32_t dom_mask = 0u;
    if (dirty_mask & kDirtySections)                  dom_mask |= kDomSections;
    if (dirty_mask & (kDirtyMorphs | kDirtyAnimVars)) dom_mask |= kDomMorphs;
    if (dirty_mask & kDirtyMaterials)                 dom_mask |= kDomMaterials;
    if (dirty_mask & kDirtyPhysics)                   dom_mask |= kDomPhysics;
    if (dirty_mask & kDirtyAttachments)               dom_mask |= kDomAttachments;
    const bool anims_dirty = (dirty_mask & kDirtyAnimations) != 0u;
    if (dom_mask == 0u && !anims_dirty) return;

    // Reinitialization invalidates AnimInstance variables. If physics layers are present, ensure AnimVars are evaluated.
    if ((dirty_mask & kDirtyPhysics) && !reg.is_poseable_mesh && !prog.physics_layers.empty()) {
        dom_mask |= kDomMorphs;
    }

    SectionAppearanceState local_app_fallback;
    const bool use_scratch = !eval_scratch_in_use_;
    if (use_scratch) eval_scratch_in_use_ = true;
    struct ScratchGuard {
        bool& flag;
        bool owned;
        ~ScratchGuard() {
            if (owned) flag = false;
        }
    } scratch_guard{eval_scratch_in_use_, use_scratch};
    SectionAppearanceState& app = use_scratch ? eval_scratch_app_ : local_app_fallback;
    if (dom_mask != 0u) {
        bool use_interaction = true;
        if (!prog.interacts.empty() && !interaction_owners_.empty()) {
            auto owner = interaction_owners_.find(prog.mod_id);
            use_interaction = owner == interaction_owners_.end() || owner->second == reg.component;
        }
        const std::string scope_key = reg.ComputeInstanceScopeKey(prog.instance_scope);
        if (!store.EvaluateAppearance(prog.mod_id, ctx, app, use_interaction, dom_mask, scope_key)) return;
    } else {
        app.Clear();
    }

    // Reinitialization invalidates AnimInstance variables. Bind first, then
    // write all inputs to the new instance even if their values did not change.
    bool refresh_vars = false;
    if ((dirty_mask & kDirtyPhysics) && !reg.is_poseable_mesh) {
        ScopedUsAccum phys_timer(tick_perf_.physics_us);
        if (!allow_live_reinit && !prog.physics_layers.empty()) {
            pending_author_layers_.insert(reg.component);
        } else {
            pending_author_layers_.erase(reg.component);
            refresh_vars = anim_chain_.SyncComponentLayers(reg, prog, app);
        }
        const auto rules = EvaluateMergedPhysicsRulesForComponent(store, ctx, reg);
        anim_chain_.SyncNativePhysicsRules(reg, rules, allow_live_reinit);
        if (refresh_vars) dirty_mask |= kDirtyAnimVars;
    }

    // Mutate per-mod state IN PLACE (zero deep-copy of untouched domains on 60Hz morph ticks!).
    auto& mod_map = last_applied_by_mod_[reg.component];
    auto [prev_it, inserted] = mod_map.try_emplace(prog.mod_id);
    SectionAppearanceState& state = prev_it->second;
    const bool had_prior = !inserted;
    const bool has_prev = (!force_apply && had_prior);
    if (dirty_mask & kDirtyPhysics) state.physics_enabled = std::move(app.physics_enabled);
    auto& comp_sec_vis = composited_sections_[reg.component];

    // 1) Layer 0 + Layer 2 arbitration for material section visibility & dissolve transitions (Diff-Only!)
    if (dirty_mask & kDirtySections) {
        ScopedUsAccum sec_timer(tick_perf_.section_us);
        const auto prev_sections = std::move(state.section_visible);
        state.section_visible = std::move(app.section_visible);
        const bool multi_mod = reg.matched_mod_ids.size() > 1;
        for (const auto& [sec_idx, vis] : state.section_visible) {
            bool target_vis = vis;
            if (multi_mod) {
                ComputeCompositedSectionVisibility(reg, sec_idx, target_vis);
            }
            const auto prev_comp_it = comp_sec_vis.find(sec_idx);
            const bool had_prev_comp = (prev_comp_it != comp_sec_vis.end());
            const auto prev_mod_it = prev_sections.find(sec_idx);
            const bool prev_effective = had_prev_comp
                                            ? prev_comp_it->second
                                            : (prev_mod_it != prev_sections.end() ? prev_mod_it->second : true);

            bool triggered_transition = false;
            if (pending_transition && pending_transition->decl && had_prior) {
                const bool vis_flipped =
                    (prev_mod_it != prev_sections.end() && prev_mod_it->second != vis &&
                     (!multi_mod || prev_effective != target_vis));
                if (vis_flipped) {
                    const auto& tr = *pending_transition->decl;
                    const TransitionStartResult ts = transitions_.TriggerSectionTransition(
                        reg.component, sec_idx, tr.id, tr.progress_param,
                        tr.from_value, tr.to_value, pending_transition->duration,
                        target_vis, tr.show_at_begin, tr.hide_at_end,
                        tr.dissolve_parent_path, tr.has_edge_color, tr.edge_color_param,
                        tr.edge_color, tr.reverse_direction);
                    backend_->SetMaterialSectionVisible(reg.component, 0, sec_idx, ts.effective_visible);
                    comp_sec_vis[sec_idx] = ts.effective_visible;
                    if (!tr.dissolve_parent_path.empty() && !transitions_.HasClonedDissolveMid(reg.component, sec_idx)) {
                        if (backend_->BeginMaterialSlotDissolve(
                                reg.component, sec_idx, tr.dissolve_parent_path, tr.progress_param,
                                static_cast<float>(ts.param_value), tr.has_edge_color, tr.edge_color_param,
                                tr.edge_color, tr.reverse_direction)) {
                            transitions_.MarkClonedDissolveMid(reg.component, sec_idx);
                        } else if (!tr.progress_param.empty()) {
                            backend_->SetMaterialScalarParam(
                                reg.component, sec_idx, tr.progress_param, static_cast<float>(ts.param_value));
                        }
                    } else if (!tr.progress_param.empty()) {
                        backend_->SetMaterialScalarParam(
                            reg.component, sec_idx, tr.progress_param, static_cast<float>(ts.param_value));
                    }
                    triggered_transition = true;
                }
            }
            if (!triggered_transition && !transitions_.HasActiveFor(reg.component, sec_idx)) {
                bool changed = !has_prev;
                if (has_prev) {
                    if (multi_mod) {
                        changed = (!had_prev_comp || prev_comp_it->second != target_vis);
                    } else {
                        changed = (prev_mod_it == prev_sections.end() || prev_mod_it->second != target_vis);
                    }
                }
                if (changed) {
                    backend_->SetMaterialSectionVisible(reg.component, 0, sec_idx, target_vis);
                }
                comp_sec_vis[sec_idx] = target_vis;
            }
        }
        // Reconcile any section previously managed by this mod that is no longer in app.section_visible
        for (const auto& [old_sec, _old_v] : prev_sections) {
            if (state.section_visible.count(old_sec) > 0) continue;
            bool had_dissolve = false;
            if (transitions_.CancelSection(reg.component, old_sec, &had_dissolve) && had_dissolve) {
                RecompositeMaterialSlot(reg, old_sec);
            }
            bool remaining_vis = true;
            if (ComputeCompositedSectionVisibility(reg, old_sec, remaining_vis)) {
                backend_->SetMaterialSectionVisible(reg.component, 0, old_sec, remaining_vis);
                comp_sec_vis[old_sec] = remaining_vis;
            } else {
                comp_sec_vis.erase(old_sec);
                backend_->SetMaterialSectionVisible(reg.component, 0, old_sec, true);
            }
        }
    }

    // 2) Morph targets (Diff-Only! Zero-alloc in-place fast path for single-mod; cooperative max-magnitude composite when stacked!)
    //    Supports Body + optional sibling Face/Hair targets with zero overhead when unused.
    if (dirty_mask & kDirtyMorphs) {
        ScopedUsAccum morph_timer(tick_perf_.morph_us);
        const bool multi_mod = reg.matched_mod_ids.size() > 1;
        auto apply_morph_target = [&](UeComponentHandle target_comp,
                                      std::unordered_map<std::string, double>& state_map,
                                      std::unordered_map<std::string, double>& app_map,
                                      std::unordered_map<std::string, double> SectionAppearanceState::*member_ptr) {
            if (target_comp == 0 || (app_map.empty() && state_map.empty())) return;
            if (!multi_mod) {
                for (const auto& [mname, w] : app_map) {
                    auto [it, ins] = state_map.try_emplace(mname, w);
                    bool changed = false;
                    if (!has_prev) {
                        if (std::fabs(w) > 1e-4) {
                            changed = true;
                        } else if (had_prior && !ins && std::fabs(it->second) > 1e-4) {
                            changed = true;
                        }
                    } else {
                        changed = (ins || std::fabs(it->second - w) > 1e-4);
                    }
                    it->second = w;
                    if (changed) {
                        backend_->SetMorphTargetWeight(target_comp, mname, static_cast<float>(w));
                    }
                }
                if (state_map.size() != app_map.size()) {
                    for (auto it = state_map.begin(); it != state_map.end(); ) {
                        if (app_map.find(it->first) == app_map.end()) {
                            if (std::fabs(it->second) > 1e-4) {
                                backend_->SetMorphTargetWeight(target_comp, it->first, 0.0f);
                            }
                            it = state_map.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
            } else {
                const auto prev_morphs = std::move(state_map);
                state_map = std::move(app_map);
                auto composite_morph = [&](const std::string& mname) -> double {
                    double best = 0.0;
                    for (const auto& mid : reg.matched_mod_ids) {
                        const auto mit = mod_map.find(mid);
                        if (mit == mod_map.end()) continue;
                        const auto& mm = (mit->second).*member_ptr;
                        const auto mv = mm.find(mname);
                        if (mv != mm.end() && std::fabs(mv->second) >= std::fabs(best)) {
                            best = mv->second;
                        }
                    }
                    return best;
                };
                for (const auto& [mname, w] : state_map) {
                    const auto pm = prev_morphs.find(mname);
                    const bool mod_changed = !has_prev
                                                 ? (std::fabs(w) > 1e-4 || (had_prior && pm != prev_morphs.end() && std::fabs(pm->second) > 1e-4))
                                                 : (pm == prev_morphs.end() || std::fabs(pm->second - w) > 1e-4);
                    if (mod_changed) {
                        backend_->SetMorphTargetWeight(target_comp, mname, static_cast<float>(composite_morph(mname)));
                    }
                }
                for (const auto& [mname, old_w] : prev_morphs) {
                    if (state_map.find(mname) == state_map.end() && std::fabs(old_w) > 1e-4) {
                        backend_->SetMorphTargetWeight(target_comp, mname, static_cast<float>(composite_morph(mname)));
                    }
                }
            }
        };

        apply_morph_target(reg.component, state.morph_values, app.morph_values, &SectionAppearanceState::morph_values);
        if (!app.face_morph_values.empty() || !state.face_morph_values.empty()) {
            const UeComponentHandle face_comp = ResolveTargetMeshComp(reg.component, MeshComponentTarget::Face, false);
            if (face_comp != 0 && face_comp != reg.component) {
                last_sibling_targets_[reg.component].face_morph_comp = face_comp;
            }
            apply_morph_target(face_comp, state.face_morph_values, app.face_morph_values, &SectionAppearanceState::face_morph_values);
        }
        if (!app.hair_morph_values.empty() || !state.hair_morph_values.empty()) {
            const UeComponentHandle hair_comp = ResolveTargetMeshComp(reg.component, MeshComponentTarget::Hair, false);
            if (hair_comp != 0 && hair_comp != reg.component) {
                last_sibling_targets_[reg.component].hair_morph_comp = hair_comp;
            }
            apply_morph_target(hair_comp, state.hair_morph_values, app.hair_morph_values, &SectionAppearanceState::hair_morph_values);
        }
    }

    // 3) Native UE AnimInstance / PostProcessAnimInstance variables ([AnimVar*], Diff-Only + single-lock batch push!)
    //    Supports Body + optional sibling Face/Hair targets (falls back cleanly to Body when Face uses LeaderPose).
    if ((dirty_mask & kDirtyAnimVars) && !reg.is_poseable_mesh) {
        ScopedUsAccum anim_var_timer(tick_perf_.anim_var_us);
        const bool multi_mod = reg.matched_mod_ids.size() > 1;
        auto apply_anim_vars_target = [&](UeComponentHandle target_comp,
                                          std::unordered_map<std::string, double>& state_sc,
                                          std::unordered_map<std::string, double>& app_sc,
                                          std::unordered_map<std::string, std::array<float, 3>>& state_vec,
                                          std::unordered_map<std::string, std::array<float, 3>>& app_vec,
                                          std::unordered_map<std::string, double> SectionAppearanceState::*sc_ptr,
                                          std::unordered_map<std::string, std::array<float, 3>> SectionAppearanceState::*vec_ptr) {
            if (target_comp == 0 ||
                (app_sc.empty() && state_sc.empty() && app_vec.empty() && state_vec.empty())) return;
            anim_scalar_batch_scratch_.clear();
            anim_vec_batch_scratch_.clear();
            std::vector<std::string> dropped_av_names;
            std::vector<std::string> dropped_avv_names;
            if (!multi_mod) {
                for (const auto& [pname, val] : app_sc) {
                    auto [it, ins] = state_sc.try_emplace(pname, val);
                    const bool changed = !has_prev || refresh_vars || ins || std::fabs(it->second - val) > 1e-4;
                    it->second = val;
                    if (changed) {
                        anim_scalar_batch_scratch_.push_back({&it->first, val});
                    }
                }
                if (state_sc.size() != app_sc.size()) {
                    for (auto it = state_sc.begin(); it != state_sc.end(); ) {
                        if (app_sc.find(it->first) == app_sc.end()) {
                            if (std::fabs(it->second) > 1e-4) dropped_av_names.push_back(it->first);
                            it = state_sc.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    for (const auto& dn : dropped_av_names) {
                        anim_scalar_batch_scratch_.push_back({&dn, 0.0});
                    }
                }
                for (const auto& [pname, v3] : app_vec) {
                    auto [it, ins] = state_vec.try_emplace(pname, v3);
                    const bool changed = !has_prev || refresh_vars || ins ||
                                         std::fabs(it->second[0] - v3[0]) > 1e-4f ||
                                         std::fabs(it->second[1] - v3[1]) > 1e-4f ||
                                         std::fabs(it->second[2] - v3[2]) > 1e-4f;
                    it->second = v3;
                    if (changed) {
                        anim_vec_batch_scratch_.push_back({&it->first, v3});
                    }
                }
                if (state_vec.size() != app_vec.size()) {
                    for (auto it = state_vec.begin(); it != state_vec.end(); ) {
                        if (app_vec.find(it->first) == app_vec.end()) {
                            if (std::fabs(it->second[0]) > 1e-4f || std::fabs(it->second[1]) > 1e-4f ||
                                std::fabs(it->second[2]) > 1e-4f) {
                                dropped_avv_names.push_back(it->first);
                            }
                            it = state_vec.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    for (const auto& dn : dropped_avv_names) {
                        anim_vec_batch_scratch_.push_back({&dn, {0.0f, 0.0f, 0.0f}});
                    }
                }
                if (!anim_scalar_batch_scratch_.empty() || !anim_vec_batch_scratch_.empty()) {
                    backend_->SetAnimInstancePropsBatch(
                        target_comp, anim_scalar_batch_scratch_, anim_vec_batch_scratch_);
                }
            } else {
                const auto prev_av = std::move(state_sc);
                const auto prev_avv = std::move(state_vec);
                state_sc = std::move(app_sc);
                state_vec = std::move(app_vec);
                auto composite_av = [&](const std::string& pname) -> double {
                    double best = 0.0;
                    for (const auto& mid : reg.matched_mod_ids) {
                        const auto mit = mod_map.find(mid);
                        if (mit == mod_map.end()) continue;
                        const auto& sm = (mit->second).*sc_ptr;
                        const auto av = sm.find(pname);
                        if (av != sm.end() && std::fabs(av->second) >= std::fabs(best)) {
                            best = av->second;
                        }
                    }
                    return best;
                };
                auto composite_avv = [&](const std::string& pname) -> std::array<float, 3> {
                    std::array<float, 3> best{0.0f, 0.0f, 0.0f};
                    float best_n2 = -1.0f;
                    for (const auto& mid : reg.matched_mod_ids) {
                        const auto mit = mod_map.find(mid);
                        if (mit == mod_map.end()) continue;
                        const auto& vm = (mit->second).*vec_ptr;
                        const auto av = vm.find(pname);
                        if (av != vm.end()) {
                            const auto& c = av->second;
                            const float n2 = c[0] * c[0] + c[1] * c[1] + c[2] * c[2];
                            if (n2 >= best_n2) {
                                best_n2 = n2;
                                best = c;
                            }
                        }
                    }
                    return best;
                };
                for (const auto& [pname, val] : state_sc) {
                    bool changed = !has_prev || refresh_vars;
                    if (has_prev && !refresh_vars) {
                        const auto pa = prev_av.find(pname);
                        changed = (pa == prev_av.end() || std::fabs(pa->second - val) > 1e-4);
                    }
                    if (changed) {
                        anim_scalar_batch_scratch_.push_back({&pname, composite_av(pname)});
                    }
                }
                for (const auto& [pname, old_v] : prev_av) {
                    if (state_sc.find(pname) == state_sc.end() && std::fabs(old_v) > 1e-4) {
                        anim_scalar_batch_scratch_.push_back({&pname, composite_av(pname)});
                    }
                }
                for (const auto& [pname, v3] : state_vec) {
                    bool changed = !has_prev || refresh_vars;
                    if (has_prev && !refresh_vars) {
                        const auto pv = prev_avv.find(pname);
                        changed = (pv == prev_avv.end() ||
                                   std::fabs(pv->second[0] - v3[0]) > 1e-4f ||
                                   std::fabs(pv->second[1] - v3[1]) > 1e-4f ||
                                   std::fabs(pv->second[2] - v3[2]) > 1e-4f);
                    }
                    if (changed) {
                        anim_vec_batch_scratch_.push_back({&pname, composite_avv(pname)});
                    }
                }
                for (const auto& [pname, old_v] : prev_avv) {
                    if (state_vec.find(pname) == state_vec.end() &&
                        (std::fabs(old_v[0]) > 1e-4f || std::fabs(old_v[1]) > 1e-4f || std::fabs(old_v[2]) > 1e-4f)) {
                        anim_vec_batch_scratch_.push_back({&pname, composite_avv(pname)});
                    }
                }
                if (!anim_scalar_batch_scratch_.empty() || !anim_vec_batch_scratch_.empty()) {
                    backend_->SetAnimInstancePropsBatch(
                        target_comp, anim_scalar_batch_scratch_, anim_vec_batch_scratch_);
                }
            }
        };

        apply_anim_vars_target(
            reg.component, state.anim_vars, app.anim_vars, state.anim_vec_vars, app.anim_vec_vars,
            &SectionAppearanceState::anim_vars, &SectionAppearanceState::anim_vec_vars);
        if (!app.face_anim_vars.empty() || !state.face_anim_vars.empty() ||
            !app.face_anim_vec_vars.empty() || !state.face_anim_vec_vars.empty()) {
            const UeComponentHandle face_comp = ResolveTargetMeshComp(reg.component, MeshComponentTarget::Face, true);
            if (face_comp != 0 && face_comp != reg.component) {
                last_sibling_targets_[reg.component].face_anim_comp = face_comp;
            }
            apply_anim_vars_target(
                face_comp, state.face_anim_vars, app.face_anim_vars, state.face_anim_vec_vars, app.face_anim_vec_vars,
                &SectionAppearanceState::face_anim_vars, &SectionAppearanceState::face_anim_vec_vars);
        }
        if (!app.hair_anim_vars.empty() || !state.hair_anim_vars.empty() ||
            !app.hair_anim_vec_vars.empty() || !state.hair_anim_vec_vars.empty()) {
            const UeComponentHandle hair_comp = ResolveTargetMeshComp(reg.component, MeshComponentTarget::Hair, true);
            if (hair_comp != 0 && hair_comp != reg.component) {
                last_sibling_targets_[reg.component].hair_anim_comp = hair_comp;
            }
            apply_anim_vars_target(
                hair_comp, state.hair_anim_vars, app.hair_anim_vars, state.hair_anim_vec_vars, app.hair_anim_vec_vars,
                &SectionAppearanceState::hair_anim_vars, &SectionAppearanceState::hair_anim_vec_vars);
        }
    }

    // 3b) Skeletal animation reconciliation (initial bind, PPABP remount, live speed_variable, sync_anim, and when= gate changes!)
    if (!prog.animations.empty() && !reg.is_poseable_mesh &&
        (anims_dirty || refresh_vars || !had_prior || (force_apply && (dirty_mask & kDirtyAnimations))) &&
        !store.IsGlobalPaused() && (reg.source != EntitySource::Ui || cfg_.sync_ui_preview_with_world)) {
        const auto* mst = store.FindState(prog.mod_id);
        const size_t nanims = prog.animations.size();
        std::vector<uint8_t> cutscene_ok_v(nanims, 0u);
        std::vector<uint8_t> when_ok_v(nanims, 0u);
        std::vector<uint8_t> is_playing_v(nanims, 0u);
        std::vector<uint8_t> should_play_v(nanims, 0u);
        std::vector<size_t> bfs_q;

        for (size_t ai = 0; ai < nanims; ++ai) {
            const auto& anim = prog.animations[ai];
            is_playing_v[ai] = store.IsAnimationPlaying(prog.mod_id, static_cast<int>(ai)) ? 1u : 0u;
            cutscene_ok_v[ai] =
                !((reg.source == EntitySource::Cutscene || env_ctx.game_in_cutscene) && !anim.allow_in_cutscene) ? 1u : 0u;
            bool wok = true;
            if (!anim.when_expr.IsEmpty() && mst) {
                ExprEvalContext actx = ctx;
                actx.vars = mst->effective.data();
                actx.var_count = mst->effective.size();
                actx.interacts = mst->interact_states.data();
                actx.interact_count = mst->interact_states.size();
                actx.anims = mst->anim_states.data();
                actx.anim_count = mst->anim_states.size();
                double gv = 0.0;
                std::string err;
                wok = EvalExpression(anim.when_expr, actx, gv, err) && (std::fabs(gv) >= 1e-12);
            }
            when_ok_v[ai] = wok ? 1u : 0u;
            const bool loop_or_controller = anim.loop || (anim.ue_asset_path.empty() && !anim.sync_anims.empty());
            if (loop_or_controller && is_playing_v[ai] && cutscene_ok_v[ai] && when_ok_v[ai]) {
                should_play_v[ai] = 1u;
                bfs_q.push_back(ai);
            }
        }
        // Cycle-safe propagation of active looping/when-gated animations to their sync_anim companions
        for (size_t qi = 0; qi < bfs_q.size(); ++qi) {
            const auto& src = prog.animations[bfs_q[qi]];
            for (const auto& sid : src.sync_anims) {
                const std::string low_sid = ToLowerAscii(sid);
                auto sit = prog.anim_to_index.find(low_sid);
                if (sit == prog.anim_to_index.end() && low_sid.size() > 9 && low_sid.compare(0, 9, "animation") == 0) {
                    sit = prog.anim_to_index.find(low_sid.substr(9));
                }
                if (sit == prog.anim_to_index.end()) continue;
                const size_t ci = static_cast<size_t>(sit->second);
                if (ci < nanims && !should_play_v[ci] && cutscene_ok_v[ci] && when_ok_v[ci] &&
                    (prog.animations[ci].loop || prog.animations[ci].ue_asset_path.empty())) {
                    should_play_v[ci] = 1u;
                    bfs_q.push_back(ci);
                }
            }
        }

        // Pre-resolve target_comp for all should_play animations so Pass 1 (stops) can preserve shared Montage
        // instances for smooth in-place Montage_JumpToSection handoff in Pass 2!
        std::vector<UeComponentHandle> resolved_targets(nanims, 0);
        std::unordered_set<std::string> active_should_ids;
        for (size_t ai = 0; ai < nanims; ++ai) {
            if (!should_play_v[ai]) continue;
            const auto& anim = prog.animations[ai];
            active_should_ids.insert(anim.id);
            if (anim.ue_asset_path.empty()) continue;
            const bool uses_ppabp =
                anim.mode == AnimPlayMode::LayeredBone || anim.mode == AnimPlayMode::Additive ||
                anim.phase == PhysicsPhase::Post || ToLowerAscii(anim.slot_name).rfind("spf", 0) == 0;
            if (uses_ppabp && !prog.physics_layers.empty() && !allow_live_reinit) continue;
            resolved_targets[ai] = ResolveTargetMeshComp(reg.component, anim.target_component, true);
        }

        // Pass 1: Stop inactive animations (strictly matching mod_id + id + path so sibling sections never kill each other!)
        for (size_t ai = 0; ai < nanims; ++ai) {
            const auto& anim = prog.animations[ai];
            if (anim.ue_asset_path.empty() || should_play_v[ai]) continue;
            if (!cutscene_ok_v[ai] || !when_ok_v[ai] || !is_playing_v[ai]) {
                if (auto playing = owned_animations_.find(reg.component); playing != owned_animations_.end()) {
                    auto& list = playing->second;
                    auto oit = std::find_if(list.begin(), list.end(), [&](const OwnedAnimation& a) {
                        return a.mod_id == prog.mod_id && a.id == anim.id && a.path == anim.ue_asset_path;
                    });
                    if (oit != list.end()) {
                        const UeComponentHandle stop_comp = oit->target_comp ? oit->target_comp : reg.component;
                        // Check if Pass 2 will immediately jump/reuse this exact (stop_comp, path, slot_name)
                        bool handed_off = false;
                        for (size_t aj = 0; aj < nanims; ++aj) {
                            if (should_play_v[aj] && resolved_targets[aj] == stop_comp &&
                                prog.animations[aj].ue_asset_path == anim.ue_asset_path &&
                                EqualsIgnoreCase(prog.animations[aj].slot_name, oit->slot_name)) {
                                handed_off = true;
                                break;
                            }
                        }
                        if (!handed_off) {
                            list.erase(oit);
                            if (list.empty()) owned_animations_.erase(playing);
                            if (stop_comp != 0 && backend_->IsComponentAlive(stop_comp)) {
                                backend_->StopCharacterAnimationAsset(
                                    stop_comp, anim.ue_asset_path, static_cast<float>(anim.blend_out));
                            }
                        }
                    }
                }
            }
        }

        // Pass 2: Start / section-jump / rate-update active animations
        for (size_t ai = 0; ai < nanims; ++ai) {
            if (!should_play_v[ai]) continue;
            const auto& anim = prog.animations[ai];
            if (anim.ue_asset_path.empty()) continue;
            const UeComponentHandle target_comp = resolved_targets[ai];
            if (target_comp == 0) continue;

            float rate = static_cast<float>(anim.play_rate);
            if (!anim.speed_expr.IsEmpty() && mst) {
                ExprEvalContext actx = ctx;
                actx.vars = mst->effective.data();
                actx.var_count = mst->effective.size();
                actx.interacts = mst->interact_states.data();
                actx.interact_count = mst->interact_states.size();
                actx.anims = mst->anim_states.data();
                actx.anim_count = mst->anim_states.size();
                double sv = anim.play_rate;
                std::string err;
                if (EvalExpression(anim.speed_expr, actx, sv, err) && std::isfinite(sv) && sv > 0.0) {
                    rate = static_cast<float>(std::clamp(sv, 0.05, 10.0));
                }
            }
            auto& list = owned_animations_[reg.component];
            // Stop any stale entry for this exact (mod_id, id) that previously played on a DIFFERENT target_comp
            for (auto pit = list.begin(); pit != list.end(); ) {
                const UeComponentHandle pit_comp = pit->target_comp ? pit->target_comp : reg.component;
                if (pit->mod_id == prog.mod_id && pit->id == anim.id && pit_comp != target_comp) {
                    if (backend_->IsComponentAlive(pit_comp)) {
                        backend_->StopCharacterAnimationAsset(pit_comp, pit->path, pit->blend_out);
                    }
                    pit = list.erase(pit);
                } else {
                    ++pit;
                }
            }
            // Preempt ONLY conflicting OwnedAnimation on the same (target_comp, slot_name):
            //   - Exempt same Montage asset (allows smooth in-place Montage_JumpToSection!)
            //   - Exempt active co-synced partners in this exact tick (prevents self-preemption on LeaderPose fallback!)
            for (auto pit = list.begin(); pit != list.end(); ) {
                const UeComponentHandle pit_comp = pit->target_comp ? pit->target_comp : reg.component;
                const bool same_montage = (pit->path == anim.ue_asset_path);
                const bool co_active = (pit->mod_id == prog.mod_id && active_should_ids.count(pit->id) > 0);
                if (pit_comp == target_comp &&
                    EqualsIgnoreCase(pit->slot_name, anim.slot_name) &&
                    !same_montage && !co_active) {
                    if (backend_->IsComponentAlive(pit_comp)) {
                        backend_->StopCharacterAnimationAsset(pit_comp, pit->path, pit->blend_out);
                    }
                    pit = list.erase(pit);
                } else {
                    ++pit;
                }
            }
            auto oit = std::find_if(list.begin(), list.end(), [&](const OwnedAnimation& a) {
                const UeComponentHandle ac = a.target_comp ? a.target_comp : reg.component;
                return ac == target_comp && a.path == anim.ue_asset_path &&
                       EqualsIgnoreCase(a.slot_name, anim.slot_name);
            });
            if (oit != list.end() && !refresh_vars &&
                oit->mod_id == prog.mod_id && oit->id == anim.id &&
                std::fabs(oit->last_rate - rate) < 1e-4f &&
                EqualsIgnoreCase(oit->section_name, anim.section_name)) {
                continue; // Already playing this exact animation, rate & section on the live AnimInstance!
            }
            if (oit == list.end()) {
                list.push_back(OwnedAnimation{prog.mod_id, anim.id, anim.ue_asset_path, anim.slot_name,
                                              anim.section_name, target_comp,
                                              static_cast<float>(anim.blend_out), rate});
            } else {
                oit->mod_id = prog.mod_id;
                oit->id = anim.id;
                oit->slot_name = anim.slot_name;
                oit->section_name = anim.section_name;
                oit->target_comp = target_comp;
                oit->blend_out = static_cast<float>(anim.blend_out);
                oit->last_rate = rate;
            }
            backend_->PlayCharacterAnimationAsset(
                target_comp, anim.ue_asset_path, anim.mode, anim.slot_name, anim.loop,
                rate, static_cast<float>(anim.blend_in), static_cast<float>(anim.blend_out),
                anim.phase, anim.section_name);
        }
    }

    // 4) Material assets, MID textures, scalars & vectors (O(M) Diff-Only!)
    // Global [MaterialOverride*] rules are applied strictly via ApplyGlobalMaterialRulesToComponent so toggling
    // a global material LogicMod OFF cleanly restores CharacterMod slots via RecompositeMaterialSlot!
    if (dirty_mask & kDirtyMaterials) {
        ScopedUsAccum mat_timer(tick_perf_.material_us);
        // Collect any slots where this mod dropped a previously applied asset/opacity/texture/scalar/vector override
        // (e.g. toggling a state off or a [MaterialOverride*] when= flipping false) for cooperative slot recomposition!
        std::unordered_set<int> dropped_slots;
        if (has_prev) {
            for (const auto& pma : state.mat_assets) {
                if (pma.slot_index < 0) continue;
                bool kept = false;
                for (const auto& ma : app.mat_assets) {
                    if (ma.slot_index == pma.slot_index) { kept = true; break; }
                }
                if (!kept) dropped_slots.insert(pma.slot_index);
            }
            for (const auto& pop : state.mat_opacities) {
                if (pop.slot_index < 0) continue;
                bool kept = false;
                for (const auto& op : app.mat_opacities) {
                    if (op.slot_index == pop.slot_index) { kept = true; break; }
                }
                if (!kept) dropped_slots.insert(pop.slot_index);
            }
            for (const auto& ptx : state.mat_textures) {
                if (ptx.slot_index < 0) continue;
                bool kept = false;
                for (const auto& tx : app.mat_textures) {
                    if (tx.slot_index == ptx.slot_index && EqualsIgnoreCase(tx.param_name, ptx.param_name)) {
                        kept = true;
                        break;
                    }
                }
                if (!kept) dropped_slots.insert(ptx.slot_index);
            }
            for (const auto& psc : state.mat_scalars) {
                if (psc.slot_index < 0) continue;
                bool kept = false;
                for (const auto& sc : app.mat_scalars) {
                    if (sc.slot_index == psc.slot_index && EqualsIgnoreCase(sc.param_name, psc.param_name)) {
                        kept = true;
                        break;
                    }
                }
                if (!kept) dropped_slots.insert(psc.slot_index);
            }
            for (const auto& pvc : state.mat_vectors) {
                if (pvc.slot_index < 0) continue;
                bool kept = false;
                for (const auto& vc : app.mat_vectors) {
                    if (vc.slot_index == pvc.slot_index && EqualsIgnoreCase(vc.param_name, pvc.param_name)) {
                        kept = true;
                        break;
                    }
                }
                if (!kept) dropped_slots.insert(pvc.slot_index);
            }
        }
        std::unordered_set<int> replaced_slots;
        // O(M) indexed diff for large material lists (> 8 items); tiny linear scan otherwise (zero alloc!)
        if (!app.mat_assets.empty()) {
            std::unordered_map<int, std::string_view> prev_idx;
            if (has_prev && state.mat_assets.size() > 8) {
                prev_idx.reserve(state.mat_assets.size());
                for (const auto& pma : state.mat_assets) prev_idx[pma.slot_index] = pma.material_ue_path;
            }
            for (const auto& ma : app.mat_assets) {
                if (dropped_slots.count(ma.slot_index) > 0) continue; // Will be replayed cleanly by RecompositeMaterialSlot
                bool changed = !has_prev;
                if (has_prev) {
                    if (!prev_idx.empty()) {
                        const auto it = prev_idx.find(ma.slot_index);
                        changed = (it == prev_idx.end() || it->second != ma.material_ue_path);
                    } else {
                        changed = true;
                        for (const auto& pma : state.mat_assets) {
                            if (pma.slot_index == ma.slot_index && pma.material_ue_path == ma.material_ue_path) {
                                changed = false;
                                break;
                            }
                        }
                    }
                }
                if (changed) {
                    backend_->SetMaterialAsset(reg.component, ma.slot_index, ma.material_ue_path);
                    replaced_slots.insert(ma.slot_index);
                }
            }
        }
        if (!app.mat_opacities.empty()) {
            std::unordered_map<int, const MaterialOpacityOverrideItem*> prev_idx;
            if (has_prev && state.mat_opacities.size() > 8) {
                prev_idx.reserve(state.mat_opacities.size());
                for (const auto& pop : state.mat_opacities) prev_idx[pop.slot_index] = &pop;
            }
            for (const auto& op : app.mat_opacities) {
                if (op.slot_index < 0 || dropped_slots.count(op.slot_index) > 0) continue;
                bool changed = !has_prev || (replaced_slots.count(op.slot_index) > 0);
                bool mode_swapped = false;
                if (!changed && has_prev) {
                    if (!prev_idx.empty()) {
                        const auto it = prev_idx.find(op.slot_index);
                        changed = (it == prev_idx.end() ||
                                   std::fabs(it->second->opacity - op.opacity) > 1e-4f ||
                                   it->second->translucent_mode != op.translucent_mode);
                        mode_swapped = (it == prev_idx.end() || it->second->translucent_mode != op.translucent_mode);
                    } else {
                        changed = true;
                        for (const auto& pop : state.mat_opacities) {
                            if (pop.slot_index == op.slot_index &&
                                std::fabs(pop.opacity - op.opacity) <= 1e-4f &&
                                pop.translucent_mode == op.translucent_mode) {
                                changed = false;
                                break;
                            }
                            if (pop.slot_index == op.slot_index && pop.translucent_mode != op.translucent_mode) {
                                mode_swapped = true;
                            }
                        }
                    }
                }
                if (changed) {
                    backend_->SetMaterialSlotOpacity(
                        reg.component, op.slot_index, op.opacity, op.translucent_mode,
                        op.translucent_parent_path, op.opacity_param_name);
                    if (mode_swapped || op.translucent_mode) replaced_slots.insert(op.slot_index);
                }
            }
        }
        auto make_slot_param_key = [](int slot, std::string_view param) {
            std::string k;
            k.reserve(param.size() + 12);
            k = std::to_string(slot);
            k.push_back(':');
            k.append(param.data(), param.size());
            return k;
        };
        if (!app.mat_textures.empty()) {
            std::unordered_map<std::string, std::string_view> prev_idx;
            bool idx_built = false;
            for (size_t i = 0; i < app.mat_textures.size(); ++i) {
                const auto& tx = app.mat_textures[i];
                if (dropped_slots.count(tx.slot_index) > 0) continue;
                bool changed = !has_prev || (replaced_slots.count(tx.slot_index) > 0);
                if (!changed && has_prev) {
                    if (i < state.mat_textures.size() &&
                        state.mat_textures[i].slot_index == tx.slot_index &&
                        state.mat_textures[i].param_name == tx.param_name) {
                        changed = (state.mat_textures[i].texture_ue_path != tx.texture_ue_path);
                    } else if (state.mat_textures.size() > 8) {
                        if (!idx_built) {
                            idx_built = true;
                            prev_idx.reserve(state.mat_textures.size());
                            for (const auto& ptx : state.mat_textures) {
                                prev_idx.emplace(make_slot_param_key(ptx.slot_index, ptx.param_name), ptx.texture_ue_path);
                            }
                        }
                        const auto it = prev_idx.find(make_slot_param_key(tx.slot_index, tx.param_name));
                        changed = (it == prev_idx.end() || it->second != tx.texture_ue_path);
                    } else {
                        changed = true;
                        for (const auto& ptx : state.mat_textures) {
                            if (ptx.slot_index == tx.slot_index && ptx.param_name == tx.param_name &&
                                ptx.texture_ue_path == tx.texture_ue_path) {
                                changed = false;
                                break;
                            }
                        }
                    }
                }
                if (changed) backend_->SetMaterialTextureParam(reg.component, tx.slot_index, tx.param_name, tx.texture_ue_path);
            }
        }
        if (!app.mat_scalars.empty()) {
            std::unordered_map<std::string, double> prev_idx;
            bool idx_built = false;
            for (size_t i = 0; i < app.mat_scalars.size(); ++i) {
                const auto& sc = app.mat_scalars[i];
                if (dropped_slots.count(sc.slot_index) > 0) continue;
                bool changed = !has_prev || (replaced_slots.count(sc.slot_index) > 0);
                if (!changed && has_prev) {
                    if (i < state.mat_scalars.size() &&
                        state.mat_scalars[i].slot_index == sc.slot_index &&
                        state.mat_scalars[i].param_name == sc.param_name) {
                        changed = std::fabs(state.mat_scalars[i].value - sc.value) > 1e-4;
                    } else if (state.mat_scalars.size() > 8) {
                        if (!idx_built) {
                            idx_built = true;
                            prev_idx.reserve(state.mat_scalars.size());
                            for (const auto& psc : state.mat_scalars) {
                                prev_idx.emplace(make_slot_param_key(psc.slot_index, psc.param_name), psc.value);
                            }
                        }
                        const auto it = prev_idx.find(make_slot_param_key(sc.slot_index, sc.param_name));
                        changed = (it == prev_idx.end() || std::fabs(it->second - sc.value) > 1e-4);
                    } else {
                        changed = true;
                        for (const auto& psc : state.mat_scalars) {
                            if (psc.slot_index == sc.slot_index && psc.param_name == sc.param_name) {
                                changed = std::fabs(psc.value - sc.value) > 1e-4;
                                break;
                            }
                        }
                    }
                }
                if (changed) backend_->SetMaterialScalarParam(reg.component, sc.slot_index, sc.param_name, static_cast<float>(sc.value));
            }
        }
        if (!app.mat_vectors.empty()) {
            std::unordered_map<std::string, std::array<float, 4>> prev_idx;
            bool idx_built = false;
            for (size_t i = 0; i < app.mat_vectors.size(); ++i) {
                const auto& vc = app.mat_vectors[i];
                if (dropped_slots.count(vc.slot_index) > 0) continue;
                bool changed = !has_prev || (replaced_slots.count(vc.slot_index) > 0);
                if (!changed && has_prev) {
                    if (i < state.mat_vectors.size() &&
                        state.mat_vectors[i].slot_index == vc.slot_index &&
                        state.mat_vectors[i].param_name == vc.param_name) {
                        const auto& pr = state.mat_vectors[i].rgba;
                        changed = (std::fabs(pr[0] - vc.rgba[0]) > 1e-4f ||
                                   std::fabs(pr[1] - vc.rgba[1]) > 1e-4f ||
                                   std::fabs(pr[2] - vc.rgba[2]) > 1e-4f ||
                                   std::fabs(pr[3] - vc.rgba[3]) > 1e-4f);
                    } else if (state.mat_vectors.size() > 8) {
                        if (!idx_built) {
                            idx_built = true;
                            prev_idx.reserve(state.mat_vectors.size());
                            for (const auto& pvc : state.mat_vectors) {
                                prev_idx.emplace(make_slot_param_key(pvc.slot_index, pvc.param_name), pvc.rgba);
                            }
                        }
                        const auto it = prev_idx.find(make_slot_param_key(vc.slot_index, vc.param_name));
                        changed = (it == prev_idx.end() ||
                                   std::fabs(it->second[0] - vc.rgba[0]) > 1e-4f ||
                                   std::fabs(it->second[1] - vc.rgba[1]) > 1e-4f ||
                                   std::fabs(it->second[2] - vc.rgba[2]) > 1e-4f ||
                                   std::fabs(it->second[3] - vc.rgba[3]) > 1e-4f);
                    } else {
                        changed = true;
                        for (const auto& pvc : state.mat_vectors) {
                            if (pvc.slot_index == vc.slot_index && pvc.param_name == vc.param_name) {
                                changed = (std::fabs(pvc.rgba[0] - vc.rgba[0]) > 1e-4f ||
                                           std::fabs(pvc.rgba[1] - vc.rgba[1]) > 1e-4f ||
                                           std::fabs(pvc.rgba[2] - vc.rgba[2]) > 1e-4f ||
                                           std::fabs(pvc.rgba[3] - vc.rgba[3]) > 1e-4f);
                                break;
                            }
                        }
                    }
                }
                if (changed) {
                    backend_->SetMaterialVectorParam(
                        reg.component, vc.slot_index, vc.param_name,
                        vc.rgba[0], vc.rgba[1], vc.rgba[2], vc.rgba[3]);
                }
            }
        }
        state.mat_assets = std::move(app.mat_assets);
        state.mat_opacities = std::move(app.mat_opacities);
        state.mat_textures = std::move(app.mat_textures);
        state.mat_scalars = std::move(app.mat_scalars);
        state.mat_vectors = std::move(app.mat_vectors);
        for (int dropped_sl : dropped_slots) {
            RecompositeMaterialSlot(reg, dropped_sl);
        }
    }

    // 5) Independent Attachments & Niagara User Params (only when DirtyAttachments!)
    if (dirty_mask & kDirtyAttachments) {
        ScopedUsAccum att_timer(tick_perf_.attach_us);
        SyncAttachments(reg, prog, app, has_prev ? &state : nullptr);
        state.attachment_visible = std::move(app.attachment_visible);
        state.attachment_speed = std::move(app.attachment_speed);
        state.attachment_niagara_params = std::move(app.attachment_niagara_params);
    }
    if (reg.deferred_hidden_dirty_mask != 0u) {
        reg.deferred_hidden_dirty_mask &= ~dirty_mask;
        if (reg.deferred_hidden_dirty_mask == 0u) reg.slept_while_hidden = false;
    }
}

void SpfUeRuntime::SyncAttachments(
    const UeRegisteredComponent& reg,
    const ModProgram& prog,
    const SectionAppearanceState& app_state,
    const SectionAppearanceState* prev_state) {
    if (!backend_) return;
    const bool has_local_decls = std::any_of(
        prog.attachments.begin(), prog.attachments.end(),
        [](const AttachmentDecl& d) { return d.scope != RuleScope::Global; });
    auto ait = attachments_.find(reg.component);
    if (!has_local_decls && ait == attachments_.end()) return;
    auto& recs = (ait != attachments_.end()) ? ait->second : attachments_[reg.component];

    // Prune orphaned attachments for this mod removed/renamed across F10 hot-reload!
    bool pruned_orphan = false;
    for (auto rit = recs.begin(); rit != recs.end(); ) {
        if (rit->mod_id == prog.mod_id) {
            const bool still_declared = std::any_of(
                prog.attachments.begin(), prog.attachments.end(),
                [&](const AttachmentDecl& d) {
                    return d.scope != RuleScope::Global && d.id == rit->attachment_id;
                });
            if (!still_declared) {
                if (rit->child_component != 0) {
                    if (rit->is_niagara) backend_->DestroyNiagara(rit->child_component);
                    else backend_->DestroyAttachment(rit->child_component);
                }
                rit = recs.erase(rit);
                pruned_orphan = true;
                continue;
            }
        }
        ++rit;
    }
    if (pruned_orphan) RecountActiveGroundTraces();

    for (const auto& decl : prog.attachments) {
        if (decl.scope == RuleScope::Global) continue;
        const auto vit = app_state.attachment_visible.find(decl.id);
        const bool want_vis = (vit == app_state.attachment_visible.end()) ? true : vit->second;
        const auto sit = app_state.attachment_speed.find(decl.id);
        const float want_rate = (sit == app_state.attachment_speed.end()) ? 1.0f : static_cast<float>(sit->second);

        auto found = std::find_if(recs.begin(), recs.end(), [&](const UeAttachmentRuntimeRecord& r) {
            return r.mod_id == prog.mod_id && r.attachment_id == decl.id;
        });
        if (found != recs.end() && found->child_component != 0 && !backend_->IsComponentAlive(found->child_component)) {
            global_niagara_param_cache_.erase(found->child_component);
            recs.erase(found);
            found = recs.end();
        }

        auto apply_niagara_params = [&](UeComponentHandle ncomp, bool force_all) {
            const auto npit = app_state.attachment_niagara_params.find(decl.id);
            if (npit == app_state.attachment_niagara_params.end()) return;
            const NiagaraEvaluatedParams* prev_np = nullptr;
            if (!force_all && prev_state) {
                const auto ppit = prev_state->attachment_niagara_params.find(decl.id);
                if (ppit != prev_state->attachment_niagara_params.end()) prev_np = &ppit->second;
            }
            for (const auto& [pname, sval] : npit->second.scalars) {
                bool changed = !prev_np;
                if (prev_np) {
                    const auto it = prev_np->scalars.find(pname);
                    changed = (it == prev_np->scalars.end() || std::fabs(it->second - sval) > 1e-4f);
                }
                if (changed) backend_->SetNiagaraScalarParam(ncomp, pname, sval);
            }
            for (const auto& [pname, v3] : npit->second.vectors) {
                bool changed = !prev_np;
                if (prev_np) {
                    const auto it = prev_np->vectors.find(pname);
                    changed = (it == prev_np->vectors.end() ||
                               std::fabs(it->second[0] - v3[0]) > 1e-4f ||
                               std::fabs(it->second[1] - v3[1]) > 1e-4f ||
                               std::fabs(it->second[2] - v3[2]) > 1e-4f);
                }
                if (changed) backend_->SetNiagaraVectorParam(ncomp, pname, v3[0], v3[1], v3[2]);
            }
            for (const auto& [pname, rgba] : npit->second.colors) {
                bool changed = !prev_np;
                if (prev_np) {
                    const auto it = prev_np->colors.find(pname);
                    changed = (it == prev_np->colors.end() ||
                               std::fabs(it->second[0] - rgba[0]) > 1e-4f ||
                               std::fabs(it->second[1] - rgba[1]) > 1e-4f ||
                               std::fabs(it->second[2] - rgba[2]) > 1e-4f ||
                               std::fabs(it->second[3] - rgba[3]) > 1e-4f);
                }
                if (changed) backend_->SetNiagaraColorParam(ncomp, pname, rgba[0], rgba[1], rgba[2], rgba[3]);
            }
            for (const auto& [pname, sval] : npit->second.mat_scalars) {
                bool changed = !prev_np;
                if (prev_np) {
                    const auto it = prev_np->mat_scalars.find(pname);
                    changed = (it == prev_np->mat_scalars.end() || std::fabs(it->second - sval) > 1e-4f);
                }
                if (changed) backend_->SetNiagaraMidScalarParam(ncomp, pname, sval);
            }
            for (const auto& [pname, rgba] : npit->second.mat_colors) {
                bool changed = !prev_np;
                if (prev_np) {
                    const auto it = prev_np->mat_colors.find(pname);
                    changed = (it == prev_np->mat_colors.end() ||
                               std::fabs(it->second[0] - rgba[0]) > 1e-4f ||
                               std::fabs(it->second[1] - rgba[1]) > 1e-4f ||
                               std::fabs(it->second[2] - rgba[2]) > 1e-4f ||
                               std::fabs(it->second[3] - rgba[3]) > 1e-4f);
                }
                if (changed) backend_->SetNiagaraMidColorParam(ncomp, pname, rgba[0], rgba[1], rgba[2], rgba[3]);
            }
        };

        const bool parent_hidden = backend_->IsComponentHiddenFast(reg.component);
        if (found == recs.end()) {
            const bool is_niagara = decl.mesh_path.empty() && decl.static_mesh_path.empty() && !decl.niagara_path.empty();
            const bool is_static = decl.mesh_path.empty() && !decl.static_mesh_path.empty();
            // Lazy-spawn Niagara attachments: never load/clone/allocate GPU particle systems while visible==false!
            if (is_niagara && !want_vis) continue;
            UeComponentHandle child = 0;
            if (is_niagara) {
                child = backend_->SpawnAndAttachNiagaraEx(reg.component, prog.mod_id, decl);
                if (child != 0) {
                    UeAttachmentRuntimeRecord rec{};
                    rec.mod_id = prog.mod_id;
                    rec.attachment_id = decl.id;
                    rec.child_component = child;
                    rec.is_niagara = true;
                    rec.visible = want_vis;
                    rec.hidden_paused = (want_vis && parent_hidden);
                    rec.ground_trace_enabled = decl.niagara_ground_trace.enabled;
                    rec.ground_trace_dist = decl.niagara_ground_trace.max_dist;
                    rec.ground_trace_interval = decl.niagara_ground_trace.interval;
                    if (const auto npit = app_state.attachment_niagara_params.find(decl.id);
                        npit != app_state.attachment_niagara_params.end() && npit->second.has_ground_trace) {
                        rec.ground_trace_offset = npit->second.ground_trace_offset;
                    }
                    apply_niagara_params(child, true);
                    if (rec.ground_trace_enabled && want_vis && !parent_hidden) {
                        RunSingleGroundTrace(reg.component, rec, true);
                    }
                    backend_->SetNiagaraVisible(child, want_vis && !parent_hidden);
                    recs.push_back(std::move(rec));
                }
            } else if (is_static) {
                child = backend_->SpawnAndAttachStaticMesh(
                    reg.component, decl.static_mesh_path, decl.mount_bone, decl.offset);
                if (child != 0) {
                    backend_->SetAttachmentVisible(child, want_vis);
                    recs.push_back({prog.mod_id, decl.id, child, false, true, false, want_vis, false, 1.0f});
                }
            } else if (!decl.mesh_path.empty()) {
                child = backend_->SpawnAndAttachMesh(
                    reg.component, decl.mesh_path, decl.mount_bone, decl.copy_pose,
                    decl.offset, decl.loop_anim_path, decl.ppabp_path);
                if (child != 0) {
                    backend_->SetAttachmentVisible(child, want_vis);
                    if (!decl.loop_anim_path.empty() && std::fabs(want_rate - 1.0f) > 1e-3f) {
                        backend_->SetAttachmentPlayRate(child, want_rate);
                    }
                    recs.push_back({prog.mod_id, decl.id, child, false, false, false, want_vis, false, want_rate});
                }
            }
        } else {
            const bool became_visible = (!found->visible && want_vis);
            if (found->is_niagara) {
                found->ground_trace_enabled = decl.niagara_ground_trace.enabled;
                found->ground_trace_dist = decl.niagara_ground_trace.max_dist;
                found->ground_trace_interval = decl.niagara_ground_trace.interval;
                bool offset_changed = false;
                if (const auto npit = app_state.attachment_niagara_params.find(decl.id);
                    npit != app_state.attachment_niagara_params.end() && npit->second.has_ground_trace) {
                    const auto& noff = npit->second.ground_trace_offset;
                    offset_changed =
                        std::fabs(noff[0] - found->ground_trace_offset[0]) > 0.1f ||
                        std::fabs(noff[1] - found->ground_trace_offset[1]) > 0.1f ||
                        std::fabs(noff[2] - found->ground_trace_offset[2]) > 0.1f;
                    found->ground_trace_offset = noff;
                }
                const bool effective_vis = want_vis && !parent_hidden;
                const bool prev_effective_vis = found->visible && !found->hidden_paused;
                const bool woke_up = (!prev_effective_vis && effective_vis);
                apply_niagara_params(found->child_component, became_visible || woke_up);
                if (found->ground_trace_enabled && effective_vis && (woke_up || offset_changed)) {
                    found->ground_trace_accum = 0.0;
                    RunSingleGroundTrace(reg.component, *found, woke_up);
                }
                if (prev_effective_vis != effective_vis) {
                    backend_->SetNiagaraVisible(found->child_component, effective_vis);
                }
                found->visible = want_vis;
                found->hidden_paused = (want_vis && parent_hidden);
                if (!effective_vis) {
                    found->ground_trace_accum = 0.0;
                    found->ground_trace_initialized = false;
                }
            } else if (found->visible != want_vis) {
                backend_->SetAttachmentVisible(found->child_component, want_vis);
                found->visible = want_vis;
            }
            if (!found->is_niagara && !found->is_static_mesh && !decl.loop_anim_path.empty() &&
                std::fabs(found->last_play_rate - want_rate) > 1e-3f) {
                backend_->SetAttachmentPlayRate(found->child_component, want_rate);
                found->last_play_rate = want_rate;
            }
        }
    }
    if (recs.empty()) attachments_.erase(reg.component);
    RecountActiveGroundTraces();
}

void SpfUeRuntime::SyncGlobalAttachmentsForComponent(
    const UeRegisteredComponent& reg,
    const std::vector<GlobalAttachmentEvaluation>& evals) {
    if (!backend_) return;
    auto ait = attachments_.find(reg.component);
    if (evals.empty() && ait == attachments_.end()) return;
    auto& recs = (ait != attachments_.end()) ? ait->second : attachments_[reg.component];
    const std::vector<std::string_view> mesh_cands = {reg.mesh_ue_path, reg.mesh_short_name};

    std::unordered_set<std::string> touched_keys;
    auto make_key = [](const std::string& mid, const std::string& aid) {
        return mid + "\x1f" + aid;
    };

    auto apply_global_niagara = [&](UeComponentHandle ncomp, const NiagaraEvaluatedParams& np, bool force_all) {
        auto& prev = global_niagara_param_cache_[ncomp];
        for (const auto& [pname, sval] : np.scalars) {
            auto it = prev.scalars.find(pname);
            if (force_all || it == prev.scalars.end() || std::fabs(it->second - sval) > 1e-4f) {
                backend_->SetNiagaraScalarParam(ncomp, pname, sval);
                prev.scalars[pname] = sval;
            }
        }
        for (const auto& [pname, v3] : np.vectors) {
            auto it = prev.vectors.find(pname);
            if (force_all || it == prev.vectors.end() ||
                std::fabs(it->second[0] - v3[0]) > 1e-4f ||
                std::fabs(it->second[1] - v3[1]) > 1e-4f ||
                std::fabs(it->second[2] - v3[2]) > 1e-4f) {
                backend_->SetNiagaraVectorParam(ncomp, pname, v3[0], v3[1], v3[2]);
                prev.vectors[pname] = v3;
            }
        }
        for (const auto& [pname, rgba] : np.colors) {
            auto it = prev.colors.find(pname);
            if (force_all || it == prev.colors.end() ||
                std::fabs(it->second[0] - rgba[0]) > 1e-4f ||
                std::fabs(it->second[1] - rgba[1]) > 1e-4f ||
                std::fabs(it->second[2] - rgba[2]) > 1e-4f ||
                std::fabs(it->second[3] - rgba[3]) > 1e-4f) {
                backend_->SetNiagaraColorParam(ncomp, pname, rgba[0], rgba[1], rgba[2], rgba[3]);
                prev.colors[pname] = rgba;
            }
        }
        for (const auto& [pname, sval] : np.mat_scalars) {
            auto it = prev.mat_scalars.find(pname);
            if (force_all || it == prev.mat_scalars.end() || std::fabs(it->second - sval) > 1e-4f) {
                backend_->SetNiagaraMidScalarParam(ncomp, pname, sval);
                prev.mat_scalars[pname] = sval;
            }
        }
        for (const auto& [pname, rgba] : np.mat_colors) {
            auto it = prev.mat_colors.find(pname);
            if (force_all || it == prev.mat_colors.end() ||
                std::fabs(it->second[0] - rgba[0]) > 1e-4f ||
                std::fabs(it->second[1] - rgba[1]) > 1e-4f ||
                std::fabs(it->second[2] - rgba[2]) > 1e-4f ||
                std::fabs(it->second[3] - rgba[3]) > 1e-4f) {
                backend_->SetNiagaraMidColorParam(ncomp, pname, rgba[0], rgba[1], rgba[2], rgba[3]);
                prev.mat_colors[pname] = rgba;
            }
        }
    };

    for (const auto& ev : evals) {
        if (!ev.decl) continue;
        const auto& decl = *ev.decl;
        if (!MatchWildcardPatternList(mesh_cands, decl.mesh_match_patterns)) continue;

        touched_keys.insert(make_key(ev.mod_id, decl.id));
        auto found = std::find_if(recs.begin(), recs.end(), [&](const UeAttachmentRuntimeRecord& r) {
            return r.is_global && r.mod_id == ev.mod_id && r.attachment_id == decl.id;
        });
        if (found != recs.end() && found->child_component != 0 && !backend_->IsComponentAlive(found->child_component)) {
            global_niagara_param_cache_.erase(found->child_component);
            recs.erase(found);
            found = recs.end();
        }

        const bool parent_hidden = backend_->IsComponentHiddenFast(reg.component);
        if (found == recs.end()) {
            // Lazy-spawn: never allocate GPU Niagara/Mesh components while effect toggle is OFF!
            if (!ev.visible) continue;
            const bool is_niagara = decl.mesh_path.empty() && decl.static_mesh_path.empty() && !decl.niagara_path.empty();
            const bool is_static = decl.mesh_path.empty() && !decl.static_mesh_path.empty();
            UeComponentHandle child = 0;
            if (is_niagara) {
                child = backend_->SpawnAndAttachNiagaraEx(reg.component, ev.mod_id, decl);
                if (child != 0) {
                    UeAttachmentRuntimeRecord rec{};
                    rec.mod_id = ev.mod_id;
                    rec.attachment_id = decl.id;
                    rec.child_component = child;
                    rec.is_niagara = true;
                    rec.is_global = true;
                    rec.visible = true;
                    rec.hidden_paused = parent_hidden;
                    rec.ground_trace_enabled = decl.niagara_ground_trace.enabled;
                    rec.ground_trace_dist = decl.niagara_ground_trace.max_dist;
                    rec.ground_trace_interval = decl.niagara_ground_trace.interval;
                    if (ev.niagara_params.has_ground_trace) {
                        rec.ground_trace_offset = ev.niagara_params.ground_trace_offset;
                    }
                    apply_global_niagara(child, ev.niagara_params, true);
                    if (rec.ground_trace_enabled && !parent_hidden) {
                        RunSingleGroundTrace(reg.component, rec, true);
                    }
                    backend_->SetNiagaraVisible(child, !parent_hidden);
                    recs.push_back(std::move(rec));
                }
            } else if (is_static) {
                child = backend_->SpawnAndAttachStaticMesh(reg.component, decl.static_mesh_path, decl.mount_bone, decl.offset);
                if (child != 0) {
                    backend_->SetAttachmentVisible(child, true);
                    recs.push_back({ev.mod_id, decl.id, child, false, true, true, true, false, 1.0f});
                }
            } else if (!decl.mesh_path.empty()) {
                child = backend_->SpawnAndAttachMesh(
                    reg.component, decl.mesh_path, decl.mount_bone, decl.copy_pose,
                    decl.offset, decl.loop_anim_path, decl.ppabp_path);
                if (child != 0) {
                    backend_->SetAttachmentVisible(child, true);
                    if (!decl.loop_anim_path.empty() && std::fabs(ev.play_rate - 1.0f) > 1e-3f) {
                        backend_->SetAttachmentPlayRate(child, ev.play_rate);
                    }
                    recs.push_back({ev.mod_id, decl.id, child, false, false, true, true, false, ev.play_rate});
                }
            }
        } else {
            const bool became_visible = (!found->visible && ev.visible);
            if (found->is_niagara) {
                found->ground_trace_enabled = decl.niagara_ground_trace.enabled;
                found->ground_trace_dist = decl.niagara_ground_trace.max_dist;
                found->ground_trace_interval = decl.niagara_ground_trace.interval;
                bool offset_changed = false;
                if (ev.niagara_params.has_ground_trace) {
                    const auto& noff = ev.niagara_params.ground_trace_offset;
                    offset_changed =
                        std::fabs(noff[0] - found->ground_trace_offset[0]) > 0.1f ||
                        std::fabs(noff[1] - found->ground_trace_offset[1]) > 0.1f ||
                        std::fabs(noff[2] - found->ground_trace_offset[2]) > 0.1f;
                    found->ground_trace_offset = noff;
                }
                const bool effective_vis = ev.visible && !parent_hidden;
                const bool prev_effective_vis = found->visible && !found->hidden_paused;
                const bool woke_up = (!prev_effective_vis && effective_vis);
                if (ev.visible) {
                    apply_global_niagara(found->child_component, ev.niagara_params, became_visible || woke_up);
                    if (found->ground_trace_enabled && effective_vis && (woke_up || offset_changed)) {
                        found->ground_trace_accum = 0.0;
                        RunSingleGroundTrace(reg.component, *found, woke_up);
                    }
                }
                if (prev_effective_vis != effective_vis) {
                    backend_->SetNiagaraVisible(found->child_component, effective_vis);
                }
                found->visible = ev.visible;
                found->hidden_paused = (ev.visible && parent_hidden);
                if (!effective_vis) {
                    found->ground_trace_accum = 0.0;
                    found->ground_trace_initialized = false;
                }
            } else if (found->visible != ev.visible) {
                backend_->SetAttachmentVisible(found->child_component, ev.visible);
                found->visible = ev.visible;
            }
            if (!found->is_niagara && !found->is_static_mesh && !decl.loop_anim_path.empty() &&
                std::fabs(found->last_play_rate - ev.play_rate) > 1e-3f) {
                backend_->SetAttachmentPlayRate(found->child_component, ev.play_rate);
                found->last_play_rate = ev.play_rate;
            }
        }
    }

    // Hide any previously spawned global attachment whose rule no longer matches this component
    for (auto& rec : recs) {
        if (!rec.is_global || rec.child_component == 0) continue;
        if (touched_keys.count(make_key(rec.mod_id, rec.attachment_id)) == 0 && rec.visible) {
            if (rec.is_niagara) {
                if (!rec.hidden_paused) backend_->SetNiagaraVisible(rec.child_component, false);
            } else {
                backend_->SetAttachmentVisible(rec.child_component, false);
            }
            rec.visible = false;
            rec.hidden_paused = false;
            rec.ground_trace_accum = 0.0;
            rec.ground_trace_initialized = false;
        }
    }
    if (recs.empty()) attachments_.erase(reg.component);
    RecountActiveGroundTraces();
}

void SpfUeRuntime::DestroyAllNiagaraAttachments() {
    if (!pending_destroy_attachments_.empty()) {
        for (auto it = pending_destroy_attachments_.begin(); it != pending_destroy_attachments_.end(); ) {
            if (it->is_niagara) {
                if (it->child != 0) {
                    global_niagara_param_cache_.erase(it->child);
                    if (backend_) backend_->DestroyNiagara(it->child);
                }
                it = pending_destroy_attachments_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto it = attachments_.begin(); it != attachments_.end(); ) {
        auto& recs = it->second;
        for (auto rit = recs.begin(); rit != recs.end(); ) {
            if (rit->is_niagara) {
                if (rit->child_component != 0) {
                    global_niagara_param_cache_.erase(rit->child_component);
                    if (backend_) backend_->DestroyNiagara(rit->child_component);
                }
                rit = recs.erase(rit);
            } else {
                ++rit;
            }
        }
        if (recs.empty()) {
            it = attachments_.erase(it);
        } else {
            ++it;
        }
    }
    RecountActiveGroundTraces();
}

void SpfUeRuntime::DestroyAllAttachments(UeComponentHandle comp) {
    auto it = attachments_.find(comp);
    if (it == attachments_.end()) return;
    if (backend_) {
        for (const auto& rec : it->second) {
            if (rec.child_component == 0) continue;
            global_niagara_param_cache_.erase(rec.child_component);
            if (rec.is_niagara) backend_->DestroyNiagara(rec.child_component);
            else backend_->DestroyAttachment(rec.child_component);
        }
    } else {
        for (const auto& rec : it->second) {
            if (rec.child_component != 0) global_niagara_param_cache_.erase(rec.child_component);
        }
    }
    attachments_.erase(it);
    RecountActiveGroundTraces();
}

std::unordered_map<std::string, EntityCountSummary> SpfUeRuntime::CollectEntityCounts() const {
    std::unordered_map<std::string, EntityCountSummary> out;
    for (const auto& [_, reg] : components_) {
        for (const auto& mid : reg.matched_mod_ids) {
            if (mid.empty()) continue;
            auto& s = out[mid];
            switch (reg.source) {
                case EntitySource::World: ++s.world_count; break;
                case EntitySource::Npc: ++s.npc_count; break;
                case EntitySource::Cutscene: ++s.cutscene_count; break;
                case EntitySource::Ui: ++s.ui_count; break;
                default: ++s.world_count; break;
            }
        }
    }
    return out;
}

const std::unordered_set<std::string>& SpfUeRuntime::BoundModIdsFast() const {
    if (bound_mod_ids_rev_ != entity_count_revision_) {
        bound_mod_ids_cache_.clear();
        for (const auto& [_, reg] : components_) {
            for (const auto& mid : reg.matched_mod_ids) {
                if (!mid.empty()) bound_mod_ids_cache_.insert(mid);
            }
        }
        bound_mod_ids_rev_ = entity_count_revision_;
    }
    return bound_mod_ids_cache_;
}

std::unordered_set<std::string> SpfUeRuntime::CollectActiveModIds() const {
    std::unordered_set<std::string> out;
    for (const auto& [_, reg] : components_) {
        for (const auto& mid : reg.matched_mod_ids) {
            if (!mid.empty()) out.insert(mid);
        }
    }
    return out;
}

bool SpfUeRuntime::HasBoundPointerConsumer(const SpfStateStore& store) const {
    // One final release tick even if a live mesh became ineligible or vanished.
    if (!active_drag_mod_.empty()) return true;
    if (store.IsGlobalPaused()) return false;
    if (components_.empty() || !store.AnyPointerConsumer()) return false;
    for (const auto& prog : store.Programs()) {
        if (!prog.uses_pointer_or_interact) continue;
        if (!store.IsModInteractEnabled(prog.mod_id)) continue;
        for (const auto& decl : prog.interacts) {
            if (decl.scope == RuleScope::Global) return true;
        }
        for (const auto& [_, reg] : components_) {
            if (reg.is_poseable_mesh || (reg.source == EntitySource::Ui && !cfg_.sync_ui_preview_with_world)) continue;
            if (reg.HasMod(prog.mod_id)) return true;
        }
    }
    return false;
}

bool SpfUeRuntime::AllBoundPointersRequireCursor(const SpfStateStore& store) const {
    if (!active_drag_mod_.empty()) return false;
    if (store.IsGlobalPaused() || components_.empty() || !store.AnyPointerConsumer()) return true;
    const auto& bound_mods = BoundModIdsFast();
    for (const auto& prog : store.Programs()) {
        if (!prog.uses_pointer_or_interact) continue;
        if (!store.IsModInteractEnabled(prog.mod_id)) continue;
        const bool is_bound = (bound_mods.count(prog.mod_id) > 0);
        if (!is_bound) {
            // Even when a LogicMod / unbound mod has no matched mesh, Global [Interact*] zones still bind!
            for (const auto& decl : prog.interacts) {
                if (decl.scope == RuleScope::Global && !decl.require_cursor) return false;
            }
            continue;
        }
        if (prog.interacts.empty()) return false;
        for (const auto& decl : prog.interacts) {
            if (!decl.require_cursor) return false;
        }
    }
    return true;
}

bool SpfUeRuntime::CollectOnScreenActiveModIds(
    std::unordered_set<std::string>& out_on_screen_mods,
    std::unordered_set<std::string>& out_preferred_world_mods,
    std::vector<std::string>* out_off_screen_mods) const {
    out_on_screen_mods.clear();
    out_preferred_world_mods.clear();
    if (out_off_screen_mods) out_off_screen_mods->clear();
    if (!backend_) return false;

    bool any_supported = false;
    std::unordered_set<std::string> all_mods;
    std::unordered_set<std::string> pawn_on_screen;
    std::unordered_set<std::string> world_on_screen;
    std::unordered_set<std::string> ui_visible_fallback;
    std::unordered_set<std::string> any_visible_fallback;

    for (const auto& [comp, reg] : components_) {
        if (reg.matched_mod_ids.empty()) continue;
        if (!backend_->IsComponentAlive(comp)) continue;
        bool needs_visibility_query = !any_supported;
        for (const auto& mid : reg.matched_mod_ids) {
            all_mods.insert(mid);
            if (!needs_visibility_query) {
                if (out_on_screen_mods.count(mid) == 0 ||
                    (reg.is_player_pawn && pawn_on_screen.count(mid) == 0) ||
                    (reg.source == EntitySource::World && world_on_screen.count(mid) == 0)) {
                    needs_visibility_query = true;
                }
            }
        }
        if (!needs_visibility_query) continue;

        const ComponentVisibilityStatus st = backend_->QueryComponentVisibility(comp, reg.source);
        if (st.supported) {
            any_supported = true;
            if (st.visible_unhidden && st.recently_rendered) {
                for (const auto& mid : reg.matched_mod_ids) {
                    out_on_screen_mods.insert(mid);
                    if (reg.is_player_pawn) pawn_on_screen.insert(mid);
                    if (reg.source == EntitySource::World) world_on_screen.insert(mid);
                }
            } else if (st.visible_unhidden) {
                for (const auto& mid : reg.matched_mod_ids) {
                    any_visible_fallback.insert(mid);
                    if (reg.source == EntitySource::Ui) ui_visible_fallback.insert(mid);
                }
            }
        }
    }

    if (!any_supported) {
        return false;
    }

    // If strict WasRecentlyRendered returned 0 components (e.g. Formation SPPresentalRole rendered in a
    // UI/preview pass or paused world where LastRenderTime doesn't tick), fall back cleanly to visible
    // & unhidden UI/presental actors (then any visible unhidden actors) so hotkeys NEVER dead-lock!
    if (out_on_screen_mods.empty()) {
        if (!ui_visible_fallback.empty()) {
            out_on_screen_mods = std::move(ui_visible_fallback);
        } else if (!any_visible_fallback.empty()) {
            out_on_screen_mods = std::move(any_visible_fallback);
        }
    }

    if (!pawn_on_screen.empty()) {
        out_preferred_world_mods = std::move(pawn_on_screen);
    } else {
        out_preferred_world_mods = std::move(world_on_screen);
    }

    if (out_off_screen_mods) {
        for (const auto& mid : all_mods) {
            if (out_on_screen_mods.count(mid) == 0) {
                out_off_screen_mods->push_back(mid);
            }
        }
        std::sort(out_off_screen_mods->begin(), out_off_screen_mods->end());
    }
    return true;
}

} // namespace spf
