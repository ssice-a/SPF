#pragma once

#include "core/spf_expression.h"
#include "core/spf_i18n.h"
#include "core/spf_ini_parser.h"
#include "core/spf_types.h"

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace spf {

inline constexpr const char* kSpfProtocolVersion = "1.0.0";

struct ParameterDecl {
    std::string section_id;
    std::string variable; // e.g. "$outfit"
    ParamType type = ParamType::Float;
    double default_value = 0.0;
    bool has_min = false;
    bool has_max = false;
    double min_value = 0.0;
    double max_value = 1.0;
    bool has_ui_min = false;
    bool has_ui_max = false;
    double ui_min = 0.0;
    double ui_max = 1.0;
    UiWidgetType ui_type = UiWidgetType::Auto;
    bool is_public = false;
    bool persist = false;
    ReloadPolicy reload = ReloadPolicy::Preserve;
    bool is_derived = false;
    CompiledExpression derived_expr;
    std::string label;
    LocalizedAlts label_i18n;
    std::string description;
    LocalizedAlts description_i18n;
    std::string icon; // builtin key, relative PNG path, or /Game/... UE texture path
};

struct ScalarOverrideItem {
    int slot_index = 0;
    std::string param_name;
    double value = 0.0;
};

struct VectorOverrideItem {
    int slot_index = 0;
    std::string param_name;
    std::array<float, 4> rgba = {1.0f, 1.0f, 1.0f, 1.0f};
};

struct MaterialAssetOverrideItem {
    int slot_index = 0;
    std::string material_ue_path;
};

struct TextureOverrideItem {
    int slot_index = 0;
    std::string param_name;
    std::string texture_ue_path;
};

struct MaterialOpacityOverrideItem {
    int slot_index = 0; // -1 = all slots matching material_match_patterns
    float opacity = 1.0f;
    bool translucent_mode = true;
    std::string translucent_parent_path;
    std::string opacity_param_name = "Opacity Translucent Value";
    std::vector<std::string> material_match_patterns;
};

struct MaterialOverrideDecl {
    std::string section_id;
    std::string id;
    int slot_index = 0; // -1 = all slots (slots=all)
    bool all_slots = false;
    RuleScope scope = RuleScope::Mod;
    std::vector<std::string> mesh_match_patterns;     // Optional mesh=*Alf*, *Hero* filter (empty = all meshes)
    std::vector<std::string> material_match_patterns; // Optional material_match=*Body01*, !*Skin* filter
    std::vector<std::string> parent_match_patterns;   // Optional parent.match=*M_SP_Role*, !*Hair* filter (matches parent MI/Master only)
    CompiledExpression when_expr;
    std::string material_ue_path; // Optional material=/Game/.../MI_xxx
    bool has_opacity = false;
    CompiledExpression opacity_expr;
    bool has_translucent_mode_expr = false;
    bool default_translucent_mode = true;
    CompiledExpression translucent_mode_expr;
    std::string translucent_parent_path; // INI-specified built-in translucent parent MI path
    std::string opacity_param_name = "Opacity Translucent Value";
    struct ScalarExprItem {
        std::string param_name;
        CompiledExpression value_expr;
    };
    struct VectorExprItem {
        std::string param_name;
        std::array<CompiledExpression, 4> rgba_exprs;
    };
    struct TextureExprItem {
        std::string param_name;
        std::string texture_ue_path;
    };
    std::vector<ScalarExprItem> scalars;
    std::vector<VectorExprItem> vectors;
    std::vector<TextureExprItem> textures;
};

struct MorphLinkItem {
    std::string channel;
    double value = 0.0;
};

struct ToggleBoolLinkItem {
    std::string target_id;
    bool enabled = true;
};

struct ToggleStateDecl {
    std::string label;
    LocalizedAlts label_i18n;
    std::vector<int> hide_sections;
    std::vector<MaterialAssetOverrideItem> mat_assets;
    std::vector<TextureOverrideItem> mat_textures;
    std::vector<ScalarOverrideItem> mat_scalars;
    std::vector<MaterialOpacityOverrideItem> mat_opacities;
    std::vector<MorphLinkItem> morph_links;
    std::vector<ToggleBoolLinkItem> physics_links;
    std::vector<ToggleBoolLinkItem> attach_links;
};

// ModHub-native ToggleGroup view (desugared during compilation into Parameter + Key + Bindings).
struct ToggleGroupDecl {
    std::string section_id;
    std::string group_id;
    std::string label;
    LocalizedAlts label_i18n;
    std::string icon; // builtin icon key, relative PNG, or UE /Game/... texture path
    ToggleUiStyle ui_style = ToggleUiStyle::Auto;
    KeyBindingSpec hotkey;
    int param_index = -1;
    int default_state = 0;
    std::vector<int> managed_sections;
    std::vector<ToggleStateDecl> states;
};

// Declarative multi-condition material section visibility ([Section*], mirrors EFF [Part*] visible=<expr>):
// Supports arbitrary boolean expressions across multiple variables, e.g. visible=($switch_anim == 0) && ($stockings == 0).
struct SectionVisibilityDecl {
    std::string section_id;
    std::vector<int> sections;
    CompiledExpression visible_expr;
};

struct MorphBindingDecl {
    std::string section_id;
    std::string channel;
    std::string label;
    LocalizedAlts label_i18n;
    std::string icon;
    MeshComponentTarget target_component = MeshComponentTarget::Body;
    int param_index = -1;
    CompiledExpression value_expr; // If direct binding expression
};

// Author AnimInstance / PostProcessAnimInstance FProperty live binding ([AnimVar*]):
// Pushes any SPF $var / [Spring*] / interact.* formula directly into native UE AnimBP variables
// (driving ModifyBone, LookAt, LayeredBlendPerBone, KawaiiPhysics Alpha, etc. without touching game logic).
struct AnimVarBindingDecl {
    std::string section_id;
    std::string property_name;
    MeshComponentTarget target_component = MeshComponentTarget::Body;
    bool is_vector = false; // false: scalar/bool (value=), true: FVector/FRotator (vector=x,y,z)
    CompiledExpression when_expr; // When false, writes 0 / (0,0,0) so cutscene/disabled poses stay untouched
    CompiledExpression value_expr;
    std::array<CompiledExpression, 3> vec_exprs;
};

enum class PhysicsBackendKind : uint8_t {
    KawaiiPhysics = 0, // Silver Palace native /Script/KawaiiPhysics.AnimNode_KawaiiPhysics
    AnimDynamics = 1,  // UE 5.4 built-in /Script/AnimGraphRuntime.AnimNode_AnimDynamics
    RigidBody = 2,     // UE 5.4 Chaos RBAN
};

struct PhysicsLayerDecl {
    std::string section_id;
    std::string id;
    std::string ppabp_path; // Normalized UE class path /Game/.../ABP_Phys.ABP_Phys_C
    PhysicsPhase phase = PhysicsPhase::Auto;
    int priority = 0;       // Higher priority wins primary PPABP slot or matching link_tag addon slot
    std::string link_tag;   // Empty = primary OverridePostProcessAnimBP; non-empty = UE 5.4 LinkAnimGraphByTag addon slot (e.g. SpfActionLayer / SpfPrePhysicsAddon / SpfPostPhysicsAddon)
    CompiledExpression when_expr;
    bool allow_when_disabled = false; // Respect game PPABP disable rules by default; opt-in only with narrow when=
    bool reset_on_teleport = true;
};

// UE-native global/local physics node parameters ([PhysicsProfile*], mirrors EFF [ClothProfile*]):
// SPF NEVER runs a custom cloth solver; it dynamically configures/instantiates UE's native
// FAnimNode_KawaiiPhysics or FAnimNode_AnimDynamics (or overrides existing SP_PABP node settings).
struct PhysicsProfileDecl {
    std::string section_id;
    std::string id; // Section name minus "PhysicsProfile" prefix
    PhysicsBackendKind backend = PhysicsBackendKind::KawaiiPhysics;
    CompiledExpression damping_expr;
    CompiledExpression stiffness_expr;
    CompiledExpression world_damping_expr;
    CompiledExpression world_damping_rot_expr;
    CompiledExpression preview_world_damping_expr;
    CompiledExpression limit_angle_expr;
    CompiledExpression radius_expr;
    CompiledExpression alpha_expr;
    CompiledExpression gravity_z_expr;
    CompiledExpression dummy_bone_length_expr;
    CompiledExpression wind_scale_expr;
    CompiledExpression enable_wind_expr;
    CompiledExpression teleport_distance_expr;
    CompiledExpression unlock_excluded_expr;
    CompiledExpression allow_when_disabled_expr;
    bool has_alpha_expr = false;
    bool has_gravity_z_expr = false;
    bool has_dummy_bone_length_expr = false;
    bool has_wind_scale_expr = false;
    bool has_enable_wind_expr = false;
    bool has_teleport_distance_expr = false;
    bool has_allow_when_disabled_expr = false;
    bool override_alpha = false; // Respect game PhysicsBlend curves via AlphaScaleBiasClamp.Scale; author Float chains accept alpha= directly
    bool chain = false;
    int chain_depth = 0;
    bool reset_on_teleport = true;
};

struct InteractDecl {
    std::string section_id;
    std::string id; // Section name minus "Interact" prefix (e.g. "BreastL")
    RuleScope scope = RuleScope::Mod;
    std::string bone;
    std::string bone_b; // Optional capsule second bone
    Vec3f offset{};
    float radius = 6.0f;
    std::string button = "left";
    bool require_cursor = true;
    std::string capture = "drag";
    std::string drag_space = "actor";
    float max_distance = 8.0f;
    double spring_stiffness = 220.0;
    double spring_damping = 8.0;
    double stroke_decay = 1.0;
    int priority = 10;
    CompiledExpression enabled_expr;
};

// 1D scalar 2nd-order signal filter ([Spring*], mirrors EFF mimino signal smoothing).
struct SpringDecl {
    bool uses_interaction = false;
    std::string section_id;
    int param_index = -1;
    CompiledExpression input_expr;
    double stiffness = 120.0;
    double damping = 14.0;
    double initial = 0.0;
    bool has_min = false;
    bool has_max = false;
    double min_value = 0.0;
    double max_value = 1.0;
};

struct NiagaraTemplateOverrideDecl {
    struct ScalarExprItem {
        std::string param_name;
        CompiledExpression value_expr;
    };
    struct ColorExprItem {
        std::string param_name;
        std::array<CompiledExpression, 4> rgba_exprs;
    };

    bool clone = false;
    bool clear_effect_type = false; // Auto-defaults to true whenever clone==true unless explicitly set false
    int emitter_index = 0;          // 0 = first emitter, -1 = all emitters
    bool has_sub_image = false;
    std::array<float, 2> sub_image = {1.0f, 1.0f};
    std::string mat_parent_path;
    std::vector<std::pair<std::string, std::string>> mat_textures; // (param_name, normalized UE texture path)
    std::vector<ScalarExprItem> mat_scalars;                       // niagara.mat.scalar.<Param>=<expr>
    std::vector<ColorExprItem> mat_colors;                         // niagara.mat.color.<Param>=r,g,b[,a]
    std::string mesh_path;                                         // Optional 3D UStaticMesh upgrade
    std::vector<float> mesh_scales;                                // Optional per-slot scales for Meshes[]
    bool mesh_cast_shadows = false;
    std::vector<std::pair<std::string, float>> curve_scales;       // niagara.curve_scale.<Name>=<float> (scales ShaderLUT in-place)

    bool HasMaterialOverride() const {
        return !mat_parent_path.empty() || !mat_textures.empty() || !mat_scalars.empty() || !mat_colors.empty();
    }
    bool HasAnyOverride() const {
        return clone || clear_effect_type || has_sub_image || HasMaterialOverride() ||
               !mesh_path.empty() || !mesh_scales.empty() || mesh_cast_shadows || !curve_scales.empty();
    }
};

struct NiagaraGroundTraceDecl {
    bool enabled = false;
    bool has_offset_expr = false;
    std::array<CompiledExpression, 3> offset_exprs; // Local offset (cm) in Niagara component space (rotates with character)
    float max_dist = 500.0f;                        // Downward trace distance in cm (clamped [10, 5000])
    float interval = 0.05f;                         // Sampling interval in seconds (clamped [0.01, 2.0])
};

struct AttachmentDecl {
    std::string section_id;
    std::string id;
    std::string label;
    LocalizedAlts label_i18n;
    std::string icon;
    RuleScope scope = RuleScope::Mod;
    std::vector<std::string> mesh_match_patterns; // Optional mesh.match=*Hero*, *Rosy* for scope=global attachments
    std::string mesh_path;        // Independent UE USkeletalMesh (/Game/...)
    std::string static_mesh_path; // Lightweight UE UStaticMesh (/Game/...)
    std::string niagara_path;     // Native UE UNiagaraSystem (/Game/.../NS_xxx)
    NiagaraTemplateOverrideDecl niagara_override;
    NiagaraGroundTraceDecl niagara_ground_trace;
    std::string mount_bone;
    bool copy_pose = false;
    std::array<float, 9> offset = {0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f}; // loc, rot(deg), scale
    std::string loop_anim_path; // Native UE UAnimSequence (/Game/...)
    std::string ppabp_path;
    CompiledExpression visible_expr;
    CompiledExpression speed_expr; // Optional live speed/play_rate expression for loop_anim (e.g. $anim_speed_2)
    struct NiagaraScalarExprItem {
        std::string param_name;
        CompiledExpression value_expr;
    };
    struct NiagaraVec3ExprItem {
        std::string param_name;
        std::array<CompiledExpression, 3> xyz_exprs;
    };
    struct NiagaraColorExprItem {
        std::string param_name;
        std::array<CompiledExpression, 4> rgba_exprs;
    };
    std::vector<NiagaraScalarExprItem> niagara_scalars; // niagara.<Param>=<expr>
    std::vector<NiagaraVec3ExprItem> niagara_vectors;   // niagara.vec.<Param>=<x>,<y>,<z>
    std::vector<NiagaraColorExprItem> niagara_colors;   // niagara.color.<Param>=<r>,<g>,<b>[,<a>]
    KeyBindingSpec hotkey;
};

enum class CurveWaveKind : uint8_t {
    Keys = 0,     // Piecewise linear keyframes (t in [0..1] -> value)
    Sine = 1,     // Smooth sine oscillation [min_val..max_val]
    Triangle = 2, // Linear triangle wave [min_val..max_val]
    Pulse = 3,    // Square pulse wave with duty cycle [min_val..max_val]
    Sawtooth = 4, // Linear ramp wave [min_val..max_val]
};

struct AnimKeyframe {
    double t = 0.0; // Normalized [0..1] across duration
    double value = 0.0;
};

struct AnimCurveTrackDecl {
    int param_index = -1; // Target $var (morph slider, material scalar, etc.)
    CurveWaveKind wave = CurveWaveKind::Keys;
    double min_val = 0.0;
    double max_val = 1.0;
    double phase = 0.0;
    double duty = 0.5;
    std::vector<AnimKeyframe> keys;
};

struct AnimationDecl {
    std::string section_id;
    std::string id; // Section name minus "Animation" prefix
    std::string label;
    LocalizedAlts label_i18n;
    std::string ue_asset_path; // 100% UE native UAnimSequence / UAnimMontage (/Game/...)
    std::string slot_name = "DefaultSlot"; // UE AnimGraph slot name for PlaySlotAnimationAsDynamicMontage
    std::string section_name;              // Optional starting Montage section (UAnimInstance::Montage_JumpToSection)
    MeshComponentTarget target_component = MeshComponentTarget::Body;
    AnimPlayMode mode = AnimPlayMode::Full;
    std::vector<std::string> root_bones;
    PhysicsPhase phase = PhysicsPhase::Pre;
    bool loop = false;
    bool auto_play = false;
    bool stop_on_release = false;   // When true + hotkey bound: Hold trigger (press starts, release stops)
    bool allow_in_cutscene = false; // Default false: never interrupt story Sequencer animations!
    double duration = 1.0; // Cycle duration in seconds (for curve animations)
    double play_rate = 1.0;
    double blend_in = 0.2;
    double blend_out = 0.2;
    CompiledExpression speed_expr; // Optional speed=<expr> or speed_variable=$var
    CompiledExpression when_expr;  // Optional gate expression (e.g. when=$switch_anim == 1)
    std::vector<std::string> sync_anims; // Companion [Animation*] IDs started/stopped alongside this animation
    std::vector<AnimCurveTrackDecl> tracks;
    KeyBindingSpec hotkey;

    bool HasCurveTracks() const { return !tracks.empty(); }
};

// Domain dirty bitmask for compile-time Dependency DAG & incremental evaluation
constexpr uint32_t kDomSections    = 1u << 0;
constexpr uint32_t kDomMorphs      = 1u << 1;
constexpr uint32_t kDomMaterials   = 1u << 2;
constexpr uint32_t kDomPhysics     = 1u << 3;
constexpr uint32_t kDomAttachments = 1u << 4;
constexpr uint32_t kDomMpc         = 1u << 5;
constexpr uint32_t kDomAnimations  = 1u << 6;
constexpr uint32_t kDomAll         = 0x7Fu;

// Global UE MaterialParameterCollection driver ([MPC*]):
// Updates global GPU Uniform Buffers in O(1) via UKismetMaterialLibrary (zero MIDs, zero actor scans).
struct MpcOverrideDecl {
    std::string section_id;
    std::string id;
    std::string mpc_asset_path; // e.g. /Game/MasterMaterial/MaterialConfig/Parameter/MPC_Character
    int priority = 0;           // Higher priority wins per-(mpc_asset_path, param_name) arbitration
    bool continuous = false;    // If true, re-applied every tick while when= is active (beats camera manager writes)
    CompiledExpression when_expr;
    struct ScalarExprItem {
        std::string param_name;
        CompiledExpression value_expr;
    };
    struct VectorExprItem {
        std::string param_name;
        std::array<CompiledExpression, 4> rgba_exprs;
    };
    std::vector<ScalarExprItem> scalars;
    std::vector<VectorExprItem> vectors;
};

struct TransitionDecl {
    std::string section_id;
    std::string id; // Section name minus "Transition" prefix
    CompiledExpression seconds_expr;
    bool show_at_begin = true;
    bool hide_at_end = true;
    std::string progress_param;
    std::string dissolve_parent_path; // Optional built-in/custom dissolve parent MI cloned on swap
    bool has_edge_color = false;
    std::string edge_color_param;
    std::array<float, 4> edge_color = {1.2f, 2.42f, 5.0f, 1.0f};
    bool reverse_direction = false;
    double from_value = 0.0;
    double to_value = 1.0;
};

enum class StampMergeMode : uint8_t {
    Max = 0,     // Keep/blend position, take max(z/radius) and max(w/extra)
    Add = 1,     // Accumulate z/radius and w/extra
    Replace = 2, // Replace existing nearby slot with new (x, y, z, w)
};

// Generic persistent surface stamp / tear-spot / hit-mark ring buffer ([StampBuffer*]):
//   - Mod authors can drive multi-hole tearable stockings, battle damage, or liquid/touch spots
//     without hand-writing 30+ manual variables; automatically replays across cutscenes/map swaps!
struct StampBufferDecl {
    std::string section_id;
    std::string id; // Section name minus "StampBuffer" prefix
    int capacity = 8; // Clamped [1..16]
    float merge_radius = 0.0f; // >0 merges stamps within Euclidean distance in (x, y)
    StampMergeMode merge_mode = StampMergeMode::Max;
    std::vector<int> slots; // Material slots (default {0})
    std::string param_prefix = "StampSpot"; // Writes <param_prefix>0 .. <param_prefix>{N-1} (RGBA = x,y,z,w)
    std::string count_param;                // Optional scalar param receiving active count
    bool persist = false;
    CompiledExpression when_expr;
};

enum class ActionOpCode : uint8_t {
    AssignVar = 0,     // var_index = expr_index
    AssignLocal,       // local_index = expr_index
    JumpIfFalse,       // if !expr_index -> jump target_pc
    Jump,              // unconditional jump target_pc
    CallAction,        // call action_index
    PlayAnim,          // anim_index
    PauseAnim,         // anim_index
    StopAnim,          // anim_index
    RunTransition,     // transition_index
    SimulatePhysics,   // physics_profile_index
    SetToggleState,    // toggle_group_index, expr_index
    Stamp,             // target_idx=stamp_buffer_index, expr_idx=first_expr, jump_pc=arg_count (3 or 4)
    ClearStamps,       // target_idx=stamp_buffer_index (0xFFFF = all buffers)
    ResetSpring,       // target_idx=spring_index (0xFFFF = all springs)
};

struct ActionInstruction {
    ActionOpCode op = ActionOpCode::AssignVar;
    uint16_t target_idx = 0;
    uint16_t expr_idx = 0;
    int32_t jump_pc = -1;
};

struct ActionDecl {
    std::string section_id;
    std::string id; // Section name minus "Action" prefix (or full section_id)
    std::string label;
    LocalizedAlts label_i18n;
    bool is_public = false;
    std::vector<std::string> local_names;
    std::vector<CompiledExpression> exprs;
    std::vector<ActionInstruction> code;
};

struct KeyBindingDecl {
    std::string section_id;
    KeyBindingSpec binding;
    KeyTriggerType trigger = KeyTriggerType::Cycle;
    int param_index = -1;
    std::vector<double> cycle_values;
    double target_value = 1.0;
    double hold_speed = 1.0;
    int action_index = -1;
    int anim_index = -1;
    int toggle_group_index = -1;
    int ui_widget_index = -1;
};

enum class RuleEventKind : uint8_t {
    Continuous = 0,
    KeyPress,
    KeyRelease,
    ParameterChanged,
    SectionVisibilityChanged,
    InteractPress,
    InteractDrag,
    InteractRelease,
};

struct RuleDecl {
    std::string section_id;
    RuleScope scope = RuleScope::Mod;
    int priority = 0;
    RuleEventKind event_kind = RuleEventKind::Continuous;
    KeyBindingSpec event_key;
    int event_param_index = -1;
    int event_interact_index = -1;
    std::string target_selector; // e.g. "section[2]", "game.character.bones"
    std::vector<std::string> bone_match_patterns; // e.g. "**/spine_03/*breast*"
    std::vector<std::string> kawaii_tag_patterns; // e.g. "Spf.Skirt*" (matches FAnimNode_KawaiiPhysics::KawaiiPhysicsTag)
    PhysicsPhase phase = PhysicsPhase::Auto;
    int simulate_profile_index = -1;
    CompiledExpression where_expr;
    CompiledExpression when_expr;
    ActionDecl inline_action;
};

enum class UiWidgetBindOp : uint8_t {
    BindVar = 0,       // Two-way slider/checkbox/text binding to a $var
    SetVar = 1,        // Button click assigns constant value to $var
    CycleGroup = 2,    // Button click cycles a ToggleGroup
    SetGroupState = 3, // Button click selects explicit ToggleGroup state
    RunAction = 4,     // Button click executes compiled [Action*]
    PlayAnim = 5,      // Button click plays [Animation*]
    StopAnim = 6,      // Button click stops [Animation*]
    ResetMod = 7,      // Button click resets mod to author defaults
};

struct UiWidgetControlBinding {
    std::string child_widget_name; // FName inside author's UUserWidget::WidgetTree (e.g. "Btn_Coat")
    UiWidgetBindOp op = UiWidgetBindOp::BindVar;
    int target_index = -1; // param_index / group_index / action_index / anim_index
    int sub_index = 0;     // target state_index for SetGroupState
    double const_value = 0.0;
};

// Author-defined custom UE UMG asset mount ([UIWidget*]):
//   - SPF.asi acts strictly as scheduler/host/data-bus; authors own 100% of UMG visuals!
struct UiWidgetMountDecl {
    std::string section_id;
    std::string id;                // Section name minus "UIWidget" prefix
    std::string widget_class_path; // Normalized UE class path /Game/.../WBP_xxx.WBP_xxx_C
    UiMountMode mode = UiMountMode::TabContent;
    UiInputMode input_mode = UiInputMode::None;
    int priority = 0;
    int z_order = 99990;
    KeyBindingSpec hotkey;
    CompiledExpression visible_expr;
    std::string mount_bone; // Optional for WorldSpace UWidgetComponent
    std::array<float, 9> offset = {0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 1.f, 1.f, 1.f};
    std::vector<UiWidgetControlBinding> bindings; // Zero-Blueprint auto-wiring (bind.<WidgetName>=...)
};

struct UiNodeDecl {
    std::string section_id;
    UiWidgetType type = UiWidgetType::Auto;
    std::string parent_id;
    int order = 0;
    std::string label;
    LocalizedAlts label_i18n;
    std::string icon;
    int param_index = -1;
    int action_index = -1;
    int toggle_group_index = -1;
    CompiledExpression visible_expr;
    CompiledExpression enabled_expr;
};

enum class InstanceScope : uint8_t {
    Shared = 0,      // Single state shared by all instances of this mesh (default)
    PerRole = 1,     // Separate overrides by role (player / boss / npc / cutscene / ui / world)
    PerInstance = 2, // Separate overrides per live UE component identity (index:serial)
};

struct ModProgram {
    int format_version = 1;
    std::string mod_id;
    std::string display_name;
    LocalizedAlts display_name_i18n;
    std::string author;
    std::string version;
    std::string sync_channel;
    std::string mod_icon;
    std::string mod_dir;     // Directory holding mod.ini
    std::string source_path; // Path to mod.ini
    ModKind kind = ModKind::CharacterMod;
    InstanceScope instance_scope = InstanceScope::Shared;
    int priority = 0; // Deterministic stacking order (ascending load order; higher priority overrides lower)
    std::string min_spf_version;
    std::vector<std::string> requires_mods;
    std::vector<std::string> conflicts_mods;

    std::vector<std::string> target_mesh_paths; // Normalized /Game/... paths
    std::vector<std::string> target_mesh_names; // Optional short asset names

    std::vector<ParameterDecl> parameters;
    std::vector<int> derived_eval_order; // Topological order of derived params
    std::vector<ToggleGroupDecl> toggle_groups;
    std::vector<SectionVisibilityDecl> section_rules;
    std::vector<MorphBindingDecl> morph_bindings;
    std::vector<AnimVarBindingDecl> anim_vars;
    std::vector<MaterialOverrideDecl> material_overrides;
    std::vector<MpcOverrideDecl> mpc_overrides;
    std::vector<PhysicsLayerDecl> physics_layers;
    std::vector<PhysicsProfileDecl> physics_profiles;
    std::vector<InteractDecl> interacts;
    std::vector<SpringDecl> springs;
    std::vector<StampBufferDecl> stamp_buffers;
    std::vector<AttachmentDecl> attachments;
    std::vector<AnimationDecl> animations;
    std::vector<TransitionDecl> transitions;
    std::vector<ActionDecl> actions;
    std::vector<KeyBindingDecl> key_bindings;
    std::vector<RuleDecl> rules;
    std::vector<UiWidgetMountDecl> ui_widgets;
    std::vector<UiNodeDecl> ui_nodes;

    std::unordered_map<std::string, int> var_to_index;
    std::unordered_map<std::string, int> action_to_index;
    std::unordered_map<std::string, int> anim_to_index;
    std::unordered_map<std::string, int> transition_to_index;
    std::unordered_map<std::string, int> group_to_index;
    std::unordered_map<std::string, int> physics_profile_to_index;
    std::unordered_map<std::string, int> interact_to_index;
    std::unordered_map<std::string, int> spring_to_index;
    std::unordered_map<std::string, int> stamp_buffer_to_index;
    std::unordered_map<std::string, int> ui_widget_to_index;

    bool interact_enabled_default = true;
    bool uses_pointer_or_interact = false;
    bool has_global_physics_rules = false;
    bool has_global_attachments = false;

    // Compile-time Reverse Dependency DAG (size == parameters.size()):
    //   - var_to_derived_deps[v]: topologically ordered transitive derived params affected when $v changes
    //   - var_to_dirty_domains[v]: exact kDom* bitmask of domains affected directly or transitively by $v
    //   - var_to_param_rules[v]: indices into rules[] with event_kind==ParameterChanged && event_param_index==v
    //   - interact_dirty_domains: kDom* bitmask affected by any interact.* / spring output
    std::vector<std::vector<int>> var_to_derived_deps;
    std::vector<uint32_t> var_to_dirty_domains;
    std::vector<std::vector<size_t>> var_to_param_rules;
    std::vector<uint32_t> anim_to_dirty_domains;
    std::vector<uint8_t> anim_uses_time_consumer;
    bool has_anim_state_consumers = false;
    bool has_anim_time_consumers = false;
    uint32_t interact_dirty_domains = 0u;

    std::vector<IniDiagnostic> diagnostics;
    std::vector<IniDiagnostic> warnings;
    bool valid = false;

    int FindVar(std::string_view var_name) const;
    bool MatchesExactMeshPath(std::string_view normalized_ue_path) const;
    bool MatchesMeshShortName(std::string_view short_name) const;
    bool MatchesMeshPath(std::string_view normalized_ue_path, std::string_view short_name = {}) const;
};

struct GameProfileConfig;

// Compile mod.ini document into immutable validated ModProgram.
// Pass external game_profile (loaded from _SPF\game_profile.ini) to resolve update-resilient
// dissolve presets & default shader parameters without relying on C++ fallbacks.
bool CompileModProgramFromIni(
    const IniDocument& doc,
    std::string_view mod_dir,
    ModProgram& out_program,
    const GameProfileConfig* game_profile = nullptr);

} // namespace spf
