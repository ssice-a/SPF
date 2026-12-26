#pragma once

#include "core/spf_mod_program.h"
#include "core/spf_types.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace spf {

// ABI-isolated opaque handles so SPF core compiles cleanly without full UE 5.4 Engine headers
// and supports 100% deterministic offline simulation in unit tests.
using UeComponentHandle = uintptr_t;
using UeAssetHandle = uintptr_t;
using UeAnimInstanceHandle = uintptr_t;
using UeNativePhysicsNodeHandle = uintptr_t;
using UePoseHandle = uintptr_t;

inline std::string ComputeComponentRole(
    EntitySource source,
    bool is_player_pawn,
    std::string_view actor_name,
    std::string_view mesh_short_name,
    std::string_view mesh_ue_path) {
    if (source == EntitySource::Ui) return "ui";
    if (source == EntitySource::Cutscene) return "cutscene";
    if (is_player_pawn) return "player";
    auto has_boss = [](std::string_view sv) {
        if (sv.empty()) return false;
        const std::string low = ToLowerAscii(sv);
        return low.find("boss") != std::string::npos || low.find("enemy") != std::string::npos;
    };
    if (has_boss(actor_name) || has_boss(mesh_short_name) || has_boss(mesh_ue_path)) {
        return "boss";
    }
    if (source == EntitySource::Npc) return "npc";
    return "world";
}

struct UeRegisteredComponent {
    UeComponentHandle component = 0;
    std::string mesh_ue_path; // Normalized /Game/.../SK_xxx
    std::string mesh_short_name;
    std::string actor_name;   // Owning AActor object name (for target.actor_name & boss/player disambiguation)
    std::string role = "world"; // Derived role: "player" | "boss" | "npc" | "cutscene" | "ui" | "world"
    EntitySource source = EntitySource::World;
    bool is_poseable_mesh = false; // UPoseableMeshComponent has no PostProcessAnimInstance
    bool is_player_pawn = false;   // True when component outer == PlayerController::K2_GetPawn()
    bool game_ppabp_disabled = false;
    bool has_game_ppabp = false;
    int32_t ue_obj_index = -1;
    int32_t ue_obj_serial = 0;
    uint64_t bound_time_ms = 0;
    uint32_t deferred_hidden_dirty_mask = 0u; // Continuous domains skipped while pooled/hidden; flushed on first visible tick
    bool slept_while_hidden = false;
    std::string matched_mod_id;               // Primary matched mod (matched_mod_ids[0]), empty if global-only
    std::vector<std::string> matched_mod_ids; // All stacked CharacterMods matching this mesh (ordered by load priority)

    bool HasMod(std::string_view mid) const {
        if (mid.empty()) return false;
        if (EqualsIgnoreCase(matched_mod_id, mid)) return true;
        for (const auto& m : matched_mod_ids) {
            if (EqualsIgnoreCase(m, mid)) return true;
        }
        return false;
    }

    std::string ComputeInstanceScopeKey(InstanceScope scope) const {
        if (scope == InstanceScope::Shared) return {};
        if (scope == InstanceScope::PerRole) return role;
        if (ue_obj_index >= 0) {
            return std::to_string(ue_obj_index) + ":" + std::to_string(ue_obj_serial);
        }
        return std::to_string(static_cast<unsigned long long>(component));
    }

    void PopulateTargetContext(ExprEvalContext& ctx) const {
        ctx.target_source = EntitySourceToString(source);
        ctx.target_is_player = is_player_pawn;
        ctx.target_role = role;
        ctx.target_actor_name = actor_name;
        ctx.target_mesh = mesh_short_name;
        ctx.target_mesh_path = mesh_ue_path;
    }
};

struct NiagaraGroundTraceResult {
    bool traced = false;
    bool has_ground = false;
    float ground_offset_z = 0.0f;
    std::array<float, 3> ground_normal = {0.0f, 0.0f, 1.0f};
};

struct UeAttachmentRuntimeRecord {
    std::string mod_id;
    std::string attachment_id;
    UeComponentHandle child_component = 0;
    bool is_niagara = false;
    bool is_static_mesh = false;
    bool is_global = false;
    bool visible = true;
    bool hidden_paused = false; // Temporarily deactivated while parent actor is hidden in UE actor pool
    float last_play_rate = 1.0f;
    bool ground_trace_enabled = false;
    std::array<float, 3> ground_trace_offset = {0.0f, 0.0f, 0.0f};
    float ground_trace_dist = 500.0f;
    float ground_trace_interval = 0.05f;
    double ground_trace_accum = 0.0;
    bool ground_trace_initialized = false;
    bool last_has_ground = false;
    float last_ground_offset_z = 0.0f;
    std::array<float, 3> last_ground_normal = {0.0f, 0.0f, 1.0f};
};

struct BoneScreenProjection {
    Vec3f world_pos{};
    float screen_x = 0.0f;
    float screen_y = 0.0f;
    float pixels_per_cm = 0.0f;
    bool valid = false;
    // Optional 2x3 screen-space Jacobian columns (screen px per +1 cm along drag_space +X, +Y, +Z).
    // When true, TickPointerInteracts solves the exact Moore-Penrose pseudoinverse for 3D dragging.
    bool has_basis = false;
    Vec2f basis_x{};
    Vec2f basis_y{};
    Vec2f basis_z{};
    Vec3f world_axis_x{1.0f, 0.0f, 0.0f};
    Vec3f world_axis_y{0.0f, 1.0f, 0.0f};
    Vec3f world_axis_z{0.0f, 0.0f, 1.0f};
    // Bone-local and Component-local world frames for pose-invariant surface hit coordinates (bone_x/y/z, local_x/y/z, hit_u/angle).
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
    bool is_partial = false; // True when queried via ScreenAndScale / ScreenPointOnly (upgrade to Full on actual hit)
};

enum class BoneProjectionMode : uint8_t {
    Full = 0,            // Bone transform + comp transform + 3-axis drag Jacobian (6 ProcessEvents)
    ScreenAndScale = 1,  // Bone transform + screen pos + 2-axis pixels_per_cm estimate (4 ProcessEvents)
    ScreenPointOnly = 2, // Bone transform + screen pos only, ideal for capsule bone_b endpoint (2 ProcessEvents)
};

// Runtime parameter payload passed directly into UE's native FAnimNode_KawaiiPhysics /
// FAnimNode_AnimDynamics / Chaos RBAN node (SPF NEVER runs a custom cloth solver).
struct UeNativePhysicsSettings {
    PhysicsBackendKind backend = PhysicsBackendKind::KawaiiPhysics;
    float damping = 0.2f;
    float stiffness = 0.25f;
    float world_damping = 0.75f;     // WorldDampingLocation (uses preview_world_damping when EntitySource::Ui)
    float world_damping_rot = 0.75f; // WorldDampingRotation
    float limit_angle = 14.0f;
    float radius = 3.0f;
    float alpha = 1.0f;
    float gravity_z = 0.0f;
    float dummy_bone_length = -1.0f; // <0 = preserve node's original DummyBoneLength
    float wind_scale = 1.0f;
    float teleport_distance = 300.0f;
    bool enable_wind = false;
    bool has_alpha = false;           // True only when profile explicitly evaluates alpha= (preserves vanilla Float Alpha otherwise)
    bool override_alpha = false;      // Opt-in only: force Curve -> Float (default respects game PhysicsBlend curves)
    bool allow_when_disabled = false; // Opt-in only: force PPABP enabled when game explicitly disabled it
    bool has_gravity_z = false;
    bool has_dummy_bone_length = false;
    bool has_wind_scale = false;
    bool has_enable_wind = false;
    bool has_teleport_distance = false;
    bool chain = false;
    int chain_depth = 0;
    bool reset_on_teleport = true;
};

struct UeMaterialScalarParam {
    std::string name;
    float value = 0.0f;
};

struct UeMaterialVectorParam {
    std::string name;
    std::array<float, 4> rgba = {1.0f, 1.0f, 1.0f, 1.0f};
};

struct UeMaterialTextureParam {
    std::string name;
    std::string texture_path;
};

struct UeMaterialSlotInfo {
    int slot_index = 0;
    std::string slot_name;
    std::string material_name;
    std::string material_path;
    std::string parent_path;
    std::string blend_mode; // "Opaque" / "Masked" / "Translucent" / "Additive" / "Unknown"
    bool is_dynamic_mid = false;
    bool visible = true;
    bool has_spf_override = false;
    bool translucent_swapped = false;
    float opacity = 1.0f;
    std::vector<UeMaterialScalarParam> scalars;
    std::vector<UeMaterialVectorParam> vectors;
    std::vector<UeMaterialTextureParam> textures;
};

struct PhysicsComponentDiagnostic {
    UeComponentHandle component = 0;
    std::string short_name;
    EntitySource source = EntitySource::World;
    std::vector<std::string> matched_bones;
    int overridden_node_count = 0;
    bool unlocked_excluded_cdo = false;
    bool has_ppabp = false;
};

struct ComponentVisibilityStatus {
    bool supported = false;
    bool visible_unhidden = false;   // USceneComponent::IsVisible() && !bHiddenInGame && !Owner->IsHidden()
    bool recently_rendered = false;  // UPrimitiveComponent::WasRecentlyRendered(0.5f)
};

struct RuntimeTickPerfBreakdown {
    uint64_t morph_us = 0;
    uint64_t anim_var_us = 0;
    uint64_t material_us = 0;
    uint64_t attach_us = 0;
    uint64_t trace_us = 0;
    uint64_t section_us = 0;
    uint64_t physics_us = 0;
    uint32_t hidden_skips = 0;
};

// Clean UE 5.4 Engine Backend seam implemented by live UE 5.4 bridge (or mock in offline tests).
class IUeEngineBackend {
public:
    virtual ~IUeEngineBackend() = default;

    // GC-safe component liveness registry (GUObjectArray weak-handle check; never dereferences freed pages!).
    virtual void RegisterTrackedComponent(UeComponentHandle /*comp*/) {}
    virtual void UnregisterTrackedComponent(UeComponentHandle /*comp*/) {}
    virtual bool IsComponentAlive(UeComponentHandle /*comp*/) const { return true; }
    // Resolve sibling Face/Head or Hair USkeletalMeshComponent on the same owning AActor (weak-handle cached).
    virtual UeComponentHandle ResolveSiblingMeshComponent(
        UeComponentHandle parent_comp, MeshComponentTarget target) {
        return (target == MeshComponentTarget::Body) ? parent_comp : 0;
    }
    // Fast check whether a skeletal mesh component owns a live Main or PostProcess AnimInstance
    // (allows component=face animations to transparently fall back to Body when Face uses LeaderPose).
    virtual bool HasLiveAnimInstance(UeComponentHandle /*comp*/) const { return true; }

    // Appearance operations (GameThread only)
    virtual void SetMaterialSectionVisible(UeComponentHandle comp, int lod_index, int section_index, bool visible) = 0;
    // Live UE 5.4 drift probe: queries USkinnedMeshComponent::IsMaterialSectionShown(section_index, lod_index).
    // Returns false when backend does not support live querying (e.g. offline mock).
    virtual bool QueryMaterialSectionVisible(
        UeComponentHandle /*comp*/, int /*lod_index*/, int /*section_index*/, bool& /*out_visible*/) {
        return false;
    }
    // Live UE 5.4 on-screen visibility query (USceneComponent::IsVisible + AActor::IsHidden + WasRecentlyRendered).
    // Returns false when backend does not support on-screen visibility queries.
    virtual bool IsComponentOnScreen(
        UeComponentHandle /*comp*/, EntitySource /*source*/, bool& /*out_on_screen*/) {
        return false;
    }
    // Rich visibility status distinguishing IsVisible/!IsHidden from WasRecentlyRendered (for Formation/UI preview fallback).
    virtual ComponentVisibilityStatus QueryComponentVisibility(UeComponentHandle comp, EntitySource source) {
        ComponentVisibilityStatus st;
        bool on_screen = false;
        if (IsComponentOnScreen(comp, source, on_screen)) {
            st.supported = true;
            st.visible_unhidden = on_screen;
            st.recently_rendered = on_screen;
        }
        return st;
    }
    // Ultra-fast (~3ns, zero-ProcessEvent) check for hidden/pooled actors (USceneComponent::bVisible==false,
    // USceneComponent::bHiddenInGame==true, or Owner->AActor::bHidden==true).
    // Returns true ONLY when the backend definitively reads a hidden bit; offline mocks default to false.
    virtual bool IsComponentHiddenFast(UeComponentHandle /*comp*/) const { return false; }
    virtual void EnsureMorphTargetCompatible(UeComponentHandle /*comp*/) {}
    virtual void SetMorphTargetWeight(UeComponentHandle comp, const std::string& morph_name, float weight) = 0;
    virtual void SetMaterialScalarParam(UeComponentHandle comp, int slot_index, const std::string& param_name, float value) = 0;
    virtual void SetMaterialVectorParam(
        UeComponentHandle /*comp*/, int /*slot_index*/, const std::string& /*param_name*/,
        float /*r*/, float /*g*/, float /*b*/, float /*a*/) {}
    virtual void SetMaterialAsset(
        UeComponentHandle /*comp*/, int /*slot_index*/, const std::string& /*material_ue_path*/) {}
    virtual void SetMaterialTextureParam(
        UeComponentHandle /*comp*/, int /*slot_index*/,
        const std::string& /*param_name*/, const std::string& /*texture_ue_path*/) {}

    // Live Material Slot Introspection & Per-Slot Opacity / Translucent Clone / Restore API
    virtual bool InspectComponentMaterials(
        UeComponentHandle /*comp*/,
        std::vector<UeMaterialSlotInfo>& /*out_slots*/) {
        return false;
    }
    // Lightweight slot header query (slot_index, slot_name, material_name, material_path, parent_path)
    // without expensive per-slot MI parameter-chain reflection or section visibility queries.
    virtual bool InspectComponentMaterialHeaders(
        UeComponentHandle comp,
        std::vector<UeMaterialSlotInfo>& out_slots) {
        return InspectComponentMaterials(comp, out_slots);
    }
    virtual bool SetMaterialSlotOpacity(
        UeComponentHandle /*comp*/,
        int /*slot_index*/,
        float /*opacity*/,
        bool /*use_translucent_swap*/,
        const std::string& /*translucent_parent_path*/,
        const std::string& /*opacity_scalar_name*/) {
        return false;
    }
    virtual bool RestoreMaterialSlot(UeComponentHandle /*comp*/, int /*slot_index*/) {
        return false;
    }

    // Dissolve transition material cloner (reuses fast MI clone + texture/scalar/vector copy from original slot MI)
    virtual bool BeginMaterialSlotDissolve(
        UeComponentHandle /*comp*/,
        int /*slot_index*/,
        const std::string& /*dissolve_parent_path*/,
        const std::string& /*progress_param*/,
        float /*initial_value*/,
        bool /*has_edge_color*/,
        const std::string& /*edge_color_param*/,
        const std::array<float, 4>& /*edge_color*/,
        bool /*reverse_direction*/) {
        return false;
    }

    // Global UE MaterialParameterCollection (MPC) GPU Uniform Buffer API (O(1) via UKismetMaterialLibrary)
    virtual bool SetMpcScalarParam(
        const std::string& /*mpc_ue_path*/,
        const std::string& /*param_name*/,
        float /*value*/) {
        return false;
    }
    virtual bool SetMpcVectorParam(
        const std::string& /*mpc_ue_path*/,
        const std::string& /*param_name*/,
        float /*r*/, float /*g*/, float /*b*/, float /*a*/) {
        return false;
    }

    // Native engine-level anti-fade (disables close-camera dither, NPC/crowd camera fade, and proximity fade).
    // Returns true if native engine controls were applied/restored.
    virtual bool ApplyNativeCameraAntiFade(bool /*disable_fade*/) {
        return false;
    }
    // Invalidate cached anti-fade MPC/CVar state before a forced re-assert (e.g. cutscene exit / map load).
    virtual void InvalidateAntiFadeMpcCache() {}
    // True when ApplyNativeCameraAntiFade(true) just discovered/patched a new game system so MPC scalars
    // overwritten during map load must be re-pushed immediately (while keeping steady-state re-assert at 0 MPCs).
    virtual bool ConsumeAntiFadeMpcNeedsReapply() { return false; }

    // Native engine-level visible UID widget suppression (lossless ESlateVisibility backup/restore).
    // Returns true if any target UID widget was suppressed or restored.
    virtual bool ApplyNativeHideUid(bool /*hide_uid*/, bool /*force_rescan*/ = false) {
        return false;
    }

    // Native UE AnimInstance / PostProcessAnimInstance FProperty data bus ([AnimVar*])
    struct AnimScalarWrite {
        const std::string* name = nullptr;
        double value = 0.0;
    };
    struct AnimVectorWrite {
        const std::string* name = nullptr;
        std::array<float, 3> value{0.0f, 0.0f, 0.0f};
    };
    virtual void SetAnimInstanceScalarProperty(
        UeComponentHandle /*comp*/, const std::string& /*prop_name*/, double /*value*/) {}
    virtual void SetAnimInstanceVectorProperty(
        UeComponentHandle /*comp*/, const std::string& /*prop_name*/, float /*x*/, float /*y*/, float /*z*/) {}
    virtual void SetAnimInstancePropsBatch(
        UeComponentHandle comp,
        const std::vector<AnimScalarWrite>& scalars,
        const std::vector<AnimVectorWrite>& vectors) {
        for (const auto& s : scalars) {
            if (s.name) SetAnimInstanceScalarProperty(comp, *s.name, s.value);
        }
        for (const auto& v : vectors) {
            if (v.name) SetAnimInstanceVectorProperty(comp, *v.name, v.value[0], v.value[1], v.value[2]);
        }
    }

    // Independent SkeletalMesh attachment lifecycle (GameThread only)
    virtual UeComponentHandle SpawnAndAttachMesh(
        UeComponentHandle parent_comp,
        const std::string& mesh_ue_path,
        const std::string& mount_bone,
        bool copy_pose,
        const std::array<float, 9>& offset,
        const std::string& loop_anim_path,
        const std::string& ppabp_path) = 0;
    virtual UeComponentHandle SpawnAndAttachStaticMesh(
        UeComponentHandle /*parent_comp*/,
        const std::string& /*static_mesh_ue_path*/,
        const std::string& /*mount_bone*/,
        const std::array<float, 9>& /*offset*/) {
        return 0;
    }
    virtual void SetAttachmentVisible(UeComponentHandle child_comp, bool visible) = 0;
    virtual void SetAttachmentPlayRate(UeComponentHandle /*child_comp*/, float /*rate*/) {}
    virtual void DestroyAttachment(UeComponentHandle child_comp) = 0;

    // Independent Niagara VFX attachment lifecycle & User Parameter data bus (GameThread only)
    virtual UeComponentHandle SpawnAndAttachNiagara(
        UeComponentHandle /*parent_comp*/,
        const std::string& /*niagara_ue_path*/,
        const std::string& /*mount_bone*/,
        const std::array<float, 9>& /*offset*/) {
        return 0;
    }
    virtual UeComponentHandle SpawnAndAttachNiagaraEx(
        UeComponentHandle parent_comp,
        const std::string& /*mod_id*/,
        const AttachmentDecl& decl) {
        return SpawnAndAttachNiagara(parent_comp, decl.niagara_path, decl.mount_bone, decl.offset);
    }
    virtual void SetNiagaraVisible(UeComponentHandle /*niagara_comp*/, bool /*visible*/) {}
    virtual void SetNiagaraScalarParam(
        UeComponentHandle /*niagara_comp*/, const std::string& /*param_name*/, float /*value*/) {}
    virtual void SetNiagaraVectorParam(
        UeComponentHandle /*niagara_comp*/, const std::string& /*param_name*/, float /*x*/, float /*y*/, float /*z*/) {}
    virtual void SetNiagaraColorParam(
        UeComponentHandle /*niagara_comp*/, const std::string& /*param_name*/,
        float /*r*/, float /*g*/, float /*b*/, float /*a*/) {}
    virtual void SetNiagaraMaterialParam(
        UeComponentHandle /*niagara_comp*/, const std::string& /*param_name*/, const std::string& /*material_ue_path*/) {}
    virtual void SetNiagaraMidScalarParam(
        UeComponentHandle /*niagara_comp*/, const std::string& /*param_name*/, float /*value*/) {}
    virtual void SetNiagaraMidColorParam(
        UeComponentHandle /*niagara_comp*/, const std::string& /*param_name*/,
        float /*r*/, float /*g*/, float /*b*/, float /*a*/) {}
    virtual void ClearNiagaraTemplateCache(bool /*allow_ue_calls*/ = true) {}
    virtual void DestroyNiagara(UeComponentHandle /*niagara_comp*/) {}
    // Pure Blueprint ProcessEvent ground trace (K2_GetComponentToWorld + LineTraceSingle + BreakHitResult).
    virtual bool TraceNiagaraGround(
        UeComponentHandle /*parent_comp*/,
        UeComponentHandle /*niagara_comp*/,
        const std::array<float, 3>& /*local_offset*/,
        float /*max_dist*/,
        NiagaraGroundTraceResult& /*out_result*/) {
        return false;
    }

    // Action / animation playback (GameThread only; 100% UE native UAnimMontage / PlaySlotAnimationAsDynamicMontage)
    virtual void PlayAnimationAsset(UeComponentHandle comp, const std::string& ue_asset_path, AnimPlayMode mode, bool loop, float rate) = 0;
    virtual void StopAnimationAsset(UeComponentHandle comp, const std::string& ue_asset_path) = 0;
    virtual void PlayCharacterAnimationAsset(
        UeComponentHandle comp,
        const std::string& ue_asset_path,
        AnimPlayMode mode,
        const std::string& /*slot_name*/,
        bool loop,
        float rate,
        float /*blend_in*/,
        float /*blend_out*/,
        PhysicsPhase /*phase*/ = PhysicsPhase::Auto,
        const std::string& /*section_name*/ = {}) {
        PlayAnimationAsset(comp, ue_asset_path, mode, loop, rate);
    }
    virtual void StopCharacterAnimationAsset(
        UeComponentHandle comp,
        const std::string& ue_asset_path,
        float /*blend_out*/) {
        StopAnimationAsset(comp, ue_asset_path);
    }

    // Secondary PostProcessAnimInstance lifecycle (Native SetOverridePostProcessAnimBP + SetDisablePostProcessBlueprint).
    // Author UE PPABP assets are evaluated natively by UE's own AnimGraph — SPF only mounts, toggles, and resets them!
    virtual UeAnimInstanceHandle CreateSecondaryAnimInstance(UeComponentHandle comp, const std::string& ppabp_class_path) = 0;
    virtual void DestroySecondaryAnimInstance(UeComponentHandle comp, UeAnimInstanceHandle inst) = 0;
    // UE 5.4 Composable PPABP extension slots (UAnimInstance::LinkAnimGraphByTag on PostProcessAnimInstance):
    // Allows Body/Physics PPABP + independent Action/PrePhysicsAddon/PostPhysicsAddon mods to compose cleanly!
    virtual UeAnimInstanceHandle LinkPostProcessAnimGraphByTag(
        UeComponentHandle /*comp*/,
        const std::string& /*tag_name*/,
        const std::string& /*anim_bp_class_path*/) { return 0; }
    virtual void UnlinkPostProcessAnimGraphByTag(
        UeComponentHandle /*comp*/,
        const std::string& /*tag_name*/) {}
    virtual void ResetSecondaryDynamics(UeAnimInstanceHandle inst) = 0;
    virtual void ResetAuthorDynamics(UeComponentHandle, UeAnimInstanceHandle handle) {
        ResetSecondaryDynamics(handle);
    }
    virtual void SetDisablePostProcessBlueprint(UeComponentHandle /*comp*/, bool /*disable*/) {}
    virtual void RestoreDisablePostProcessBlueprint(UeComponentHandle /*comp*/) {}
    virtual bool EnsurePostProcessAnimInitializedIfNotDisabled(UeComponentHandle /*comp*/) { return false; }
    virtual bool ReinitPostProcessAnimInstance(UeComponentHandle /*comp*/) { return false; }
    virtual void* GetPostProcessAnimInstancePtr(UeComponentHandle /*comp*/) const { return nullptr; }
    virtual bool IsAuthorPpabpActiveOnComponent(
        UeComponentHandle /*comp*/, UeAnimInstanceHandle /*expected_cls*/) const { return true; }

    // RefSkeleton bone hierarchy paths (e.g. "root/pelvis/spine_03/breast_l") for [PhysicsProfile*] matching
    virtual std::vector<std::string> GetComponentBonePaths(UeComponentHandle /*comp*/) const { return {}; }

    // Project a component bone (+ bone-local offset in cm) to screen coordinates for [Interact*] 3D hit-testing.
    virtual bool ProjectBoneToScreen(
        UeComponentHandle /*comp*/,
        const std::string& /*bone_name*/,
        const Vec3f& /*local_offset*/,
        BoneScreenProjection& /*out_proj*/) {
        return false;
    }
    // Space-aware variant returning 2x3 screen Jacobian columns for drag_space ("actor" / "component" / "bone" / "world" / "screen").
    virtual bool ProjectBoneToScreenInSpace(
        UeComponentHandle comp,
        const std::string& bone_name,
        const Vec3f& local_offset,
        std::string_view /*drag_space*/,
        BoneScreenProjection& out_proj) {
        return ProjectBoneToScreen(comp, bone_name, local_offset, out_proj);
    }
    // Tiered bone projection allowing hover hit-test / capsule bone_b to skip unused Jacobian probes.
    virtual bool ProjectBoneToScreenEx(
        UeComponentHandle comp,
        const std::string& bone_name,
        const Vec3f& local_offset,
        std::string_view drag_space,
        BoneProjectionMode /*mode*/,
        BoneScreenProjection& out_proj) {
        return ProjectBoneToScreenInSpace(comp, bone_name, local_offset, drag_space, out_proj);
    }
    // Optional 3D camera ray deprojection via APlayerController::DeprojectScreenPositionToWorld.
    // Enables exact front-surface ray-capsule/sphere hit points (local_x/y/z, bone_x/y/z, cylindrical hit_u/hit_angle).
    virtual bool DeprojectScreenToWorldRay(
        float /*screen_x*/,
        float /*screen_y*/,
        Vec3f& /*out_origin*/,
        Vec3f& /*out_dir*/) {
        return false;
    }

    // UE-Native Physics Node Live Parameter Override (KawaiiPhysics / AnimDynamics):
    // Reflects ALL matching SP_PABP or author [PhysicsLayer] PPABP nodes across LOD layers,
    // overrides PhysicsSettings/Alpha/Gravity in-place, and restores exact original values on F11 / reload!
    virtual UeNativePhysicsNodeHandle FindExistingNativePhysicsNode(
        UeComponentHandle /*comp*/,
        const std::string& /*bone_name*/) {
        return 0;
    }
    virtual std::vector<UeNativePhysicsNodeHandle> FindExistingNativePhysicsNodes(
        UeComponentHandle comp,
        const std::string& bone_name,
        const std::string& /*parent_bone_name*/ = {},
        bool /*unlock_excluded_on_cdo*/ = false,
        bool* out_unlocked_cdo = nullptr) {
        if (out_unlocked_cdo) *out_unlocked_cdo = false;
        const auto single = FindExistingNativePhysicsNode(comp, bone_name);
        if (single != 0) return {single};
        return {};
    }
    virtual std::vector<UeNativePhysicsNodeHandle> FindExistingNativePhysicsNodesByTag(
        UeComponentHandle /*comp*/,
        const std::vector<std::string>& /*tag_patterns*/) {
        return {};
    }
    virtual bool HasLivePostProcessAnimInstance(UeComponentHandle /*comp*/) const { return true; }
    // O(1) per-UClass cached check: returns true if the component's live PostProcessAnimInstance class
    // contains at least one KawaiiPhysics / AnimDynamics node (avoids expensive GetComponentBonePaths on non-physics meshes!).
    virtual bool HasAnyNativePhysicsNodes(UeComponentHandle /*comp*/) const { return true; }
    virtual void RestoreUnlockedExcludedPhysicsBones() {}
    virtual void OverrideNativePhysicsSettings(
        UeComponentHandle /*comp*/,
        UeNativePhysicsNodeHandle /*existing_node*/,
        const UeNativePhysicsSettings& /*settings*/) {}
    virtual void RestoreNativePhysicsNode(
        UeComponentHandle /*comp*/,
        UeNativePhysicsNodeHandle /*existing_node*/) {}
    virtual void ResetNativePhysicsNode(UeNativePhysicsNodeHandle /*node*/) {}
};

} // namespace spf
