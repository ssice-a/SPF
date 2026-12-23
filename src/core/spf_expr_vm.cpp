#include "core/spf_core_internal.h"
#include "core/spf_expression.h"
#include "core/spf_types.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <vector>

namespace spf {
using namespace core_internal;
// ============================================================================
// 3. Expression Compiler & Bytecode VM (EFF-Inspired)
// ============================================================================

namespace {

enum class TokKind : uint8_t {
    End = 0,
    Number,
    Ident,
    Var,    // $name
    String, // "..."
    LParen,
    RParen,
    Comma,
    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    Bang,
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    AndAnd,
    OrOr,
    TildeEq,
    Question,
    Colon,
};

struct Token {
    TokKind kind = TokKind::End;
    std::string text;
    double number = 0.0;
};

bool TokenizeExpr(std::string_view src, std::vector<Token>& out, std::string& err) {
    out.clear();
    size_t i = 0;
    while (i < src.size()) {
        const char c = src[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c)) ||
            (c == '.' && i + 1 < src.size() && std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
            const size_t start = i;
            bool saw_dot = false;
            while (i < src.size() &&
                   (std::isdigit(static_cast<unsigned char>(src[i])) || (!saw_dot && src[i] == '.'))) {
                if (src[i] == '.') saw_dot = true;
                ++i;
            }
            // Optional scientific notation exponent (e.g. 1e-4, 2.5E+3, 1e5)
            if (i < src.size() && (src[i] == 'e' || src[i] == 'E')) {
                size_t epos = i + 1;
                if (epos < src.size() && (src[epos] == '+' || src[epos] == '-')) ++epos;
                if (epos < src.size() && std::isdigit(static_cast<unsigned char>(src[epos]))) {
                    i = epos;
                    while (i < src.size() && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                }
            }
            Token t;
            t.kind = TokKind::Number;
            t.text = std::string(src.substr(start, i - start));
            if (!TryParseDouble(t.text, t.number)) {
                err = "Invalid number literal: " + t.text;
                return false;
            }
            out.push_back(std::move(t));
            continue;
        }
        if (c == '$') {
            const size_t start = i++;
            while (i < src.size() &&
                   (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_')) {
                ++i;
            }
            if (i == start + 1) {
                err = "Expected variable name after '$'";
                return false;
            }
            out.push_back({TokKind::Var, std::string(src.substr(start, i - start)), 0.0});
            continue;
        }
        if (c == '"') {
            ++i;
            std::string str;
            bool closed = false;
            while (i < src.size()) {
                if (src[i] == '\\' && i + 1 < src.size()) {
                    str.push_back(src[i + 1]);
                    i += 2;
                } else if (src[i] == '"') {
                    ++i;
                    closed = true;
                    break;
                } else {
                    str.push_back(src[i++]);
                }
            }
            if (!closed) {
                err = "Unterminated string literal";
                return false;
            }
            out.push_back({TokKind::String, std::move(str), 0.0});
            continue;
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            const size_t start = i;
            while (i < src.size() &&
                   (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_' || src[i] == '.')) {
                ++i;
            }
            out.push_back({TokKind::Ident, std::string(src.substr(start, i - start)), 0.0});
            continue;
        }
        if (i + 1 < src.size()) {
            const std::string_view two = src.substr(i, 2);
            if (two == "==") { out.push_back({TokKind::Eq, "==", 0.0}); i += 2; continue; }
            if (two == "!=") { out.push_back({TokKind::Ne, "!=", 0.0}); i += 2; continue; }
            if (two == "<=") { out.push_back({TokKind::Le, "<=", 0.0}); i += 2; continue; }
            if (two == ">=") { out.push_back({TokKind::Ge, ">=", 0.0}); i += 2; continue; }
            if (two == "&&") { out.push_back({TokKind::AndAnd, "&&", 0.0}); i += 2; continue; }
            if (two == "||") { out.push_back({TokKind::OrOr, "||", 0.0}); i += 2; continue; }
            if (two == "~=") { out.push_back({TokKind::TildeEq, "~=", 0.0}); i += 2; continue; }
        }
        switch (c) {
            case '(': out.push_back({TokKind::LParen, "(", 0.0}); ++i; break;
            case ')': out.push_back({TokKind::RParen, ")", 0.0}); ++i; break;
            case ',': out.push_back({TokKind::Comma, ",", 0.0}); ++i; break;
            case '+': out.push_back({TokKind::Plus, "+", 0.0}); ++i; break;
            case '-': out.push_back({TokKind::Minus, "-", 0.0}); ++i; break;
            case '*': out.push_back({TokKind::Star, "*", 0.0}); ++i; break;
            case '/': out.push_back({TokKind::Slash, "/", 0.0}); ++i; break;
            case '%': out.push_back({TokKind::Percent, "%", 0.0}); ++i; break;
            case '!': out.push_back({TokKind::Bang, "!", 0.0}); ++i; break;
            case '<': out.push_back({TokKind::Lt, "<", 0.0}); ++i; break;
            case '>': out.push_back({TokKind::Gt, ">", 0.0}); ++i; break;
            case '?': out.push_back({TokKind::Question, "?", 0.0}); ++i; break;
            case ':': out.push_back({TokKind::Colon, ":", 0.0}); ++i; break;
            default:
                err = std::string("Unexpected character in expression: '") + c + "'";
                return false;
        }
    }
    out.push_back({TokKind::End, "", 0.0});
    return true;
}

bool TryParseMouseField(std::string_view low, MouseFieldId& out) {
    if (low == "mouse.u") { out = MouseFieldId::U; return true; }
    if (low == "mouse.v") { out = MouseFieldId::V; return true; }
    if (low == "mouse.x") { out = MouseFieldId::X; return true; }
    if (low == "mouse.y") { out = MouseFieldId::Y; return true; }
    if (low == "mouse.dx") { out = MouseFieldId::Dx; return true; }
    if (low == "mouse.dy") { out = MouseFieldId::Dy; return true; }
    if (low == "mouse.wheel") { out = MouseFieldId::Wheel; return true; }
    if (low == "mouse.lmb") { out = MouseFieldId::Lmb; return true; }
    if (low == "mouse.rmb") { out = MouseFieldId::Rmb; return true; }
    if (low == "mouse.mmb") { out = MouseFieldId::Mmb; return true; }
    if (low == "mouse.cursor_visible") { out = MouseFieldId::CursorVisible; return true; }
    if (low == "mouse.over_viewport") { out = MouseFieldId::OverViewport; return true; }
    return false;
}

bool TryParseInteractField(std::string_view low_field, InteractFieldId& out) {
    if (low_field == "hovered") { out = InteractFieldId::Hovered; return true; }
    if (low_field == "dragging") { out = InteractFieldId::Dragging; return true; }
    if (low_field == "x") { out = InteractFieldId::X; return true; }
    if (low_field == "y") { out = InteractFieldId::Y; return true; }
    if (low_field == "z") { out = InteractFieldId::Z; return true; }
    if (low_field == "raw_x") { out = InteractFieldId::RawX; return true; }
    if (low_field == "raw_y") { out = InteractFieldId::RawY; return true; }
    if (low_field == "raw_z") { out = InteractFieldId::RawZ; return true; }
    if (low_field == "vel_x") { out = InteractFieldId::VelX; return true; }
    if (low_field == "vel_y") { out = InteractFieldId::VelY; return true; }
    if (low_field == "vel_z") { out = InteractFieldId::VelZ; return true; }
    if (low_field == "distance") { out = InteractFieldId::Distance; return true; }
    if (low_field == "ratio") { out = InteractFieldId::Ratio; return true; }
    if (low_field == "speed") { out = InteractFieldId::Speed; return true; }
    if (low_field == "stroke") { out = InteractFieldId::Stroke; return true; }
    if (low_field == "hit_t") { out = InteractFieldId::HitT; return true; }
    if (low_field == "world_x") { out = InteractFieldId::WorldX; return true; }
    if (low_field == "world_y") { out = InteractFieldId::WorldY; return true; }
    if (low_field == "world_z") { out = InteractFieldId::WorldZ; return true; }
    if (low_field == "delta_x") { out = InteractFieldId::DeltaX; return true; }
    if (low_field == "delta_y") { out = InteractFieldId::DeltaY; return true; }
    if (low_field == "delta_z") { out = InteractFieldId::DeltaZ; return true; }
    if (low_field == "along") { out = InteractFieldId::Along; return true; }
    if (low_field == "perp") { out = InteractFieldId::Perp; return true; }
    if (low_field == "delta_along") { out = InteractFieldId::DeltaAlong; return true; }
    if (low_field == "delta_perp") { out = InteractFieldId::DeltaPerp; return true; }
    if (low_field == "hit_angle") { out = InteractFieldId::HitAngle; return true; }
    if (low_field == "hit_u") { out = InteractFieldId::HitU; return true; }
    if (low_field == "local_x") { out = InteractFieldId::LocalX; return true; }
    if (low_field == "local_y") { out = InteractFieldId::LocalY; return true; }
    if (low_field == "local_z") { out = InteractFieldId::LocalZ; return true; }
    if (low_field == "bone_x") { out = InteractFieldId::BoneX; return true; }
    if (low_field == "bone_y") { out = InteractFieldId::BoneY; return true; }
    if (low_field == "bone_z") { out = InteractFieldId::BoneZ; return true; }
    return false;
}

bool TryParseAnimField(std::string_view low_field, AnimFieldId& out) {
    if (low_field == "playing" || low_field == "active") { out = AnimFieldId::Playing; return true; }
    if (low_field == "progress" || low_field == "u") { out = AnimFieldId::Progress; return true; }
    if (low_field == "time" || low_field == "time_sec") { out = AnimFieldId::Time; return true; }
    return false;
}

class ExprParser {
public:
    ExprParser(
        const std::vector<Token>& toks,
        const VarLookupFn& var_lookup,
        const LocalLookupFn& local_lookup,
        const InteractLookupFn& interact_lookup,
        const AnimLookupFn& anim_lookup,
        CompiledExpression& out,
        std::string& err)
        : toks_(toks),
          var_lookup_(var_lookup),
          local_lookup_(local_lookup),
          interact_lookup_(interact_lookup),
          anim_lookup_(anim_lookup),
          out_(out),
          err_(err) {}

    bool Parse() {
        if (!ParseTernary()) return false;
        if (Peek().kind != TokKind::End) {
            err_ = "Unexpected trailing token: " + Peek().text;
            return false;
        }
        if (out_.code.size() >= 65000u) {
            err_ = "Compiled expression exceeds bytecode limit";
            return false;
        }
        out_.valid = true;
        return true;
    }

private:
    static constexpr int kMaxParseDepth = 64;
    struct DepthGuard {
        int& d;
        explicit DepthGuard(int& v) : d(v) { ++d; }
        ~DepthGuard() { --d; }
    };
    bool CheckDepth() {
        if (depth_ > kMaxParseDepth) {
            err_ = "Expression nesting depth limit exceeded (64)";
            return false;
        }
        return true;
    }
    bool PatchJumpTarget(size_t jmp_idx) {
        if (out_.code.size() > 65000u) {
            err_ = "Compiled expression exceeds bytecode limit";
            return false;
        }
        out_.code[jmp_idx].arg = static_cast<uint16_t>(out_.code.size());
        return true;
    }

    const Token& Peek(size_t offset = 0) const {
        const size_t idx = std::min(pos_ + offset, toks_.size() - 1);
        return toks_[idx];
    }
    const Token& Next() {
        const Token& t = Peek();
        if (pos_ + 1 < toks_.size()) ++pos_;
        return t;
    }

    bool ParseTernary() {
        DepthGuard dg(depth_);
        if (!CheckDepth()) return false;
        if (!ParseOr()) return false;
        if (Peek().kind == TokKind::Question) {
            Next();
            const size_t jmp_false = out_.code.size();
            out_.code.push_back({ExprOpCode::JumpIfFalsePop, 0, 0, 0.0});
            if (!ParseTernary()) return false;
            if (Peek().kind != TokKind::Colon) {
                err_ = "Expected ':' in ternary expression";
                return false;
            }
            Next();
            const size_t jmp_end = out_.code.size();
            out_.code.push_back({ExprOpCode::Jump, 0, 0, 0.0});
            if (!PatchJumpTarget(jmp_false)) return false;
            if (!ParseTernary()) return false;
            if (!PatchJumpTarget(jmp_end)) return false;
        }
        return true;
    }

    bool ParseOr() {
        if (!ParseAnd()) return false;
        while (Peek().kind == TokKind::OrOr) {
            Next();
            const size_t jmp_idx = out_.code.size();
            out_.code.push_back({ExprOpCode::JumpIfTruePeek, 0, 0, 0.0});
            if (!ParseAnd()) return false;
            out_.code.push_back({ExprOpCode::ToBool, 0, 0, 0.0});
            if (!PatchJumpTarget(jmp_idx)) return false;
        }
        return true;
    }

    bool ParseAnd() {
        if (!ParseEquality()) return false;
        while (Peek().kind == TokKind::AndAnd) {
            Next();
            const size_t jmp_idx = out_.code.size();
            out_.code.push_back({ExprOpCode::JumpIfFalsePeek, 0, 0, 0.0});
            if (!ParseEquality()) return false;
            out_.code.push_back({ExprOpCode::ToBool, 0, 0, 0.0});
            if (!PatchJumpTarget(jmp_idx)) return false;
        }
        return true;
    }

    bool ParseEquality() {
        // Special fast path for string context comparisons: event.source == "keyboard" / target.actor_name ~= "*Boss*"
        if (Peek().kind == TokKind::Ident &&
            (Peek(1).kind == TokKind::Eq || Peek(1).kind == TokKind::Ne || Peek(1).kind == TokKind::TildeEq) &&
            Peek(2).kind == TokKind::String) {
            const std::string field = ToLowerAscii(Peek().text);
            ContextFieldId cf = ContextFieldId::EventSourceStr;
            if (field == "event.source") cf = ContextFieldId::EventSourceStr;
            else if (field == "target.source") cf = ContextFieldId::TargetSourceStr;
            else if (field == "target.role") cf = ContextFieldId::TargetRoleStr;
            else if (field == "target.actor_name") cf = ContextFieldId::TargetActorNameStr;
            else if (field == "target.mesh") cf = ContextFieldId::TargetMeshStr;
            else {
                err_ = "Unknown string context field: " + Peek().text;
                return false;
            }
            Next();
            const TokKind op = Next().kind;
            const std::string rhs = Next().text;
            const uint16_t str_idx = static_cast<uint16_t>(out_.string_table.size());
            out_.string_table.push_back(rhs);
            ExprOpCode code = ExprOpCode::StrEqContext;
            if (op == TokKind::Ne) code = ExprOpCode::StrNeContext;
            else if (op == TokKind::TildeEq) code = ExprOpCode::StrWildcardContext;
            out_.code.push_back({code, static_cast<uint16_t>(cf), str_idx, 0.0});
            return true;
        }

        if (!ParseRelational()) return false;
        while (Peek().kind == TokKind::Eq || Peek().kind == TokKind::Ne) {
            const TokKind op = Next().kind;
            if (!ParseRelational()) return false;
            out_.code.push_back({op == TokKind::Eq ? ExprOpCode::Eq : ExprOpCode::Ne, 0, 0, 0.0});
        }
        return true;
    }

    bool ParseRelational() {
        if (!ParseAdditive()) return false;
        while (Peek().kind == TokKind::Lt || Peek().kind == TokKind::Le ||
               Peek().kind == TokKind::Gt || Peek().kind == TokKind::Ge) {
            const TokKind op = Next().kind;
            if (!ParseAdditive()) return false;
            ExprOpCode ec = ExprOpCode::Lt;
            if (op == TokKind::Le) ec = ExprOpCode::Le;
            else if (op == TokKind::Gt) ec = ExprOpCode::Gt;
            else if (op == TokKind::Ge) ec = ExprOpCode::Ge;
            out_.code.push_back({ec, 0, 0, 0.0});
        }
        return true;
    }

    bool ParseAdditive() {
        if (!ParseMultiplicative()) return false;
        while (Peek().kind == TokKind::Plus || Peek().kind == TokKind::Minus) {
            const TokKind op = Next().kind;
            if (!ParseMultiplicative()) return false;
            out_.code.push_back({op == TokKind::Plus ? ExprOpCode::Add : ExprOpCode::Sub, 0, 0, 0.0});
        }
        return true;
    }

    bool ParseMultiplicative() {
        if (!ParseUnary()) return false;
        while (Peek().kind == TokKind::Star || Peek().kind == TokKind::Slash || Peek().kind == TokKind::Percent) {
            const TokKind op = Next().kind;
            if (!ParseUnary()) return false;
            ExprOpCode ec = ExprOpCode::Mul;
            if (op == TokKind::Slash) ec = ExprOpCode::Div;
            else if (op == TokKind::Percent) ec = ExprOpCode::Mod;
            out_.code.push_back({ec, 0, 0, 0.0});
        }
        return true;
    }

    bool ParseUnary() {
        DepthGuard dg(depth_);
        if (!CheckDepth()) return false;
        if (Peek().kind == TokKind::Minus) {
            Next();
            if (!ParseUnary()) return false;
            out_.code.push_back({ExprOpCode::Neg, 0, 0, 0.0});
            return true;
        }
        if (Peek().kind == TokKind::Bang) {
            Next();
            if (!ParseUnary()) return false;
            out_.code.push_back({ExprOpCode::Not, 0, 0, 0.0});
            return true;
        }
        if (Peek().kind == TokKind::Plus) {
            Next();
            return ParseUnary();
        }
        return ParsePrimary();
    }

    bool ParsePrimary() {
        DepthGuard dg(depth_);
        if (!CheckDepth()) return false;
        const Token& t = Peek();
        if (t.kind == TokKind::Number) {
            Next();
            out_.code.push_back({ExprOpCode::PushConst, 0, 0, t.number});
            return true;
        }
        if (t.kind == TokKind::LParen) {
            Next();
            if (!ParseTernary()) return false;
            if (Peek().kind != TokKind::RParen) {
                err_ = "Expected closing ')'";
                return false;
            }
            Next();
            return true;
        }
        if (t.kind == TokKind::Var) {
            Next();
            if (EqualsIgnoreCase(t.text, "$dt")) {
                out_.code.push_back({ExprOpCode::LoadContext, static_cast<uint16_t>(ContextFieldId::GameDt), 0, 0.0});
                return true;
            }
            const int idx = var_lookup_ ? var_lookup_(t.text) : -1;
            if (idx < 0) {
                err_ = "Undeclared variable: " + t.text;
                return false;
            }
            const uint16_t uidx = static_cast<uint16_t>(idx);
            if (std::find(out_.referenced_vars.begin(), out_.referenced_vars.end(), uidx) ==
                out_.referenced_vars.end()) {
                out_.referenced_vars.push_back(uidx);
            }
            out_.code.push_back({ExprOpCode::LoadVar, uidx, 0, 0.0});
            return true;
        }
        if (t.kind == TokKind::Ident) {
            Next();
            const std::string low = ToLowerAscii(t.text);
            if (low == "true") {
                out_.code.push_back({ExprOpCode::PushConst, 0, 0, 1.0});
                return true;
            }
            if (low == "false") {
                out_.code.push_back({ExprOpCode::PushConst, 0, 0, 0.0});
                return true;
            }
            if (Peek().kind == TokKind::LParen) {
                return ParseBuiltinCall(low);
            }
            if (low == "game.in_combat") {
                out_.code.push_back({ExprOpCode::LoadContext, static_cast<uint16_t>(ContextFieldId::GameInCombat), 0, 0.0});
                return true;
            }
            if (low == "game.in_cutscene") {
                out_.code.push_back({ExprOpCode::LoadContext, static_cast<uint16_t>(ContextFieldId::GameInCutscene), 0, 0.0});
                return true;
            }
            if (low == "game.in_ui") {
                out_.code.push_back({ExprOpCode::LoadContext, static_cast<uint16_t>(ContextFieldId::GameInUi), 0, 0.0});
                return true;
            }
            if (low == "game.dt") {
                out_.code.push_back({ExprOpCode::LoadContext, static_cast<uint16_t>(ContextFieldId::GameDt), 0, 0.0});
                return true;
            }
            if (low == "event.visible") {
                out_.code.push_back({ExprOpCode::LoadContext, static_cast<uint16_t>(ContextFieldId::EventVisible), 0, 0.0});
                return true;
            }
            if (low == "target.is_player") {
                out_.code.push_back({ExprOpCode::LoadContext, static_cast<uint16_t>(ContextFieldId::TargetIsPlayer), 0, 0.0});
                return true;
            }
            if (StartsWithIgnoreCase(low, "mouse.")) {
                MouseFieldId mf = MouseFieldId::U;
                if (!TryParseMouseField(low, mf)) {
                    err_ = "Unknown mouse field: " + t.text;
                    return false;
                }
                out_.code.push_back({ExprOpCode::LoadMouse, static_cast<uint16_t>(mf), 0, 0.0});
                return true;
            }
            if (StartsWithIgnoreCase(low, "interact.")) {
                const size_t dot2 = low.find('.', 9);
                if (dot2 == std::string::npos || dot2 == 9 || dot2 + 1 >= low.size()) {
                    err_ = "Expected interact.<Name>.<field>, got: " + t.text;
                    return false;
                }
                const std::string_view handle_name = std::string_view(t.text).substr(9, dot2 - 9);
                const std::string_view field_name = std::string_view(low).substr(dot2 + 1);
                const int iidx = interact_lookup_ ? interact_lookup_(handle_name) : -1;
                if (iidx < 0) {
                    err_ = "Undeclared interact handle: " + std::string(handle_name);
                    return false;
                }
                InteractFieldId ifield = InteractFieldId::Hovered;
                if (!TryParseInteractField(field_name, ifield)) {
                    err_ = "Unknown interact field: " + std::string(field_name);
                    return false;
                }
                out_.code.push_back({
                    ExprOpCode::LoadInteract,
                    static_cast<uint16_t>(iidx),
                    static_cast<uint16_t>(ifield),
                    0.0});
                return true;
            }
            if (StartsWithIgnoreCase(low, "anim.")) {
                const size_t dot2 = low.find('.', 5);
                if (dot2 == std::string::npos || dot2 == 5 || dot2 + 1 >= low.size()) {
                    err_ = "Expected anim.<Name>.<field>, got: " + t.text;
                    return false;
                }
                const std::string_view anim_name = std::string_view(t.text).substr(5, dot2 - 5);
                const std::string_view field_name = std::string_view(low).substr(dot2 + 1);
                const int aidx = anim_lookup_ ? anim_lookup_(anim_name) : -1;
                if (aidx < 0) {
                    err_ = "Undeclared animation handle: " + std::string(anim_name);
                    return false;
                }
                AnimFieldId afield = AnimFieldId::Playing;
                if (!TryParseAnimField(field_name, afield)) {
                    err_ = "Unknown anim field: " + std::string(field_name) + " (expected playing|progress|time)";
                    return false;
                }
                out_.code.push_back({
                    ExprOpCode::LoadAnim,
                    static_cast<uint16_t>(aidx),
                    static_cast<uint16_t>(afield),
                    0.0});
                return true;
            }
            if (local_lookup_) {
                const int lidx = local_lookup_(t.text);
                if (lidx >= 0) {
                    out_.code.push_back({ExprOpCode::LoadLocal, static_cast<uint16_t>(lidx), 0, 0.0});
                    return true;
                }
            }
            err_ = "Unknown identifier: " + t.text;
            return false;
        }
        err_ = "Expected operand near '" + t.text + "'";
        return false;
    }

    bool ParseBuiltinCall(const std::string& fn) {
        DepthGuard dg(depth_);
        if (!CheckDepth()) return false;
        BuiltinFnId id = BuiltinFnId::Min;
        uint16_t expected_argc = 0;
        if (fn == "min") { id = BuiltinFnId::Min; expected_argc = 2; }
        else if (fn == "max") { id = BuiltinFnId::Max; expected_argc = 2; }
        else if (fn == "clamp") { id = BuiltinFnId::Clamp; expected_argc = 3; }
        else if (fn == "lerp") { id = BuiltinFnId::Lerp; expected_argc = 3; }
        else if (fn == "abs") { id = BuiltinFnId::Abs; expected_argc = 1; }
        else if (fn == "sqrt") { id = BuiltinFnId::Sqrt; expected_argc = 1; }
        else if (fn == "smoothstep") { id = BuiltinFnId::Smoothstep; expected_argc = 3; }
        else if (fn == "floor") { id = BuiltinFnId::Floor; expected_argc = 1; }
        else if (fn == "ceil") { id = BuiltinFnId::Ceil; expected_argc = 1; }
        else if (fn == "round") { id = BuiltinFnId::Round; expected_argc = 1; }
        else if (fn == "sin") { id = BuiltinFnId::Sin; expected_argc = 1; }
        else if (fn == "cos") { id = BuiltinFnId::Cos; expected_argc = 1; }
        else if (fn == "pow") { id = BuiltinFnId::Pow; expected_argc = 2; }
        else if (fn == "exp") { id = BuiltinFnId::Exp; expected_argc = 1; }
        else if (fn == "log") { id = BuiltinFnId::Log; expected_argc = 1; }
        else if (fn == "atan2") { id = BuiltinFnId::Atan2; expected_argc = 2; }
        else if (fn == "sign") { id = BuiltinFnId::Sign; expected_argc = 1; }
        else if (fn == "step") { id = BuiltinFnId::Step; expected_argc = 2; }
        else {
            err_ = "Unknown builtin function: " + fn;
            return false;
        }
        Next(); // '('
        uint16_t argc = 0;
        if (Peek().kind != TokKind::RParen) {
            while (true) {
                if (!ParseTernary()) return false;
                ++argc;
                if (Peek().kind == TokKind::Comma) {
                    Next();
                    continue;
                }
                break;
            }
        }
        if (Peek().kind != TokKind::RParen) {
            err_ = "Expected ')' after arguments to " + fn;
            return false;
        }
        Next();
        if (argc != expected_argc) {
            err_ = "Function " + fn + " expects " + std::to_string(expected_argc) + " args";
            return false;
        }
        out_.code.push_back({ExprOpCode::CallBuiltin, static_cast<uint16_t>(id), argc, 0.0});
        return true;
    }

    const std::vector<Token>& toks_;
    const VarLookupFn& var_lookup_;
    const LocalLookupFn& local_lookup_;
    const InteractLookupFn& interact_lookup_;
    const AnimLookupFn& anim_lookup_;
    CompiledExpression& out_;
    std::string& err_;
    size_t pos_ = 0;
    int depth_ = 0;
};

} // namespace

bool CompileExpression(
    std::string_view expr_text,
    const VarLookupFn& var_lookup,
    const LocalLookupFn& local_lookup,
    CompiledExpression& out_expr,
    std::string& out_error,
    const InteractLookupFn& interact_lookup,
    const AnimLookupFn& anim_lookup) {
    out_expr = CompiledExpression{};
    out_error.clear();
    const std::string trimmed = TrimCopy(expr_text);
    if (trimmed.empty()) {
        out_expr.valid = true;
        return true;
    }
    std::vector<Token> toks;
    if (!TokenizeExpr(trimmed, toks, out_error)) return false;
    ExprParser parser(toks, var_lookup, local_lookup, interact_lookup, anim_lookup, out_expr, out_error);
    return parser.Parse();
}

bool EvalExpression(
    const CompiledExpression& expr,
    const ExprEvalContext& ctx,
    double& out_value,
    std::string& out_error,
    uint32_t* io_steps) {
    out_error.clear();
    if (expr.code.empty()) {
        out_value = 1.0;
        return true;
    }
    if (!expr.valid) {
        out_error = "Invalid compiled expression";
        return false;
    }
    double stack[128];
    size_t sp = 0;
    size_t pc = 0;
    uint32_t local_steps = 0;
    uint32_t& steps = io_steps ? *io_steps : local_steps;

    auto push = [&](double v) -> bool {
        if (sp >= 128) {
            out_error = "Expression stack overflow";
            return false;
        }
        if (!std::isfinite(v)) {
            out_error = "Non-finite arithmetic result";
            return false;
        }
        stack[sp++] = v;
        return true;
    };

    while (pc < expr.code.size()) {
        if (++steps > kMaxVmInstructions) {
            out_error = "VM instruction limit exceeded (65536)";
            return false;
        }
        const ExprInstruction& ins = expr.code[pc++];
        switch (ins.op) {
            case ExprOpCode::PushConst:
                if (!push(ins.number)) return false;
                break;
            case ExprOpCode::LoadVar:
                if (ins.arg >= ctx.var_count || ctx.vars == nullptr) {
                    out_error = "Variable index out of bounds";
                    return false;
                }
                if (!push(ctx.vars[ins.arg])) return false;
                break;
            case ExprOpCode::LoadLocal:
                if (ins.arg >= ctx.local_count || ctx.locals == nullptr) {
                    out_error = "Local variable index out of bounds";
                    return false;
                }
                if (!push(ctx.locals[ins.arg])) return false;
                break;
            case ExprOpCode::LoadContext: {
                double v = 0.0;
                switch (static_cast<ContextFieldId>(ins.arg)) {
                    case ContextFieldId::GameInCombat: v = ctx.game_in_combat ? 1.0 : 0.0; break;
                    case ContextFieldId::GameInCutscene: v = ctx.game_in_cutscene ? 1.0 : 0.0; break;
                    case ContextFieldId::GameInUi: v = ctx.game_in_ui ? 1.0 : 0.0; break;
                    case ContextFieldId::GameDt: v = ctx.game_dt; break;
                    case ContextFieldId::EventVisible: v = ctx.event_visible ? 1.0 : 0.0; break;
                    case ContextFieldId::TargetIsPlayer: v = ctx.target_is_player ? 1.0 : 0.0; break;
                    default: break;
                }
                if (!push(v)) return false;
                break;
            }
            case ExprOpCode::LoadMouse: {
                const double v = ctx.mouse
                    ? ctx.mouse->ReadField(static_cast<MouseFieldId>(ins.arg))
                    : 0.0;
                if (!push(v)) return false;
                break;
            }
            case ExprOpCode::LoadInteract: {
                const double v = (ctx.interacts != nullptr && ins.arg < ctx.interact_count)
                    ? ctx.interacts[ins.arg].ReadField(static_cast<InteractFieldId>(ins.arg2))
                    : 0.0;
                if (!push(v)) return false;
                break;
            }
            case ExprOpCode::LoadAnim: {
                const double v = (ctx.anims != nullptr && ins.arg < ctx.anim_count)
                    ? ctx.anims[ins.arg].ReadField(static_cast<AnimFieldId>(ins.arg2))
                    : 0.0;
                if (!push(v)) return false;
                break;
            }
            case ExprOpCode::StrEqContext:
            case ExprOpCode::StrNeContext:
            case ExprOpCode::StrWildcardContext: {
                const std::string_view rhs =
                    ins.arg2 < expr.string_table.size() ? std::string_view(expr.string_table[ins.arg2]) : std::string_view{};
                std::string_view lhs;
                switch (static_cast<ContextFieldId>(ins.arg)) {
                    case ContextFieldId::TargetSourceStr: lhs = ctx.target_source; break;
                    case ContextFieldId::TargetRoleStr: lhs = ctx.target_role; break;
                    case ContextFieldId::TargetActorNameStr: lhs = ctx.target_actor_name; break;
                    case ContextFieldId::TargetMeshStr:
                        if (rhs.find('/') != std::string_view::npos && !ctx.target_mesh_path.empty()) {
                            lhs = ctx.target_mesh_path;
                        } else {
                            lhs = !ctx.target_mesh.empty() ? ctx.target_mesh : ctx.target_mesh_path;
                        }
                        break;
                    case ContextFieldId::EventSourceStr:
                    default:
                        lhs = ctx.event_source;
                        break;
                }
                bool res = false;
                if (ins.op == ExprOpCode::StrWildcardContext) {
                    res = WildcardMatchIgnoreCase(lhs, rhs);
                } else {
                    const bool eq = EqualsIgnoreCase(lhs, rhs);
                    res = (ins.op == ExprOpCode::StrEqContext) ? eq : !eq;
                }
                if (!push(res ? 1.0 : 0.0)) return false;
                break;
            }
            case ExprOpCode::Neg:
                if (sp < 1) { out_error = "Stack underflow"; return false; }
                stack[sp - 1] = -stack[sp - 1];
                break;
            case ExprOpCode::Not:
                if (sp < 1) { out_error = "Stack underflow"; return false; }
                stack[sp - 1] = (std::fabs(stack[sp - 1]) < 1e-12) ? 1.0 : 0.0;
                break;
            case ExprOpCode::ToBool:
                if (sp < 1) { out_error = "Stack underflow"; return false; }
                stack[sp - 1] = (std::fabs(stack[sp - 1]) >= 1e-12) ? 1.0 : 0.0;
                break;
            case ExprOpCode::JumpIfFalsePeek:
                if (sp < 1) { out_error = "Stack underflow"; return false; }
                if (std::fabs(stack[sp - 1]) < 1e-12) {
                    stack[sp - 1] = 0.0;
                    pc = ins.arg;
                } else {
                    --sp;
                }
                break;
            case ExprOpCode::JumpIfTruePeek:
                if (sp < 1) { out_error = "Stack underflow"; return false; }
                if (std::fabs(stack[sp - 1]) >= 1e-12) {
                    stack[sp - 1] = 1.0;
                    pc = ins.arg;
                } else {
                    --sp;
                }
                break;
            case ExprOpCode::JumpIfFalsePop:
                if (sp < 1) { out_error = "Stack underflow"; return false; }
                if (std::fabs(stack[--sp]) < 1e-12) {
                    pc = ins.arg;
                }
                break;
            case ExprOpCode::Jump:
                pc = ins.arg;
                break;
            case ExprOpCode::Add:
            case ExprOpCode::Sub:
            case ExprOpCode::Mul:
            case ExprOpCode::Div:
            case ExprOpCode::Mod:
            case ExprOpCode::Eq:
            case ExprOpCode::Ne:
            case ExprOpCode::Lt:
            case ExprOpCode::Le:
            case ExprOpCode::Gt:
            case ExprOpCode::Ge: {
                if (sp < 2) { out_error = "Stack underflow"; return false; }
                const double b = stack[--sp];
                const double a = stack[--sp];
                double r = 0.0;
                switch (ins.op) {
                    case ExprOpCode::Add: r = a + b; break;
                    case ExprOpCode::Sub: r = a - b; break;
                    case ExprOpCode::Mul: r = a * b; break;
                    case ExprOpCode::Div:
                        if (std::fabs(b) < 1e-12) { out_error = "Division by zero"; return false; }
                        r = a / b;
                        break;
                    case ExprOpCode::Mod:
                        if (std::fabs(b) < 1e-12) { out_error = "Modulo by zero"; return false; }
                        r = std::fmod(a, b);
                        break;
                    case ExprOpCode::Eq: r = (std::fabs(a - b) <= 1e-6) ? 1.0 : 0.0; break;
                    case ExprOpCode::Ne: r = (std::fabs(a - b) > 1e-6) ? 1.0 : 0.0; break;
                    case ExprOpCode::Lt: r = (a < b) ? 1.0 : 0.0; break;
                    case ExprOpCode::Le: r = (a <= b) ? 1.0 : 0.0; break;
                    case ExprOpCode::Gt: r = (a > b) ? 1.0 : 0.0; break;
                    case ExprOpCode::Ge: r = (a >= b) ? 1.0 : 0.0; break;
                    default: break;
                }
                if (!push(r)) return false;
                break;
            }
            case ExprOpCode::CallBuiltin: {
                const uint16_t argc = ins.arg2;
                if (sp < argc) { out_error = "Stack underflow in builtin call"; return false; }
                double args[3] = {0.0, 0.0, 0.0};
                for (int k = argc - 1; k >= 0; --k) args[k] = stack[--sp];
                double r = 0.0;
                switch (static_cast<BuiltinFnId>(ins.arg)) {
                    case BuiltinFnId::Min: r = std::min(args[0], args[1]); break;
                    case BuiltinFnId::Max: r = std::max(args[0], args[1]); break;
                    case BuiltinFnId::Clamp: {
                        const double lo = std::min(args[1], args[2]);
                        const double hi = std::max(args[1], args[2]);
                        r = std::clamp(args[0], lo, hi);
                        break;
                    }
                    case BuiltinFnId::Lerp: r = args[0] + (args[1] - args[0]) * args[2]; break;
                    case BuiltinFnId::Abs: r = std::fabs(args[0]); break;
                    case BuiltinFnId::Sqrt:
                        if (args[0] < 0.0) { out_error = "sqrt of negative value"; return false; }
                        r = std::sqrt(args[0]);
                        break;
                    case BuiltinFnId::Smoothstep: {
                        const double denom = args[1] - args[0];
                        if (std::fabs(denom) < 1e-12) {
                            r = (args[2] >= args[1]) ? 1.0 : 0.0;
                        } else {
                            const double t = std::clamp((args[2] - args[0]) / denom, 0.0, 1.0);
                            r = t * t * (3.0 - 2.0 * t);
                        }
                        break;
                    }
                    case BuiltinFnId::Floor: r = std::floor(args[0]); break;
                    case BuiltinFnId::Ceil: r = std::ceil(args[0]); break;
                    case BuiltinFnId::Round: r = std::round(args[0]); break;
                    case BuiltinFnId::Sin: r = std::sin(args[0]); break;
                    case BuiltinFnId::Cos: r = std::cos(args[0]); break;
                    case BuiltinFnId::Pow:
                        r = std::pow(args[0], args[1]);
                        if (!std::isfinite(r)) { out_error = "Invalid pow domain"; return false; }
                        break;
                    case BuiltinFnId::Exp:
                        r = std::exp(args[0]);
                        if (!std::isfinite(r)) { out_error = "exp overflow"; return false; }
                        break;
                    case BuiltinFnId::Log:
                        if (args[0] <= 0.0) { out_error = "log of non-positive value"; return false; }
                        r = std::log(args[0]);
                        break;
                    case BuiltinFnId::Atan2:
                        r = std::atan2(args[0], args[1]);
                        break;
                    case BuiltinFnId::Sign:
                        r = (args[0] > 1e-12) ? 1.0 : ((args[0] < -1e-12) ? -1.0 : 0.0);
                        break;
                    case BuiltinFnId::Step:
                        r = (args[1] >= args[0]) ? 1.0 : 0.0;
                        break;
                }
                if (!push(r)) return false;
                break;
            }
        }
    }
    if (sp != 1) {
        out_error = "Malformed expression stack result";
        return false;
    }
    out_value = stack[0];
    return true;
}

} // namespace spf
