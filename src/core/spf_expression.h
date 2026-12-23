#pragma once

#include "core/spf_pointer_interact.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace spf {

constexpr uint32_t kMaxVmInstructions = 65536;

enum class ExprOpCode : uint8_t {
    PushConst = 0,
    LoadVar,        // arg = var_index
    LoadLocal,      // arg = local_index
    LoadContext,    // arg = ContextFieldId
    LoadMouse,      // arg = MouseFieldId
    LoadInteract,   // arg = interact_index, arg2 = InteractFieldId
    LoadAnim,       // arg = anim_index, arg2 = AnimFieldId
    Neg,
    Not,
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    JumpIfFalsePeek, // short-circuit &&
    JumpIfTruePeek,  // short-circuit ||
    JumpIfFalsePop,  // ternary ?: condition branch (pops cond)
    Jump,            // unconditional jump (ternary ?: skip false branch)
    ToBool,
    CallBuiltin,    // arg = BuiltinFnId, arg2 = argc
    StrEqContext,   // exact case-insensitive string equality against const string table index
    StrNeContext,
    StrWildcardContext, // wildcard (~=) match (* and ?) against const string table index
};

enum class ContextFieldId : uint16_t {
    GameInCombat = 0,
    GameInCutscene,
    GameInUi,
    GameDt,
    EventVisible,
    EventSourceStr,     // string field ("keyboard" | "panel" | "external" | "animation")
    TargetSourceStr,    // string field ("world" | "npc" | "cutscene" | "ui")
    TargetIsPlayer,     // bool field (1.0 if component outer == PlayerController::K2_GetPawn())
    TargetRoleStr,      // string field ("player" | "boss" | "npc" | "cutscene" | "ui" | "world")
    TargetActorNameStr, // string field (owning AActor object name)
    TargetMeshStr,      // string field (mesh short name; matches full path when pattern contains '/')
};

enum class AnimFieldId : uint16_t {
    Playing = 0,
    Progress,
    Time,
};

struct AnimPlaybackState {
    bool playing = false;
    double time_sec = 0.0;
    double duration = 1.0;

    double ReadField(AnimFieldId f) const {
        switch (f) {
            case AnimFieldId::Playing:
                return playing ? 1.0 : 0.0;
            case AnimFieldId::Time:
                return playing ? time_sec : 0.0;
            case AnimFieldId::Progress: {
                if (!playing) return 0.0;
                const double dur = (duration > 1e-4) ? duration : 1.0;
                const double u = time_sec / dur;
                return (u < 0.0) ? 0.0 : ((u > 1.0) ? 1.0 : u);
            }
        }
        return 0.0;
    }
};

enum class BuiltinFnId : uint16_t {
    Min = 0,
    Max,
    Clamp,
    Lerp,
    Abs,
    Sqrt,
    Smoothstep,
    Floor,
    Ceil,
    Round,
    Sin,
    Cos,
    Pow,
    Exp,
    Log,
    Atan2,
    Sign,
    Step,
};

struct ExprInstruction {
    ExprOpCode op = ExprOpCode::PushConst;
    uint16_t arg = 0;
    uint16_t arg2 = 0;
    double number = 0.0;
};

struct CompiledExpression {
    std::vector<ExprInstruction> code;
    std::vector<std::string> string_table;
    std::vector<uint16_t> referenced_vars;
    bool valid = false;

    bool IsEmpty() const { return code.empty(); }
};

struct ExprEvalContext {
    const double* vars = nullptr;
    size_t var_count = 0;
    const double* locals = nullptr;
    size_t local_count = 0;
    const MouseInputSnapshot* mouse = nullptr;
    const InteractRuntimeState* interacts = nullptr;
    size_t interact_count = 0;
    const AnimPlaybackState* anims = nullptr;
    size_t anim_count = 0;

    bool game_in_combat = false;
    bool game_in_cutscene = false;
    bool game_in_ui = false;
    double game_dt = 0.0;
    bool event_visible = false;
    std::string_view event_source = "external";
    std::string_view target_source = "world";
    bool target_is_player = false;
    std::string_view target_role = "world";
    std::string_view target_actor_name = {};
    std::string_view target_mesh = {};
    std::string_view target_mesh_path = {};
};

using VarLookupFn = std::function<int(std::string_view var_name)>;
using LocalLookupFn = std::function<int(std::string_view local_name)>;
using InteractLookupFn = std::function<int(std::string_view interact_name)>;
using AnimLookupFn = std::function<int(std::string_view anim_name)>;

bool CompileExpression(
    std::string_view expr_text,
    const VarLookupFn& var_lookup,
    const LocalLookupFn& local_lookup,
    CompiledExpression& out_expr,
    std::string& out_error,
    const InteractLookupFn& interact_lookup = nullptr,
    const AnimLookupFn& anim_lookup = nullptr);

bool EvalExpression(
    const CompiledExpression& expr,
    const ExprEvalContext& ctx,
    double& out_value,
    std::string& out_error,
    uint32_t* io_steps = nullptr);

} // namespace spf
