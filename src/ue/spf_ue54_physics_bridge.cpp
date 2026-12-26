#include "ue/spf_ue54_bridge_internal.h"
#include "ue/spf_ue_anim_chain.h"
#include "ue/spf_x64_detour.h"

#include "core/spf_log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <unordered_set>

namespace spf {

using namespace ue54_internal;

void SpfUe54LiveBridge::ApplyRelativeTransformOffset(void* scene_comp, const std::array<float, 9>& offset) {
    if (!scene_comp) return;
    if (std::fabs(offset[0]) > 1e-4f || std::fabs(offset[1]) > 1e-4f || std::fabs(offset[2]) > 1e-4f) {
        InvokeReflectedFunction(scene_comp, "K2_SetRelativeLocation",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"NewLocation"})) {
                        WriteUeVec3Param(buf, p, offset[0], offset[1], offset[2]);
                    }
                }
            });
    }
    if (std::fabs(offset[3]) > 1e-4f || std::fabs(offset[4]) > 1e-4f || std::fabs(offset[5]) > 1e-4f) {
        InvokeReflectedFunction(scene_comp, "K2_SetRelativeRotation",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"NewRotation"})) {
                        WriteUeVec3Param(buf, p, offset[3], offset[4], offset[5]);
                    }
                }
            });
    }
    if (std::fabs(offset[6] - 1.0f) > 1e-4f || std::fabs(offset[7] - 1.0f) > 1e-4f || std::fabs(offset[8] - 1.0f) > 1e-4f) {
        InvokeReflectedFunction(scene_comp, "SetRelativeScale3D",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"NewScale3D", "Scale"})) {
                        WriteUeVec3Param(buf, p, offset[6], offset[7], offset[8]);
                    }
                }
            });
    }
}

UeComponentHandle SpfUe54LiveBridge::SpawnAndAttachMesh(
    UeComponentHandle parent_comp, const std::string& mesh_ue_path, const std::string& mount_bone,
    bool copy_pose, const std::array<float, 9>& offset, const std::string& loop_anim_path,
    const std::string& ppabp_path) {
    if (parent_comp == 0 || mesh_ue_path.empty()) return 0;
    void* parent_obj = reinterpret_cast<void*>(parent_comp);
    if (!refl_.IsObjectAlive(parent_obj)) return 0;

    void* mesh_asset = ResolveObjectByPath(mesh_ue_path, false);
    if (!mesh_asset) return 0;

    // Resolve owning AActor* (via UActorComponent::GetOwner, fallback OuterPrivate)
    void* owner_actor = nullptr;
    InvokeReflectedFunction(parent_obj, "GetOwner", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) { owner_actor = Ue54ReflectionReader::ReadPtrParam(buf, p); break; }
            }
        });
    if (!owner_actor) owner_actor = refl_.GetObjectOuter(parent_obj);
    if (!owner_actor || !refl_.IsObjectAlive(owner_actor)) return 0;

    void* sk_comp_cls = ResolveObjectByPath("/Script/Engine.SkeletalMeshComponent", true);
    if (!sk_comp_cls) return 0;

    void* child = nullptr;
    InvokeReflectedFunction(
        owner_actor, "AddComponentByClass",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"Class"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, sk_comp_cls);
                } else if (ParamNameMatches(p.name, {"bManualAttachment"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                } else if (ParamNameMatches(p.name, {"bDeferredFinish"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                } else if (ParamNameMatches(p.name, {"RelativeTransform"})) {
                    // Identity FTransform: Rotation(0,0,0,1), Translation(0,0,0), Scale3D(1,1,1)
                    if (p.element_size >= 96) {
                        // UE 5.4 LWC double FTransform: Quat(32B) + Trans(32B) + Scale(32B)
                        double id_tr[12] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0};
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, id_tr, sizeof(id_tr));
                    } else if (p.element_size >= 48) {
                        float id_tr[12] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0};
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, id_tr, sizeof(id_tr));
                    }
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) { child = Ue54ReflectionReader::ReadPtrParam(buf, p); break; }
            }
        });
    if (!child || !refl_.IsObjectAlive(child)) return 0;

    // Assign USkeletalMesh (UE 5.4 SetSkeletalMeshAsset -> legacy SetSkeletalMesh fallback)
    bool mesh_set = InvokeReflectedFunction(child, "SetSkeletalMeshAsset",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"NewMesh", "InSkinnedAsset"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, mesh_asset);
                }
            }
        });
    if (!mesh_set) {
        mesh_set = InvokeReflectedFunction(child, "SetSkeletalMesh",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"NewMesh"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, mesh_asset);
                    } else if (ParamNameMatches(p.name, {"bReinitPose"})) {
                        Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                    }
                }
            });
    }
    if (!mesh_set) {
        DestroyAttachment(reinterpret_cast<UeComponentHandle>(child));
        return 0;
    }

    // Attach to parent skeletal mesh component socket/bone
    const UeFName sock_fn = mount_bone.empty() ? UeFName{} : ResolveBoneFName(parent_obj, mount_bone);
    InvokeReflectedFunction(child, "K2_AttachToComponent",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"Parent"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, parent_obj);
                } else if (ParamNameMatches(p.name, {"SocketName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &sock_fn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"LocationRule", "RotationRule", "ScaleRule"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, 0); // EAttachmentRule::KeepRelative
                } else if (ParamNameMatches(p.name, {"bWeldSimulatedBodies"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                }
            }
        });
    ApplyRelativeTransformOffset(child, offset);

    if (copy_pose) {
        InvokeReflectedFunction(child, "SetLeaderPoseComponent",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"NewLeaderBoneComponent", "NewMasterBoneComponent"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, parent_obj);
                    } else if (ParamNameMatches(p.name, {"bForceUpdate"})) {
                        Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                    }
                }
            });
    }
    if (!loop_anim_path.empty()) {
        PlayChildSingleNodeAnimation(child, loop_anim_path, true, 1.0f);
    }
    if (!ppabp_path.empty()) {
        CreateSecondaryAnimInstance(reinterpret_cast<UeComponentHandle>(child), ppabp_path);
    }

    SpfLogger::Instance().Log(
        LogLevel::Info, "UE54",
        "SpawnAndAttachMesh OK: child=0x%p parent=0x%llX bone=%s mesh=%s",
        child, static_cast<unsigned long long>(parent_comp), mount_bone.c_str(), mesh_ue_path.c_str());
    return reinterpret_cast<UeComponentHandle>(child);
}

UeComponentHandle SpfUe54LiveBridge::SpawnAndAttachStaticMesh(
    UeComponentHandle parent_comp,
    const std::string& static_mesh_ue_path,
    const std::string& mount_bone,
    const std::array<float, 9>& offset) {
    if (parent_comp == 0 || static_mesh_ue_path.empty()) return 0;
    void* parent_obj = reinterpret_cast<void*>(parent_comp);
    if (!refl_.IsObjectAlive(parent_obj)) return 0;

    void* sm_asset = ResolveObjectByPath(static_mesh_ue_path, false);
    if (!sm_asset) return 0;

    void* owner_actor = nullptr;
    InvokeReflectedFunction(parent_obj, "GetOwner", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) { owner_actor = Ue54ReflectionReader::ReadPtrParam(buf, p); break; }
            }
        });
    if (!owner_actor) owner_actor = refl_.GetObjectOuter(parent_obj);
    if (!owner_actor || !refl_.IsObjectAlive(owner_actor)) return 0;

    void* sm_comp_cls = ResolveObjectByPath("/Script/Engine.StaticMeshComponent", true);
    if (!sm_comp_cls) return 0;

    void* child = nullptr;
    InvokeReflectedFunction(
        owner_actor, "AddComponentByClass",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"Class"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, sm_comp_cls);
                } else if (ParamNameMatches(p.name, {"bManualAttachment", "bDeferredFinish"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                } else if (ParamNameMatches(p.name, {"RelativeTransform"})) {
                    if (p.element_size >= 96) {
                        double id_tr[12] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0};
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, id_tr, sizeof(id_tr));
                    } else if (p.element_size >= 48) {
                        float id_tr[12] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0};
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, id_tr, sizeof(id_tr));
                    }
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) { child = Ue54ReflectionReader::ReadPtrParam(buf, p); break; }
            }
        });
    if (!child || !refl_.IsObjectAlive(child)) return 0;

    if (!InvokeReflectedFunction(child, "SetStaticMesh",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"NewMesh"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, sm_asset);
                    }
                }
            })) {
        DestroyAttachment(reinterpret_cast<UeComponentHandle>(child));
        return 0;
    }

    const UeFName sock_fn = mount_bone.empty() ? UeFName{} : ResolveBoneFName(parent_obj, mount_bone);
    InvokeReflectedFunction(child, "K2_AttachToComponent",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"Parent"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, parent_obj);
                } else if (ParamNameMatches(p.name, {"SocketName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &sock_fn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"LocationRule", "RotationRule", "ScaleRule"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, 0);
                } else if (ParamNameMatches(p.name, {"bWeldSimulatedBodies"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                }
            }
        });
    ApplyRelativeTransformOffset(child, offset);

    SpfLogger::Instance().Log(
        LogLevel::Info, "UE54",
        "SpawnAndAttachStaticMesh OK: child=0x%p parent=0x%llX bone=%s sm=%s",
        child, static_cast<unsigned long long>(parent_comp), mount_bone.c_str(), static_mesh_ue_path.c_str());
    return reinterpret_cast<UeComponentHandle>(child);
}

void SpfUe54LiveBridge::SetAttachmentVisible(UeComponentHandle child_comp, bool visible) {
    void* obj = reinterpret_cast<void*>(child_comp);
    InvokeReflectedFunction(obj, "SetVisibility", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"bNewVisibility"})) {
                Ue54ReflectionReader::WriteBoolParam(buf, p, visible);
            } else if (ParamNameMatches(p.name, {"bPropagateToChildren"})) {
                Ue54ReflectionReader::WriteBoolParam(buf, p, true);
            }
        }
    });
}

void SpfUe54LiveBridge::SetAttachmentPlayRate(UeComponentHandle child_comp, float rate) {
    if (child_comp == 0) return;
    void* obj = reinterpret_cast<void*>(child_comp);
    InvokeReflectedFunction(obj, "SetPlayRate", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"Rate", "InRate"})) {
                Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(rate));
            }
        }
    });
}

void SpfUe54LiveBridge::DestroyAttachment(UeComponentHandle child_comp) {
    if (child_comp == 0) return;
    void* obj = reinterpret_cast<void*>(child_comp);
    if (refl_.IsObjectAlive(obj)) {
        InvokeReflectedFunction(obj, "K2_DestroyComponent", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"Object"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, obj);
                }
            }
        });
    }
    EvictComponentCaches(child_comp);
}

namespace {

uint64_t HashNiagaraOverrideKeyFnv1a(std::string_view s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string FormatNiagaraFloatKey(float v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%.4f", static_cast<double>(v));
    return buf;
}

std::string BuildNiagaraTemplateCacheKey(const std::string& mod_id, const AttachmentDecl& decl) {
    const auto& ov = decl.niagara_override;
    std::string key;
    key.reserve(256);
    key += ToLowerAscii(NormalizeUePath(decl.niagara_path));
    key += "|cl=";
    key += ov.clone ? '1' : '0';
    key += "|cet=";
    key += ov.clear_effect_type ? '1' : '0';
    key += "|ei=";
    key += std::to_string(ov.emitter_index);
    key += "|si=";
    if (ov.has_sub_image) {
        key += FormatNiagaraFloatKey(ov.sub_image[0]);
        key += ',';
        key += FormatNiagaraFloatKey(ov.sub_image[1]);
    }
    key += "|mp=";
    key += ToLowerAscii(NormalizeUePath(ov.mat_parent_path));
    if (!ov.mat_textures.empty()) {
        std::vector<std::pair<std::string, std::string>> texs;
        texs.reserve(ov.mat_textures.size());
        for (const auto& kv : ov.mat_textures) {
            texs.emplace_back(ToLowerAscii(kv.first), ToLowerAscii(NormalizeUePath(kv.second)));
        }
        std::sort(texs.begin(), texs.end());
        key += "|tx=";
        for (const auto& kv : texs) {
            key += kv.first;
            key += '=';
            key += kv.second;
            key += ';';
        }
    }
    if (!ov.mesh_path.empty()) {
        key += "|ms=";
        key += ToLowerAscii(NormalizeUePath(ov.mesh_path));
        key += "|sc=";
        for (size_t i = 0; i < ov.mesh_scales.size(); ++i) {
            if (i > 0) key += ',';
            key += FormatNiagaraFloatKey(ov.mesh_scales[i]);
        }
        key += "|sh=";
        key += ov.mesh_cast_shadows ? '1' : '0';
    }
    if (!ov.curve_scales.empty()) {
        std::vector<std::pair<std::string, float>> csc;
        csc.reserve(ov.curve_scales.size());
        for (const auto& kv : ov.curve_scales) {
            csc.emplace_back(ToLowerAscii(kv.first), kv.second);
        }
        std::sort(csc.begin(), csc.end());
        key += "|cs=";
        for (const auto& kv : csc) {
            key += kv.first;
            key += '=';
            key += FormatNiagaraFloatKey(kv.second);
            key += ';';
        }
    }
    // Isolate templates that carry dynamic MID scalar/color overrides per attachment so
    // live expression updates on AttachA never stomp AttachB's MID!
    if (!ov.mat_scalars.empty() || !ov.mat_colors.empty()) {
        key += "|owner=";
        key += ToLowerAscii(mod_id);
        key += '/';
        key += ToLowerAscii(decl.id);
    }
    return key;
}

bool AppendPointerToUeTArray(UeTArray<void*>* arr, void* new_elem, UeMemoryReallocFn realloc_fn) {
    if (!arr || !realloc_fn) return false;
    if (arr->num < 0 || arr->num > 1024 || arr->max < arr->num) return false;
    if (arr->num >= arr->max) {
        const int32_t new_max = (arr->max > 0) ? std::max<int32_t>(arr->max * 2, arr->num + 1) : 4;
        void* new_buf = nullptr;
        const bool ok = InvokeWithSeh([&]() {
            new_buf = realloc_fn(arr->data, static_cast<size_t>(new_max) * sizeof(void*), alignof(void*));
        });
        if (!ok || !IsFastUserPtr(new_buf)) return false;
        arr->data = static_cast<void**>(new_buf);
        arr->max = new_max;
    }
    arr->data[arr->num] = new_elem;
    ++arr->num;
    return true;
}

bool IsReadableMemRangeLocal(const void* addr, size_t bytes) {
    if (!addr || bytes == 0) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD p = mbi.Protect & 0xFFu;
    const bool ok = (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
                     p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY);
    if (!ok || (mbi.Protect & PAGE_GUARD)) return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return start + bytes >= start && start + bytes <= end;
}

bool IsExecutableInModuleLocal(uintptr_t addr, uintptr_t mod_base, uintptr_t mod_end) {
    if (addr < mod_base || addr >= mod_end) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD)) return false;
    const DWORD p = mbi.Protect & 0xFFu;
    return (p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY);
}

bool MatchCurveWildcardLower(std::string_view pat, std::string_view str) {
    size_t pi = 0, si = 0, star_p = std::string_view::npos, star_s = 0;
    while (si < str.size()) {
        if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == str[si])) {
            ++pi;
            ++si;
        } else if (pi < pat.size() && pat[pi] == '*') {
            star_p = pi++;
            star_s = si;
        } else if (star_p != std::string_view::npos) {
            pi = star_p + 1u;
            si = ++star_s;
        } else {
            return false;
        }
    }
    while (pi < pat.size() && pat[pi] == '*') ++pi;
    return pi == pat.size();
}

bool MatchCurveNameRule(std::string_view pattern, const std::vector<std::string>& candidates) {
    if (pattern.empty() || candidates.empty()) return false;
    const std::string pat_low = ToLowerAscii(pattern);
    const bool has_wild = (pat_low.find('*') != std::string::npos || pat_low.find('?') != std::string::npos);
    for (const auto& cand : candidates) {
        if (cand.empty()) continue;
        const std::string c_low = ToLowerAscii(cand);
        if (has_wild) {
            if (MatchCurveWildcardLower(pat_low, c_low)) return true;
        } else {
            if (c_low == pat_low || c_low.find(pat_low) != std::string::npos) return true;
        }
    }
    return false;
}

bool LookupPeRuntimeFunctionRange(
    uintptr_t mod_base,
    size_t image_size,
    uintptr_t target_addr,
    uintptr_t& out_begin,
    uintptr_t& out_end) {
    out_begin = target_addr;
    out_end = 0;
    if (mod_base == 0 || image_size < sizeof(IMAGE_DOS_HEADER) || target_addr < mod_base) return false;
    const uintptr_t rva = target_addr - mod_base;
    if (rva >= image_size) return false;
    const auto* raw = reinterpret_cast<const uint8_t*>(mod_base);
    if (!IsReadableMemRangeLocal(raw, sizeof(IMAGE_DOS_HEADER))) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(raw);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
    if (static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS) > image_size) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(raw + dos->e_lfanew);
    if (!IsReadableMemRangeLocal(nt, sizeof(IMAGE_NT_HEADERS)) || nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const auto& exc = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (exc.VirtualAddress == 0 || exc.Size < sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY)) return false;
    if (static_cast<size_t>(exc.VirtualAddress) + exc.Size > image_size) return false;
    const auto* table = reinterpret_cast<const IMAGE_RUNTIME_FUNCTION_ENTRY*>(raw + exc.VirtualAddress);
    const size_t count = exc.Size / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY);
    if (!IsReadableMemRangeLocal(table, sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY))) return false;

    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        const auto& e = table[mid];
        if (rva < e.BeginAddress) {
            hi = mid;
        } else if (rva >= e.EndAddress) {
            lo = mid + 1u;
        } else {
            // Unwind UNW_FLAG_CHAININFO (cold-split fragments) back to the true root function prologue!
            IMAGE_RUNTIME_FUNCTION_ENTRY cur = e;
            for (int hop = 0; hop < 8; ++hop) {
                const uint32_t unwind_rva = cur.UnwindData & ~1u;
                if (unwind_rva == 0 || static_cast<size_t>(unwind_rva) + 4u > image_size) break;
                const uint8_t* ui = raw + unwind_rva;
                if (!IsReadableMemRangeLocal(ui, 4u)) break;
                const uint8_t flags = static_cast<uint8_t>(ui[0] >> 3u);
                if ((flags & 0x04u) == 0u) break; // UNW_FLAG_CHAININFO = 0x04
                const uint32_t code_cnt = ui[2];
                const uint32_t chain_off = 4u + (((code_cnt + 1u) & ~1u) * 2u);
                if (static_cast<size_t>(unwind_rva) + chain_off + sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) > image_size) {
                    break;
                }
                const uint8_t* cp = ui + chain_off;
                if (!IsReadableMemRangeLocal(cp, sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY))) break;
                IMAGE_RUNTIME_FUNCTION_ENTRY parent{};
                std::memcpy(&parent, cp, sizeof(parent));
                if (parent.BeginAddress == 0 || parent.EndAddress <= parent.BeginAddress ||
                    parent.BeginAddress == cur.BeginAddress) {
                    break;
                }
                cur = parent;
            }
            out_begin = mod_base + cur.BeginAddress;
            out_end = mod_base + cur.EndAddress;
            return out_end > out_begin;
        }
    }
    return false;
}

bool MatchWideStringExactAt(uintptr_t addr, const wchar_t* expected) {
    if (!expected) return false;
    const size_t wlen = std::wcslen(expected);
    const size_t bytes = (wlen + 1u) * sizeof(wchar_t);
    const void* p = reinterpret_cast<const void*>(addr);
    if (!IsReadableMemRangeLocal(p, bytes)) return false;
    wchar_t buf[96]{};
    if (wlen + 1u > std::size(buf)) return false;
    if (!SafeReadMemRaw(p, buf, bytes)) return false;
    return std::wmemcmp(buf, expected, wlen + 1u) == 0;
}

bool MatchWideSubstringAt(uintptr_t addr, const wchar_t* needle, size_t max_chars = 96u) {
    if (!needle) return false;
    const size_t nlen = std::wcslen(needle);
    if (nlen == 0 || nlen > max_chars) return false;
    const void* p = reinterpret_cast<const void*>(addr);
    if (!IsReadableMemRangeLocal(p, nlen * sizeof(wchar_t))) return false;
    wchar_t buf[128]{};
    size_t copy_chars = std::min<size_t>(max_chars, std::size(buf) - 1u);
    while (copy_chars >= nlen && !IsReadableMemRangeLocal(p, copy_chars * sizeof(wchar_t))) {
        copy_chars /= 2u;
    }
    if (copy_chars < nlen) return false;
    if (!SafeReadMemRaw(p, buf, copy_chars * sizeof(wchar_t))) return false;
    buf[copy_chars] = L'\0';
    return std::wcsstr(buf, needle) != nullptr;
}

void AnalyzeMallocArgShiftLocal(
    const uint8_t* insn,
    uint8_t len,
    bool& saw_rdx_write,
    bool& saw_r8_write,
    bool& saw_r9_write,
    bool& saw_r8_to_r9,
    bool& saw_rdx_to_r8,
    bool& saw_rcx_to_rdx,
    bool& saw_gmalloc_null_test) {
    if (!insn || len < 2u) return;
    size_t i = 0;
    while (i < len && (insn[i] == 0x66u || insn[i] == 0x67u || insn[i] == 0xF0u ||
                       insn[i] == 0xF2u || insn[i] == 0xF3u)) {
        ++i;
    }
    if (i + 1u >= len) return;
    uint8_t rex = 0;
    if ((insn[i] & 0xF0u) == 0x40u) {
        rex = insn[i++];
        if (i + 1u >= len) return;
    }
    const uint8_t op = insn[i];
    const uint8_t modrm = insn[i + 1u];
    const uint8_t mod = (modrm >> 6u) & 3u;
    const uint8_t reg = static_cast<uint8_t>(((modrm >> 3u) & 7u) | ((rex & 0x04u) ? 8u : 0u));
    const uint8_t rm = static_cast<uint8_t>((modrm & 7u) | ((rex & 0x01u) ? 8u : 0u));

    // test reg, reg (85 C0..FF) or cmp qword [rip+disp], 0 (48 83 3D .. 00)
    if ((op == 0x85u && mod == 3u && reg == rm) ||
        (op == 0x83u && ((modrm >> 3u) & 7u) == 7u && (modrm & 0xC7u) == 0x05u)) {
        saw_gmalloc_null_test = true;
    }

    auto record_dst = [&](uint8_t dst, int src_if_reg) {
        if (dst == 2u) {
            saw_rdx_write = true;
            if (src_if_reg == 1) saw_rcx_to_rdx = true;
        } else if (dst == 8u) {
            saw_r8_write = true;
            if (src_if_reg == 2) saw_rdx_to_r8 = true;
        } else if (dst == 9u) {
            saw_r9_write = true;
            if (src_if_reg == 8) saw_r8_to_r9 = true;
        }
    };

    if (op == 0x8Bu || op == 0x63u) {
        record_dst(reg, (mod == 3u) ? static_cast<int>(rm) : -1);
    } else if (op == 0x89u && mod == 3u) {
        record_dst(rm, static_cast<int>(reg));
    }
}

bool InstructionIsIndirectVTableBranch(const uint8_t* insn, uint8_t len, uint32_t& out_disp) {
    out_disp = 0;
    if (!insn || len < 3u) return false;
    size_t i = 0;
    while (i < len && (insn[i] == 0x66u || insn[i] == 0x67u || insn[i] == 0xF2u || insn[i] == 0xF3u ||
                       (insn[i] & 0xF0u) == 0x40u)) {
        ++i;
    }
    if (i + 2u >= len || insn[i] != 0xFFu) return false;
    const uint8_t modrm = insn[i + 1u];
    const uint8_t reg_op = (modrm >> 3u) & 7u;
    const uint8_t mod = (modrm >> 6u) & 3u;
    const uint8_t rm = modrm & 7u;
    if (reg_op != 2u && reg_op != 4u) return false; // CALL r/m64 or JMP r/m64
    if (mod == 1u && rm != 4u && i + 3u <= len) {
        const int8_t d8 = static_cast<int8_t>(insn[i + 2u]);
        if (d8 > 0 && (d8 % 8) == 0) {
            out_disp = static_cast<uint32_t>(d8);
            return true;
        }
    }
    return false;
}

bool DecodeBaseDispMemoryOp(
    const uint8_t* code,
    uint8_t len,
    uint8_t& out_op,
    uint8_t& out_op2,
    uint8_t& out_modrm_reg,
    uint32_t& out_disp,
    uint8_t& out_imm8,
    bool& out_has_imm8) {
    out_op = 0;
    out_op2 = 0;
    out_modrm_reg = 0;
    out_disp = 0;
    out_imm8 = 0;
    out_has_imm8 = false;
    if (!code || len < 3u) return false;
    size_t p = 0;
    while (p < len && (code[p] == 0x66u || code[p] == 0x67u || code[p] == 0xF0u ||
                       code[p] == 0xF2u || code[p] == 0xF3u)) {
        ++p;
    }
    if (p < len && (code[p] & 0xF0u) == 0x40u) ++p; // REX
    if (p >= len) return false;
    out_op = code[p++];
    if (out_op == 0x0Fu) {
        if (p >= len) return false;
        out_op2 = code[p++];
    }
    if (p >= len) return false;
    const uint8_t modrm = code[p++];
    const uint8_t mod = (modrm >> 6u) & 3u;
    const uint8_t rm = modrm & 7u;
    out_modrm_reg = (modrm >> 3u) & 7u;
    if (mod != 1u && mod != 2u) return false;
    if (rm == 4u) {
        if (p >= len) return false; // skip SIB (only simple [reg + disp] without index or [rsp+disp])
        const uint8_t sib = code[p++];
        const uint8_t index = (sib >> 3u) & 7u;
        if (index != 4u) return false;
    }
    if (mod == 1u) {
        if (p + 1u > len) return false;
        const int8_t d8 = static_cast<int8_t>(code[p++]);
        if (d8 < 0) return false;
        out_disp = static_cast<uint32_t>(d8);
    } else {
        if (p + 4u > len) return false;
        int32_t d32 = 0;
        std::memcpy(&d32, code + p, 4u);
        p += 4u;
        if (d32 < 0) return false;
        out_disp = static_cast<uint32_t>(d32);
    }
    if (p < len) {
        out_imm8 = code[p];
        out_has_imm8 = true;
    }
    return true;
}

bool FindFullyLoadedFieldFromPostLoadCode(
    uintptr_t postload_fn,
    uintptr_t mod_base,
    size_t img_size,
    const void* cloned_sys,
    const void* sys_cdo,
    uint32_t hint_off_a,
    uint32_t hint_off_b,
    uint32_t& out_off,
    uint8_t& out_mask) {
    out_off = UINT32_MAX;
    out_mask = 0xFFu;
    if (postload_fn == 0 || mod_base == 0 || img_size < 0x1000u || !cloned_sys) return false;
    const uintptr_t mod_end = mod_base + img_size;

    struct Cand {
        uint32_t off = 0;
        uint8_t mask = 0xFFu;
        int score = 0;
    };
    Cand best{};
    bool found_any = false;

    auto is_pow2_u8 = [](uint8_t v) -> bool { return v != 0u && (v & static_cast<uint8_t>(v - 1u)) == 0u; };

    auto scan_func = [&](uintptr_t fn_addr, bool is_callee, std::vector<uintptr_t>* out_callees) {
        uintptr_t fn_begin = fn_addr;
        uintptr_t fn_end = 0;
        const bool has_pdata = LookupPeRuntimeFunctionRange(mod_base, img_size, fn_addr, fn_begin, fn_end);
        const size_t limit = has_pdata ? std::min<size_t>(fn_end - fn_begin, 8192u) : 512u;
        if (limit < 8u || !IsExecutableInModuleLocal(fn_begin, mod_base, mod_end)) return;

        struct ByteTestHit {
            size_t ip_off = 0;
            uint32_t disp = 0;
            uint8_t mask = 0xFFu;
            bool is_bitfield = false;
        };
        std::vector<ByteTestHit> tests;
        size_t off = 0;
        while (off < limit) {
            const uintptr_t cur_ip = fn_begin + off;
            const size_t peek = std::min<size_t>(limit - off, 16u);
            if (!IsReadableMemRangeLocal(reinterpret_cast<const void*>(cur_ip), peek)) break;
            const auto* code = reinterpret_cast<const uint8_t*>(cur_ip);
            const X64InsnInfo insn = DecodeX64Insn(code, peek, cur_ip);
            if (insn.length == 0 || off + insn.length > limit) break;
            if (!has_pdata && insn.is_int3_or_ud2) break;

            if (out_callees && (insn.is_call_rel32 || insn.is_jmp_rel32)) {
                const uintptr_t tgt = insn.target_addr;
                if (tgt >= mod_base && tgt < mod_end && IsExecutableInModuleLocal(tgt, mod_base, mod_end)) {
                    uintptr_t tb = tgt, te = 0;
                    if (LookupPeRuntimeFunctionRange(mod_base, img_size, tgt, tb, te)) {
                        if (tgt == tb) out_callees->push_back(tb);
                    } else {
                        out_callees->push_back(tgt);
                    }
                }
            }

            uint8_t op = 0, op2 = 0, reg_f = 0, imm8 = 0;
            uint32_t disp = 0;
            bool has_imm8 = false;
            if (DecodeBaseDispMemoryOp(code, insn.length, op, op2, reg_f, disp, imm8, has_imm8) &&
                disp >= 0x40u && disp <= 0x1800u) {
                // Read/test patterns for `if (bFullyLoaded) return;`
                if (op == 0x80u && reg_f == 7u && has_imm8 && imm8 == 0u) {
                    tests.push_back({off, disp, 0xFFu, false}); // cmp byte ptr [reg+disp], 0
                } else if (op == 0x38u || op == 0x8Au || (op == 0x0Fu && op2 == 0xB6u)) {
                    tests.push_back({off, disp, 0xFFu, false}); // cmp/mov/movzx byte ptr [reg+disp]
                } else if (op == 0xF6u && reg_f == 0u && has_imm8 && is_pow2_u8(imm8)) {
                    tests.push_back({off, disp, imm8, true});   // test byte ptr [reg+disp], bitmask
                    if (imm8 == 1u) {
                        tests.push_back({off, disp, 0xFFu, false}); // MSVC also emits `test [reg+disp], 1` for plain `bool`!
                    }
                }

                // Write patterns for `bFullyLoaded = true;`
                bool is_set_bool = (op == 0xC6u && reg_f == 0u && has_imm8 && imm8 == 1u);
                bool is_set_reg = (op == 0x88u);
                bool is_set_bit = (op == 0x80u && reg_f == 1u && has_imm8 && is_pow2_u8(imm8));
                if (is_set_bool || is_set_reg || is_set_bit) {
                    for (size_t ti = tests.size(); ti > 0; --ti) {
                        const auto& th = tests[ti - 1u];
                        if (off < th.ip_off || off - th.ip_off > 96u) break;
                        if (th.disp != disp) continue;
                        if (th.is_bitfield != is_set_bit) continue;
                        if (th.is_bitfield && th.mask != imm8) continue;

                        uint8_t cur_b = 0;
                        if (!SafeReadMemRaw(static_cast<const uint8_t*>(cloned_sys) + disp, &cur_b, 1u)) continue;
                        const bool live_is_set = th.is_bitfield ? ((cur_b & th.mask) != 0u) : (cur_b == 1u);
                        if (!live_is_set) continue;

                        bool cdo_is_zero = true;
                        if (sys_cdo) {
                            uint8_t cdo_b = 0;
                            if (SafeReadMemRaw(static_cast<const uint8_t*>(sys_cdo) + disp, &cdo_b, 1u)) {
                                cdo_is_zero = th.is_bitfield ? ((cdo_b & th.mask) == 0u) : (cdo_b == 0u);
                            }
                        }
                        if (!cdo_is_zero) continue;

                        int sc = 10;
                        if (is_set_bool || is_set_bit) sc += 30;
                        if (is_callee && th.ip_off < 96u) sc += 50; // Very first guard in UpdateSystemAfterLoad()!
                        if (hint_off_a != UINT32_MAX && disp >= hint_off_a && disp <= hint_off_a + 64u) sc += 40;
                        if (hint_off_b != UINT32_MAX && disp <= hint_off_b && hint_off_b - disp <= 64u) sc += 40;
                        if (!found_any || sc > best.score) {
                            best = {disp, th.mask, sc};
                            found_any = true;
                        }
                    }
                }
            }
            off += insn.length;
        }
    };

    std::vector<uintptr_t> callees;
    scan_func(postload_fn, false, &callees);
    std::unordered_set<uintptr_t> seen_callees;
    for (uintptr_t c : callees) {
        if (seen_callees.size() >= 48u) break;
        if (seen_callees.insert(c).second) {
            scan_func(c, true, nullptr);
        }
    }
    if (found_any) {
        out_off = best.off;
        out_mask = best.mask;
        return true;
    }
    return false;
}

} // namespace

void SpfUe54LiveBridge::RestoreAndUnpinNiagaraTemplateLocked(NiagaraTemplateCacheEntry& e) {
    if (!e.scheme2_backups.empty()) {
        for (const auto& b : e.scheme2_backups) {
            if (void* rp = refl_.ResolveWeak(b.rp_weak)) {
                InvokeWithSeh([&]() {
                    WriteAt<UeFName>(rp, b.field_off, b.orig_fname);
                });
            }
        }
        e.scheme2_backups.clear();
    }
    if (e.mid_weak.IsSet() && !e.mid_was_root) refl_.TryUnpinObjectRootSet(e.mid_weak);
    if (e.sys_weak.IsSet() && !e.sys_was_root) refl_.TryUnpinObjectRootSet(e.sys_weak);
    if (e.pkg_weak.IsSet() && !e.pkg_was_root) refl_.TryUnpinObjectRootSet(e.pkg_weak);
}

void SpfUe54LiveBridge::UnpinNiagaraTemplateCacheLocked() {
    for (auto& kv : niagara_template_cache_) {
        RestoreAndUnpinNiagaraTemplateLocked(kv.second);
    }
    niagara_template_cache_.clear();
}

void SpfUe54LiveBridge::ClearNiagaraTemplateCache(bool /*allow_ue_calls*/) {
    std::lock_guard<std::mutex> lk(cache_mu_);
    UnpinNiagaraTemplateCacheLocked();
    niagara_comp_usage_map_.clear();
    ++niagara_clone_epoch_;
}

void SpfUe54LiveBridge::TryAutoDiscoverNiagaraCoreSymbols() {
    auto& syms = refl_.MutableSymbols();
    if (syms.create_package && syms.load_package && syms.fmemory_realloc) return;
    if (niagara_core_syms_probed_) return;
    niagara_core_syms_probed_ = true;

    const uintptr_t mod_base = syms.module_base;
    const size_t img_size = syms.image_size;
    if (mod_base == 0 || img_size < 0x1000u) return;
    const uintptr_t mod_end = mod_base + img_size;
    const auto& prof = refl_.Profile();

    uintptr_t found_create_pkg = reinterpret_cast<uintptr_t>(syms.create_package);
    uintptr_t found_load_pkg = reinterpret_cast<uintptr_t>(syms.load_package);
    uintptr_t found_realloc = reinterpret_cast<uintptr_t>(syms.fmemory_realloc);
    uintptr_t found_static_load_internal = 0;

    // ------------------------------------------------------------------------
    // Phase 1: Zero-Cold-Page .rdata UTF-16 Fatal/Log String -> Already-Decrypted .text LEA Xref Locator
    // Handles BOTH NO_LOGGING=1 (direct LEA to UTF-16 string) AND NO_LOGGING=0 (LEA to FStaticBasicLogRecord
    // in .rdata whose first qword points to the UTF-16 string), strictly skipping every PAGE_NOACCESS page!
    // ------------------------------------------------------------------------
    size_t rdata_str_hits = 0;
    size_t decrypted_text_kb = 0;
    if (!found_create_pkg || !found_load_pkg) {
        enum class XrefTag : uint8_t { CreatePkg = 1, StaticLoadInternal = 2, LoadPkg = 3 };
        struct WideNeedle {
            const wchar_t* text;
            size_t len;
            XrefTag tag;
        };
        static constexpr WideNeedle kNeedles[] = {
            {L"Attempted to create a package with name containing double slashes", 65u, XrefTag::CreatePkg},
            {L"Attempted to create a package with an empty package name.", 57u, XrefTag::CreatePkg},
            {L"Attempted to create a package named 'None'", 42u, XrefTag::CreatePkg},
            {L"Return an object still needing load from StaticLoadObjectInternal", 65u, XrefTag::StaticLoadInternal},
            {L"LoadPackage can't find package", 30u, XrefTag::LoadPkg},
            {L"Empty name passed to LoadPackage.", 33u, XrefTag::LoadPkg},
        };

        // Enumerate readable non-exec .rdata sections + exec .text section bounds from PE header
        struct SecRange { uintptr_t start; size_t size; };
        std::vector<SecRange> rdata_secs;
        std::vector<SecRange> text_secs;
        const auto* raw_img = reinterpret_cast<const uint8_t*>(mod_base);
        if (IsReadableMemRangeLocal(raw_img, sizeof(IMAGE_DOS_HEADER))) {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(raw_img);
            if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 &&
                static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS) <= img_size) {
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(raw_img + dos->e_lfanew);
                if (IsReadableMemRangeLocal(nt, sizeof(IMAGE_NT_HEADERS)) && nt->Signature == IMAGE_NT_SIGNATURE) {
                    const auto* sec = IMAGE_FIRST_SECTION(nt);
                    for (WORD si = 0; si < nt->FileHeader.NumberOfSections; ++si) {
                        const size_t va = sec[si].VirtualAddress;
                        const size_t vsz = sec[si].Misc.VirtualSize ? sec[si].Misc.VirtualSize : sec[si].SizeOfRawData;
                        if (va == 0 || vsz == 0 || va + vsz > img_size) continue;
                        const DWORD ch = sec[si].Characteristics;
                        if (ch & IMAGE_SCN_MEM_EXECUTE) {
                            text_secs.push_back({mod_base + va, vsz});
                        } else if ((ch & IMAGE_SCN_MEM_READ) && !(ch & IMAGE_SCN_MEM_WRITE)) {
                            rdata_secs.push_back({mod_base + va, vsz});
                        }
                    }
                }
            }
        }

        std::unordered_map<uintptr_t, XrefTag> xref_targets;
        std::vector<std::pair<uintptr_t, XrefTag>> raw_str_addrs;
        InvokeWithSeh([&]() {
        for (const auto& rs : rdata_secs) {
            uintptr_t cur = rs.start;
            const uintptr_t sec_end = rs.start + rs.size;
            while (cur < sec_end) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) break;
                const uintptr_t reg_end = std::min<uintptr_t>(
                    reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize, sec_end);
                const DWORD p = mbi.Protect & 0xFFu;
                const bool readable = (mbi.State == MEM_COMMIT) && !(mbi.Protect & PAGE_GUARD) &&
                                      (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
                                       p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE);
                if (readable && reg_end > cur + 64u) {
                    const auto* bytes = reinterpret_cast<const uint8_t*>(cur);
                    const size_t rlen = static_cast<size_t>(reg_end - cur);
                    for (const auto& nd : kNeedles) {
                        const size_t nbytes = nd.len * sizeof(wchar_t);
                        if (nbytes > rlen) continue;
                        uint32_t head4 = 0;
                        std::memcpy(&head4, nd.text, 4u);
                        const size_t lim = rlen - nbytes;
                        for (size_t off = 0; off <= lim; off += 2u) {
                            uint32_t v4 = 0;
                            std::memcpy(&v4, bytes + off, 4u);
                            if (v4 != head4) continue;
                            if (std::memcmp(bytes + off, nd.text, nbytes) == 0) {
                                const uintptr_t saddr = cur + off;
                                xref_targets[saddr] = nd.tag;
                                raw_str_addrs.emplace_back(saddr, nd.tag);
                                ++rdata_str_hits;
                                off += nbytes - 2u;
                            }
                        }
                    }
                }
                if (reg_end <= cur) break;
                cur = reg_end;
            }
        }

        // Also locate any FStaticBasicLogRecord in .rdata whose first qword points to a matched string!
        if (!raw_str_addrs.empty()) {
            uintptr_t min_s = UINTPTR_MAX, max_s = 0;
            for (const auto& kv : raw_str_addrs) {
                if (kv.first < min_s) min_s = kv.first;
                if (kv.first > max_s) max_s = kv.first;
            }
            for (const auto& rs : rdata_secs) {
                uintptr_t cur = (rs.start + 7u) & ~static_cast<uintptr_t>(7u);
                const uintptr_t sec_end = rs.start + rs.size;
                while (cur + 8u <= sec_end) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) break;
                    const uintptr_t reg_end = std::min<uintptr_t>(
                        reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize, sec_end);
                    const DWORD p = mbi.Protect & 0xFFu;
                    const bool readable = (mbi.State == MEM_COMMIT) && !(mbi.Protect & PAGE_GUARD) &&
                                          (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY);
                    if (readable && reg_end >= cur + 8u) {
                        const auto* qwords = reinterpret_cast<const uintptr_t*>(cur);
                        const size_t qcnt = static_cast<size_t>((reg_end - cur) / 8u);
                        for (size_t qi = 0; qi < qcnt; ++qi) {
                            const uintptr_t qv = qwords[qi];
                            if (qv < min_s || qv > max_s) continue;
                            for (const auto& kv : raw_str_addrs) {
                                if (qv == kv.first) {
                                    xref_targets[cur + qi * 8u] = kv.second;
                                    break;
                                }
                            }
                        }
                    }
                    if (reg_end <= cur) break;
                    cur = (reg_end + 7u) & ~static_cast<uintptr_t>(7u);
                }
            }
        }

        // Scan ONLY already-decrypted PAGE_EXECUTE_READ* regions of .text for 7-byte RIP-relative LEA xrefs!
        if (!xref_targets.empty()) {
            uintptr_t min_t = UINTPTR_MAX, max_t = 0;
            for (const auto& kv : xref_targets) {
                if (kv.first < min_t) min_t = kv.first;
                if (kv.first > max_t) max_t = kv.first;
            }
            for (const auto& ts : text_secs) {
                uintptr_t cur = ts.start;
                const uintptr_t sec_end = ts.start + ts.size;
                while (cur < sec_end) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) break;
                    const uintptr_t reg_end = std::min<uintptr_t>(
                        reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize, sec_end);
                    const DWORD p = mbi.Protect & 0xFFu;
                    const bool is_exec_decrypted =
                        (mbi.State == MEM_COMMIT) && !(mbi.Protect & PAGE_GUARD) &&
                        (p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY);
                    if (is_exec_decrypted && reg_end > cur + 7u) {
                        const auto* code = reinterpret_cast<const uint8_t*>(cur);
                        const size_t rlen = static_cast<size_t>(reg_end - cur);
                        decrypted_text_kb += rlen / 1024u;
                        const size_t lim = rlen - 7u;
                        for (size_t off = 0; off <= lim; ++off) {
                            const uint8_t b0 = code[off];
                            if ((b0 != 0x48u && b0 != 0x4Cu) || code[off + 1u] != 0x8Du) continue;
                            if ((code[off + 2u] & 0xC7u) != 0x05u) continue;
                            int32_t disp = 0;
                            std::memcpy(&disp, code + off + 3u, 4u);
                            const uintptr_t tgt = static_cast<uintptr_t>(
                                static_cast<int64_t>(cur + off + 7u) + static_cast<int64_t>(disp));
                            if (tgt < min_t || tgt > max_t) continue;
                            const auto xit = xref_targets.find(tgt);
                            if (xit == xref_targets.end()) continue;
                            uintptr_t fn_begin = 0, fn_end = 0;
                            if (!LookupPeRuntimeFunctionRange(mod_base, img_size, cur + off, fn_begin, fn_end)) {
                                continue;
                            }
                            if (!IsExecutableInModuleLocal(fn_begin, mod_base, mod_end)) continue;
                            if (xit->second == XrefTag::CreatePkg && !found_create_pkg) {
                                found_create_pkg = fn_begin;
                            } else if (xit->second == XrefTag::StaticLoadInternal && !found_static_load_internal) {
                                found_static_load_internal = fn_begin;
                            } else if (xit->second == XrefTag::LoadPkg && !found_load_pkg) {
                                found_load_pkg = fn_begin;
                            }
                        }
                    }
                    if (reg_end <= cur) break;
                    cur = reg_end;
                    if (found_create_pkg && found_load_pkg && found_static_load_internal) break;
                }
                if (found_create_pkg && found_load_pkg && found_static_load_internal) break;
            }
        }
        });
    }

    // ------------------------------------------------------------------------
    // Phase 2: Seeded Decrypted-Only Call-Graph BFS (finds FMemory::Realloc + ResolveName + LoadPackage!)
    // ------------------------------------------------------------------------
    std::deque<std::pair<uintptr_t, int>> queue;
    std::unordered_set<uintptr_t> visited;
    auto push_seed = [&](uintptr_t addr, int depth) {
        if (addr < mod_base || addr >= mod_end) return;
        uintptr_t fn_begin = addr;
        uintptr_t fn_end = 0;
        if (LookupPeRuntimeFunctionRange(mod_base, img_size, addr, fn_begin, fn_end)) {
            addr = fn_begin;
        }
        if (!IsExecutableInModuleLocal(addr, mod_base, mod_end)) return;
        if (visited.insert(addr).second) {
            queue.emplace_back(addr, depth);
        }
    };

    if (found_create_pkg) push_seed(found_create_pkg, 0);
    if (found_static_load_internal) push_seed(found_static_load_internal, 0);
    if (found_load_pkg) push_seed(found_load_pkg, 0);
    if (syms.static_load_object) push_seed(reinterpret_cast<uintptr_t>(syms.static_load_object), 0);

    if (void* ksl = FindKismetSystemLibraryCdo()) {
        for (const char* fname : {"LoadAsset_Blocking", "LoadClassAsset_Blocking",
                                  "MakeSoftObjectPath", "GetDisplayName", "GetPathName"}) {
            if (void* ufn = refl_.FindFunction(ksl, fname, false)) {
                void* native_fn = ReadAt<void*>(ufn, prof.ufunc_native_ptr);
                if (IsFastUserPtr(native_fn)) {
                    push_seed(reinterpret_cast<uintptr_t>(native_fn), 0);
                }
            }
        }
    }
    if (void* gps_cls = ResolveObjectByPath("/Script/Engine.GameplayStatics", true)) {
        if (void* gps_cdo = ResolveClassDefaultObjectFast(gps_cls)) {
            for (const char* fname : {"OpenLevel", "OpenLevelBySoftObjectPtr", "SpawnObject"}) {
                if (void* ufn = refl_.FindFunction(gps_cdo, fname, false)) {
                    void* native_fn = ReadAt<void*>(ufn, prof.ufunc_native_ptr);
                    if (IsFastUserPtr(native_fn)) {
                        push_seed(reinterpret_cast<uintptr_t>(native_fn), 0);
                    }
                }
            }
        }
    }

    struct CallEdge {
        uintptr_t site_addr = 0;
        uintptr_t callee = 0;
        bool preceded_by_zero_ecx = false;
        bool preceded_by_zero_r9 = false;
    };
    struct ScannedFuncInfo {
        uintptr_t begin = 0;
        uintptr_t end = 0;
        std::vector<CallEdge> calls;
        bool has_double_slash = false;
        bool has_dot_str = false;
        bool has_none_str = false;
        bool has_create_pkg_msg = false;
        bool has_load_pkg_msg = false;
        bool has_static_load_internal_msg = false;
        bool inspects_rdx_wide = false;
    };
    std::unordered_map<uintptr_t, ScannedFuncInfo> scanned;
    scanned.reserve(512);

    constexpr int kMaxDepth = 12;
    constexpr size_t kMaxFuncs = 1024u;
    constexpr size_t kMaxScanBytes = 16384u;

    auto verify_realloc_candidate = [&](uintptr_t fn_addr) -> bool {
        auto cand = reinterpret_cast<UeMemoryReallocFn>(fn_addr);
        bool ok_live = false;
        InvokeWithSeh([&]() {
            void* p1 = cand(nullptr, 64u, 16u);
            if (!IsFastUserPtr(p1)) return;
            std::memset(p1, 0x5A, 64u);
            void* p2 = cand(p1, 128u, 16u);
            if (!IsFastUserPtr(p2)) return;
            const auto* bytes = static_cast<const uint8_t*>(p2);
            bool match = true;
            for (size_t i = 0; i < 64u; ++i) {
                if (bytes[i] != 0x5Au) { match = false; break; }
            }
            void* p3 = cand(p2, 0u, 16u);
            if (match && p3 == nullptr) ok_live = true;
        });
        return ok_live;
    };

    size_t funcs_processed = 0;
    while (!queue.empty() && funcs_processed < kMaxFuncs) {
        const auto [fn_addr, depth] = queue.front();
        queue.pop_front();
        ++funcs_processed;

        uintptr_t fn_begin = fn_addr;
        uintptr_t fn_end = 0;
        const bool has_pdata = LookupPeRuntimeFunctionRange(mod_base, img_size, fn_addr, fn_begin, fn_end);
        const size_t scan_limit = has_pdata
                                      ? std::min<size_t>(fn_end - fn_begin, kMaxScanBytes)
                                      : 320u;
        if (scan_limit < 4u) continue;
        if (!IsExecutableInModuleLocal(fn_begin, mod_base, mod_end)) continue;

        ScannedFuncInfo finfo;
        finfo.begin = fn_begin;
        finfo.end = fn_begin + scan_limit;

        bool saw_rdx_write = false;
        bool saw_r8_write = false;
        bool saw_r9_write = false;
        bool saw_r8_to_r9 = false;
        bool saw_rdx_to_r8 = false;
        bool saw_rcx_to_rdx = false;
        bool saw_gmalloc_null_test = false;
        bool saw_gmalloc_ptr = false;
        void** gmalloc_vtable = nullptr;
        uint32_t vtable_call_disp = 0;
        uintptr_t last_zero_ecx_addr = 0;
        uintptr_t last_zero_r9_addr = 0;
        size_t off = 0;
        while (off < scan_limit) {
            const uintptr_t cur_ip = fn_begin + off;
            const size_t rem = scan_limit - off;
            const size_t peek = std::min<size_t>(rem, 16u);
            if (!IsReadableMemRangeLocal(reinterpret_cast<const void*>(cur_ip), peek)) break;
            const auto* code = reinterpret_cast<const uint8_t*>(cur_ip);
            const X64InsnInfo insn = DecodeX64Insn(code, peek, cur_ip);
            if (insn.length == 0 || off + insn.length > scan_limit) break;

            if (!has_pdata && insn.is_int3_or_ud2) break;

            // Detect xor ecx,ecx (33 C9 / 31 C9) and xor r9d,r9d (45 33 C9 / 45 31 C9) before LoadPackage(NULL, ..., nullptr, ...)
            if (insn.length == 2u && (code[0] == 0x33u || code[0] == 0x31u) && code[1] == 0xC9u) {
                last_zero_ecx_addr = cur_ip;
            } else if (insn.length == 3u && code[0] == 0x45u && (code[1] == 0x33u || code[1] == 0x31u) && code[2] == 0xC9u) {
                last_zero_r9_addr = cur_ip;
            }
            // Detect 16-bit character inspect on rdx (e.g. cmp word ptr [rdx], 0 -> 66 83 3A 00 or movzx reg, word ptr [rdx] -> 0F B7 ..)
            if (off < 128u && insn.length >= 3u) {
                if ((code[0] == 0x66u && code[1] == 0x83u && (code[2] & 0xC7u) == 0x02u) ||
                    (code[0] == 0x0Fu && code[1] == 0xB7u && (code[2] & 0xC7u) == 0x02u) ||
                    ((code[0] & 0xF0u) == 0x40u && insn.length >= 4u && code[1] == 0x0Fu && code[2] == 0xB7u &&
                     (code[3] & 0xC7u) == 0x02u)) {
                    finfo.inspects_rdx_wide = true;
                }
            }

            if (insn.has_rip_rel && insn.target_addr >= mod_base && insn.target_addr < mod_end) {
                // String literal checks for CreatePackage / LoadPackage
                if (!found_create_pkg) {
                    if (!finfo.has_double_slash && MatchWideStringExactAt(insn.target_addr, L"//")) {
                        finfo.has_double_slash = true;
                    } else if (!finfo.has_dot_str && MatchWideStringExactAt(insn.target_addr, L".")) {
                        finfo.has_dot_str = true;
                    } else if (!finfo.has_none_str && MatchWideStringExactAt(insn.target_addr, L"None")) {
                        finfo.has_none_str = true;
                    } else if (!finfo.has_create_pkg_msg &&
                               MatchWideSubstringAt(insn.target_addr, L"Attempted to create a package")) {
                        finfo.has_create_pkg_msg = true;
                    }
                }
                if (!found_load_pkg && !finfo.has_load_pkg_msg) {
                    if (MatchWideSubstringAt(insn.target_addr, L"LoadPackage can't find package") ||
                        MatchWideSubstringAt(insn.target_addr, L"Empty name passed to LoadPackage")) {
                        finfo.has_load_pkg_msg = true;
                    }
                }
                if (!found_static_load_internal && !finfo.has_static_load_internal_msg) {
                    if (MatchWideSubstringAt(insn.target_addr, L"Return an object still needing load from StaticLoadObjectInternal")) {
                        finfo.has_static_load_internal_msg = true;
                    }
                }
                // GMalloc pointer check for tiny FMemory::Realloc / ReallocExternal candidates
                if (!found_realloc && scan_limit <= 220u && !saw_gmalloc_ptr &&
                    (insn.target_addr & 7u) == 0 &&
                    IsReadableMemRangeLocal(reinterpret_cast<const void*>(insn.target_addr), 8u)) {
                    void* gptr = nullptr;
                    if (SafeReadPtrRaw(reinterpret_cast<const void*>(insn.target_addr), gptr) &&
                        IsFastUserPtr(gptr)) {
                        const uintptr_t ga = reinterpret_cast<uintptr_t>(gptr);
                        if ((ga < mod_base || ga >= mod_end) && IsReadableMemRangeLocal(gptr, 8u)) {
                            void* vt = nullptr;
                            if (SafeReadPtrRaw(gptr, vt) && IsFastUserPtr(vt)) {
                                const uintptr_t vta = reinterpret_cast<uintptr_t>(vt);
                                if (vta >= mod_base && vta < mod_end && IsReadableMemRangeLocal(vt, 0x48u)) {
                                    saw_gmalloc_ptr = true;
                                    gmalloc_vtable = static_cast<void**>(vt);
                                }
                            }
                        }
                    }
                }
            }

            if (!found_realloc && scan_limit <= 220u) {
                AnalyzeMallocArgShiftLocal(
                    code, insn.length,
                    saw_rdx_write, saw_r8_write, saw_r9_write,
                    saw_r8_to_r9, saw_rdx_to_r8, saw_rcx_to_rdx,
                    saw_gmalloc_null_test);
                uint32_t disp = 0;
                if (vtable_call_disp == 0 && InstructionIsIndirectVTableBranch(code, insn.length, disp) &&
                    disp >= 0x18u && disp <= 0x38u) {
                    vtable_call_disp = disp;
                }
            }

            if (insn.is_call_rel32 || (insn.is_jmp_rel32 && (insn.target_addr < fn_begin || insn.target_addr >= fn_begin + scan_limit))) {
                const uintptr_t tgt = insn.target_addr;
                if (tgt >= mod_base && tgt < mod_end && IsExecutableInModuleLocal(tgt, mod_base, mod_end)) {
                    const bool z_ecx = (last_zero_ecx_addr != 0 && cur_ip - last_zero_ecx_addr <= 64u);
                    const bool z_r9 = (last_zero_r9_addr != 0 && cur_ip - last_zero_r9_addr <= 64u);
                    uintptr_t tgt_begin = tgt;
                    uintptr_t tgt_end = 0;
                    if (LookupPeRuntimeFunctionRange(mod_base, img_size, tgt, tgt_begin, tgt_end)) {
                        // Only accept jumps/calls targeting a function entry point
                        if (tgt == tgt_begin) {
                            finfo.calls.push_back({cur_ip, tgt_begin, z_ecx, z_r9});
                            if (depth < kMaxDepth && visited.insert(tgt_begin).second) {
                                queue.emplace_back(tgt_begin, depth + 1);
                            }
                        }
                    } else {
                        finfo.calls.push_back({cur_ip, tgt, z_ecx, z_r9});
                        if (depth < kMaxDepth && visited.insert(tgt).second) {
                            queue.emplace_back(tgt, depth + 1);
                        }
                    }
                }
            }

            off += insn.length;
            if (!has_pdata && insn.is_ret && off >= 16u) break;
        }

        if (!found_create_pkg && finfo.has_double_slash &&
            (finfo.has_create_pkg_msg || (finfo.has_dot_str && finfo.has_none_str))) {
            found_create_pkg = fn_begin;
        }
        if (!found_load_pkg && finfo.has_load_pkg_msg) {
            found_load_pkg = fn_begin;
        }
        if (!found_static_load_internal && finfo.has_static_load_internal_msg) {
            found_static_load_internal = fn_begin;
        }
        const bool realloc_shift_ok =
            (saw_r8_to_r9 && (saw_rdx_to_r8 || saw_rcx_to_rdx)) ||
            (saw_gmalloc_null_test && saw_r9_write && saw_r8_write && saw_rdx_write);
        if (!found_realloc && saw_gmalloc_ptr && realloc_shift_ok &&
            vtable_call_disp >= 0x18u && vtable_call_disp <= 0x38u &&
            finfo.calls.size() <= 2u && gmalloc_vtable) {
            void* slot_fn = nullptr;
            if (SafeReadPtrRaw(&gmalloc_vtable[vtable_call_disp / 8u], slot_fn) &&
                IsExecutableInModuleLocal(reinterpret_cast<uintptr_t>(slot_fn), mod_base, mod_end)) {
                if (verify_realloc_candidate(fn_begin)) {
                    found_realloc = fn_begin;
                }
            }
        }

        scanned.emplace(fn_begin, std::move(finfo));
        if (found_create_pkg && found_load_pkg && found_realloc) break;
    }

    // Pure Shipping fallback for LoadPackage (when UE_LOG Warning strings are compiled out):
    // 1) Dual-Intersection: in UE 5.4 UObjectGlobals.cpp:1246 & :1378, LoadPackage(NULL, ...) is uniquely
    //    called by BOTH StaticLoadObjectInternal AND ResolveName (which is mutually recursive with CreatePackage)
    //    with zeroed InOuter/r9 (`xor ecx,ecx` / `xor r9d,r9d`)!
    // 2) Single-Site fallback: inside ResolveName, the call immediately preceding `call CreatePackage`.
    uintptr_t found_resolve_name = 0;
    if (found_create_pkg && !found_load_pkg) {
        const auto cpit = scanned.find(found_create_pkg);
        std::unordered_set<uintptr_t> create_pkg_callees;
        if (cpit != scanned.end()) {
            for (const auto& e : cpit->second.calls) create_pkg_callees.insert(e.callee);
        }
        std::unordered_set<uintptr_t> sloi_zero_ecx_callees;
        std::unordered_set<uintptr_t> sloi_all_callees;
        if (found_static_load_internal) {
            if (auto sit = scanned.find(found_static_load_internal); sit != scanned.end()) {
                for (const auto& e : sit->second.calls) {
                    sloi_all_callees.insert(e.callee);
                    if (e.preceded_by_zero_ecx || e.preceded_by_zero_r9) sloi_zero_ecx_callees.insert(e.callee);
                }
            }
        }
        for (const auto& [fn_addr, fi] : scanned) {
            if (fn_addr == found_create_pkg) continue;
            const bool is_mutual_resolve_name = (create_pkg_callees.count(fn_addr) > 0);
            for (size_t i = 0; i < fi.calls.size(); ++i) {
                if (fi.calls[i].callee != found_create_pkg) continue;
                if (is_mutual_resolve_name) found_resolve_name = fn_addr;
                // Prefer dual-intersection callee (called by BOTH ResolveName right before CreatePackage AND StaticLoadObjectInternal with NULL InOuter!)
                uintptr_t best_cand = 0;
                int best_score = -1;
                for (size_t j = i; j > 0; --j) {
                    const auto& prev = fi.calls[j - 1u];
                    if (fi.calls[i].site_addr - prev.site_addr > 384u) break;
                    if (prev.callee == found_create_pkg || prev.callee == fn_addr || prev.callee == found_realloc) continue;
                    const auto pit = scanned.find(prev.callee);
                    if (pit == scanned.end()) continue;
                    const size_t psz = pit->second.end - pit->second.begin;
                    if (psz < 64u) continue;
                    int score = 0;
                    if (pit->second.has_load_pkg_msg) score += 100;
                    if (is_mutual_resolve_name) score += 10;
                    if (j == i) score += 10; // Immediately precedes `call CreatePackage` (after StaticFindObjectFast!)
                    if (sloi_zero_ecx_callees.count(prev.callee) > 0) score += 45;
                    else if (sloi_all_callees.count(prev.callee) > 0) score += 15;
                    if (prev.preceded_by_zero_ecx) score += 25;
                    if (prev.preceded_by_zero_r9) score += 15;
                    if (pit->second.inspects_rdx_wide) score += 15;
                    if (score > best_score && score >= 25) {
                        best_score = score;
                        best_cand = prev.callee;
                    }
                }
                if (best_cand != 0) {
                    found_load_pkg = best_cand;
                    break;
                }
            }
            if (found_load_pkg) break;
        }
    }

    if (found_create_pkg && !syms.create_package) {
        syms.create_package = reinterpret_cast<UeCreatePackageFn>(found_create_pkg);
    }
    if (found_load_pkg && !syms.load_package) {
        syms.load_package = reinterpret_cast<UeLoadPackageFn>(found_load_pkg);
    }
    if (found_realloc && !syms.fmemory_realloc) {
        syms.fmemory_realloc = reinterpret_cast<UeMemoryReallocFn>(found_realloc);
    }

    SpfLogger::Instance().Log(
        LogLevel::Info, "NIAGARA",
        "Auto-discovery (rdata_strs=%zu dec_text=%zuKB bfs=%zu): CreatePackage=+0x%llX LoadPackage=+0x%llX FMemory::Realloc=+0x%llX (SLOI=+0x%llX ResolveName=+0x%llX)",
        rdata_str_hits, decrypted_text_kb, scanned.size(),
        syms.create_package ? static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(syms.create_package) - mod_base) : 0ULL,
        syms.load_package ? static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(syms.load_package) - mod_base) : 0ULL,
        syms.fmemory_realloc ? static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(syms.fmemory_realloc) - mod_base) : 0ULL,
        found_static_load_internal ? static_cast<unsigned long long>(found_static_load_internal - mod_base) : 0ULL,
        found_resolve_name ? static_cast<unsigned long long>(found_resolve_name - mod_base) : 0ULL);
}

void* SpfUe54LiveBridge::CreateAndConfigureNiagaraMid(
    void* owner_actor,
    void* fallback_parent_mat,
    const AttachmentDecl& decl) {
    const auto& ov = decl.niagara_override;
    void* parent_mat = nullptr;
    if (!ov.mat_parent_path.empty()) {
        parent_mat = ResolveObjectByPath(ov.mat_parent_path, false);
        if (!parent_mat) {
            SpfLogger::Instance().Log(
                LogLevel::Warn, "NIAGARA",
                "Attach '%s': failed to resolve niagara.mat.parent '%s', falling back to template material",
                decl.id.c_str(), ov.mat_parent_path.c_str());
        }
    }
    if (!parent_mat) parent_mat = fallback_parent_mat;
    if (!parent_mat || !refl_.IsObjectAlive(parent_mat)) return nullptr;

    void* kml_cdo = FindKismetMaterialLibraryCdo();
    if (!kml_cdo || !refl_.IsObjectAlive(kml_cdo)) return nullptr;

    // Warm parameter FNames from parent material chain (avoids slow linear GNames scan!).
    {
        std::string dummy_p, dummy_b;
        std::vector<UeMaterialScalarParam> dsc;
        std::vector<UeMaterialVectorParam> dvc;
        std::vector<UeMaterialTextureParam> dtc;
        CollectMaterialInstanceParamsChain(parent_mat, dummy_p, dummy_b, &dsc, &dvc, &dtc, nullptr);
    }

    void* world_ctx = (owner_actor && refl_.IsObjectAlive(owner_actor)) ? owner_actor : ResolveLiveWorldFast();
    void* new_mid = nullptr;
    const UeFName none_fn{};
    InvokeReflectedFunction(
        kml_cdo, "CreateDynamicMaterialInstance",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"WorldContextObject"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, world_ctx);
                } else if (ParamNameMatches(p.name, {"Parent"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, parent_mat);
                } else if (ParamNameMatches(p.name, {"OptionalName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &none_fn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"CreationFlags"})) {
                    // EMIDCreationFlags::Transient (1): guarantees MID Outer = GetTransientPackage() (never a UWorld!).
                    Ue54ReflectionReader::WriteIntParam(buf, p, 1);
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    new_mid = Ue54ReflectionReader::ReadPtrParam(buf, p);
                    break;
                }
            }
        });
    if (!new_mid || !refl_.IsObjectAlive(new_mid)) {
        SpfLogger::Instance().Log(
            LogLevel::Warn, "NIAGARA",
            "Attach '%s': UKismetMaterialLibrary::CreateDynamicMaterialInstance returned null for parent=%s",
            decl.id.c_str(), refl_.GetObjectName(parent_mat).c_str());
        return nullptr;
    }

    // Apply texture parameter overrides (niagara.mat.tex.<Param>)
    for (const auto& [param_name, tex_path] : ov.mat_textures) {
        void* tex_obj = ResolveObjectByPath(tex_path, false);
        if (!tex_obj || !refl_.IsObjectAlive(tex_obj)) {
            SpfLogger::Instance().Log(
                LogLevel::Warn, "NIAGARA",
                "Attach '%s': failed to resolve niagara.mat.tex.%s='%s'",
                decl.id.c_str(), param_name.c_str(), tex_path.c_str());
            continue;
        }
        const UeFName pn = refl_.MakeFName(param_name);
        if (pn.IsNone()) {
            SpfLogger::Instance().Log(
                LogLevel::Warn, "NIAGARA",
                "Attach '%s': material texture parameter FName '%s' not found in GNames",
                decl.id.c_str(), param_name.c_str());
            continue;
        }
        InvokeReflectedFunction(
            new_mid, "SetTextureParameterValue",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"ParameterName"})) {
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
                    } else if (ParamNameMatches(p.name, {"Value"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, tex_obj);
                    }
                }
            });
    }

    return new_mid;
}

SpfUe54LiveBridge::ResolvedNiagaraTemplate SpfUe54LiveBridge::ResolveOrBuildNiagaraTemplate(
    void* owner_actor,
    const std::string& mod_id,
    const AttachmentDecl& decl) {
    ResolvedNiagaraTemplate result;
    const auto& ov = decl.niagara_override;
    if (!ov.HasAnyOverride()) {
        result.system = ResolveObjectByPath(decl.niagara_path, false);
        return result;
    }

    const std::string cache_key = BuildNiagaraTemplateCacheKey(mod_id, decl);
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = niagara_template_cache_.find(cache_key); it != niagara_template_cache_.end()) {
            void* cached_sys = refl_.ResolveWeak(it->second.sys_weak);
            void* cached_mid = it->second.mid_weak.IsSet() ? refl_.ResolveWeak(it->second.mid_weak) : nullptr;
            const bool mid_ok = !it->second.mid_weak.IsSet() || cached_mid != nullptr;
            if (cached_sys && mid_ok) {
                it->second.last_use_seq = ++niagara_template_lru_seq_;
                result.system = cached_sys;
                result.mid = cached_mid;
                result.fallback_mat_param = it->second.fallback_mat_param;
                return result;
            }
            RestoreAndUnpinNiagaraTemplateLocked(it->second);
            niagara_template_cache_.erase(it);
        }
    }

    // Load original official NiagaraSystem first (also triggers LoadAsset_Blocking decryption on packed builds!)
    void* orig_sys = ResolveObjectByPath(decl.niagara_path, false);
    if (!orig_sys || !refl_.IsObjectAlive(orig_sys)) return result;

    TryAutoDiscoverNiagaraCoreSymbols();

    const auto& prof = refl_.Profile();
    const auto& syms = refl_.Symbols();

    struct EmitterTarget {
        void* emitter = nullptr;
        uint8_t* version_data = nullptr;
        const void* vd_struct = nullptr;
        UeTArray<void*>* renderer_arr = nullptr;
        uint8_t version_guid[16]{};
        bool has_version_guid = false;
    };

    auto collect_emitters = [&](void* ns_sys) -> std::vector<EmitterTarget> {
        std::vector<EmitterTarget> targets;
        if (!ns_sys || !refl_.IsObjectAlive(ns_sys)) return targets;
        void* sys_cls = refl_.GetObjectClass(ns_sys);
        if (!IsFastUserPtr(sys_cls)) return targets;

        uint32_t eh_off = 0;
        const void* eh_field = refl_.FindPropertyField(sys_cls, "EmitterHandles", eh_off, nullptr, true);
        if (!eh_field) return targets;
        const void* eh_inner = refl_.GetArrayPropertyInner(eh_field);
        const void* eh_struct = eh_inner ? refl_.GetStructPropertyStruct(eh_inner) : nullptr;
        const int32_t eh_esz = eh_inner ? ReadAt<int32_t>(eh_inner, prof.fprop_element_size) : 0;
        if (!eh_struct || eh_esz <= 0 || eh_esz > 1024) return targets;

        uint32_t vi_off = UINT32_MAX;
        uint32_t vi_em_off = UINT32_MAX;
        uint32_t vi_ver_off = UINT32_MAX;
        uint32_t legacy_inst_off = UINT32_MAX;
        if (const void* vi_field = refl_.FindPropertyField(eh_struct, "VersionedInstance", vi_off, nullptr, true)) {
            if (const void* vi_struct = refl_.GetStructPropertyStruct(vi_field)) {
                uint32_t tmp = 0;
                if (refl_.FindPropertyOffset(vi_struct, "Emitter", tmp, nullptr, true)) vi_em_off = tmp;
                if (refl_.FindPropertyOffset(vi_struct, "Version", tmp, nullptr, true)) vi_ver_off = tmp;
            }
        }
        if (vi_em_off == UINT32_MAX) {
            uint32_t tmp = 0;
            if (refl_.FindPropertyOffset(eh_struct, "Instance", tmp, nullptr, true) ||
                refl_.FindPropertyOffset(eh_struct, "Instance_DEPRECATED", tmp, nullptr, true)) {
                legacy_inst_off = tmp;
            }
        }

        const auto eh_arr = ReadAt<UeTArray<uint8_t>>(ns_sys, eh_off);
        if (!IsFastUserPtr(eh_arr.data) || eh_arr.num <= 0 || eh_arr.num > 128 || eh_arr.num > eh_arr.max) {
            return targets;
        }

        for (int32_t i = 0; i < eh_arr.num; ++i) {
            if (ov.emitter_index >= 0 && i != ov.emitter_index) continue;
            const uint8_t* hptr = eh_arr.data + static_cast<size_t>(i) * static_cast<size_t>(eh_esz);
            void* em_obj = nullptr;
            uint8_t ver_guid[16]{};
            bool has_guid = false;
            if (vi_off != UINT32_MAX && vi_em_off != UINT32_MAX) {
                em_obj = ReadAt<void*>(hptr + vi_off, vi_em_off);
                if (vi_ver_off != UINT32_MAX) {
                    std::memcpy(ver_guid, hptr + vi_off + vi_ver_off, 16u);
                    has_guid = true;
                }
            } else if (legacy_inst_off != UINT32_MAX) {
                em_obj = ReadAt<void*>(hptr, legacy_inst_off);
            }
            if (!IsFastUserPtr(em_obj) || !refl_.IsObjectAlive(em_obj)) continue;

            void* em_cls = refl_.GetObjectClass(em_obj);
            if (!IsFastUserPtr(em_cls)) continue;
            uint32_t vd_off = 0;
            if (const void* vd_field = refl_.FindPropertyField(em_cls, "VersionData", vd_off, nullptr, true)) {
                const void* vd_inner = refl_.GetArrayPropertyInner(vd_field);
                const void* vd_struct = vd_inner ? refl_.GetStructPropertyStruct(vd_inner) : nullptr;
                const int32_t vd_esz = vd_inner ? ReadAt<int32_t>(vd_inner, prof.fprop_element_size) : 0;
                uint32_t rp_off = 0;
                if (vd_struct && vd_esz > 0 && vd_esz <= 16384 &&
                    refl_.FindPropertyOffset(vd_struct, "RendererProperties", rp_off, nullptr, true)) {
                    uint32_t vd_ver_off = UINT32_MAX;
                    uint32_t vd_vguid_off = UINT32_MAX;
                    if (const void* vf = refl_.FindPropertyField(vd_struct, "Version", vd_ver_off, nullptr, true)) {
                        if (const void* vst = refl_.GetStructPropertyStruct(vf)) {
                            uint32_t tmp = 0;
                            if (refl_.FindPropertyOffset(vst, "VersionGuid", tmp, nullptr, true)) vd_vguid_off = tmp;
                        }
                    }
                    auto vd_arr = ReadAt<UeTArray<uint8_t>>(em_obj, vd_off);
                    if (IsFastUserPtr(vd_arr.data) && vd_arr.num > 0 && vd_arr.num <= 64 && vd_arr.num <= vd_arr.max) {
                        int32_t chosen = 0;
                        if (has_guid && vd_ver_off != UINT32_MAX && vd_vguid_off != UINT32_MAX) {
                            for (int32_t vi = 0; vi < vd_arr.num; ++vi) {
                                const uint8_t* vdp = vd_arr.data + static_cast<size_t>(vi) * static_cast<size_t>(vd_esz);
                                if (std::memcmp(vdp + vd_ver_off + vd_vguid_off, ver_guid, 16u) == 0) {
                                    chosen = vi;
                                    break;
                                }
                            }
                        }
                        uint8_t* chosen_vd = vd_arr.data + static_cast<size_t>(chosen) * static_cast<size_t>(vd_esz);
                        EmitterTarget et;
                        et.emitter = em_obj;
                        et.version_data = chosen_vd;
                        et.vd_struct = vd_struct;
                        et.renderer_arr = reinterpret_cast<UeTArray<void*>*>(chosen_vd + rp_off);
                        if (has_guid) {
                            std::memcpy(et.version_guid, ver_guid, 16u);
                            et.has_version_guid = true;
                        }
                        targets.push_back(et);
                    }
                }
            }
        }
        return targets;
    };

    auto write_vec2_prop = [&](void* obj, const char* prop_name, float x, float y) -> bool {
        uint32_t off = 0;
        int32_t esz = 0;
        if (!refl_.FindPropertyOffset(obj, prop_name, off, &esz, false)) return false;
        if (esz >= 16) {
            const double v[2] = {static_cast<double>(x), static_cast<double>(y)};
            std::memcpy(static_cast<uint8_t*>(obj) + off, v, sizeof(v));
            return true;
        }
        if (esz >= 8) {
            const float v[2] = {x, y};
            std::memcpy(static_cast<uint8_t*>(obj) + off, v, sizeof(v));
            return true;
        }
        return false;
    };

    auto write_bool_prop = [&](void* obj, const char* prop_name, bool val) -> bool {
        uint32_t off = 0;
        const void* fld = refl_.FindPropertyField(obj, prop_name, off, nullptr, false);
        if (!fld) return false;
        const BoolBitSpec bs = ExtractBoolBitSpec(refl_, fld);
        WriteBoolBitSpec(obj, off, bs, val);
        return true;
    };

    auto extract_fallback_mat_from_targets = [&](const std::vector<EmitterTarget>& targets) -> void* {
        for (const auto& et : targets) {
            if (!et.renderer_arr || !IsFastUserPtr(et.renderer_arr->data)) continue;
            const int32_t n = std::min<int32_t>(et.renderer_arr->num, 64);
            for (int32_t r = 0; r < n; ++r) {
                void* rp = et.renderer_arr->data[r];
                if (!IsFastUserPtr(rp) || !refl_.IsObjectAlive(rp)) continue;
                uint32_t mat_off = 0;
                if (refl_.FindPropertyOffset(rp, "Material", mat_off, nullptr, false)) {
                    void* m = ReadAt<void*>(rp, mat_off);
                    if (IsFastUserPtr(m) && refl_.IsObjectAlive(m)) return m;
                }
            }
        }
        return nullptr;
    };

    // ========================================================================
    // Scheme 1 (Primary): Independent Package Load via CreatePackage + LoadPackage
    // Preserves 100% of cooked Shipping GPU Compute ShaderMaps while isolating all edits!
    // ========================================================================
    if (ov.clone && syms.create_package && syms.load_package) {
        std::string official_pkg_path = NormalizeUePath(decl.niagara_path);
        if (const size_t dot = official_pkg_path.find('.'); dot != std::string::npos) {
            official_pkg_path.resize(dot);
        }
        if (official_pkg_path.empty() || official_pkg_path[0] != '/') {
            if (void* outer_pkg = refl_.GetObjectOuter(orig_sys)) {
                const std::string p = NormalizeUePath(refl_.GetFullObjectPath(outer_pkg));
                if (!p.empty() && p[0] == '/') official_pkg_path = p;
            }
        }

        uint64_t epoch = 1;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            epoch = niagara_clone_epoch_;
        }
        const uint64_t key_hash = HashNiagaraOverrideKeyFnv1a(cache_key);
        char temp_pkg_buf[128]{};
        std::snprintf(
            temp_pkg_buf, sizeof(temp_pkg_buf),
            "/Temp/SPF_NiagaraClone_%016llX_%llu",
            static_cast<unsigned long long>(key_hash),
            static_cast<unsigned long long>(epoch));
        const std::wstring temp_pkg_w = Utf8ToWideBasic(temp_pkg_buf);
        const std::wstring official_pkg_w = Utf8ToWideBasic(official_pkg_path);

        void* temp_pkg = nullptr;
        void* loaded_pkg = nullptr;
        const int32_t gobj_before = CurrentGObjectsCount();
        uint32_t exc_code = 0;
        const bool load_ok = InvokeWithSeh([&]() {
            temp_pkg = syms.create_package(temp_pkg_w.c_str());
            if (temp_pkg) {
                loaded_pkg = syms.load_package(temp_pkg, official_pkg_w.c_str(), 0u, nullptr, nullptr);
            }
        }, &exc_code);

        void* cloned_sys = nullptr;
        if (load_ok && IsFastUserPtr(loaded_pkg) && refl_.IsObjectAlive(loaded_pkg)) {
            void* orig_cls = refl_.GetObjectClass(orig_sys);
            // Fast O(1) lookup via StaticFindObject(orig_cls, loaded_pkg, orig_name, false) avoids 500k+ GUObjectArray
            // fallback scans after UE GC free-list slot recycling!
            if (syms.static_find_object && orig_cls) {
                const std::string orig_name = refl_.GetObjectName(orig_sys);
                if (!orig_name.empty()) {
                    const std::wstring orig_name_w = Utf8ToWideBasic(orig_name);
                    void* found = nullptr;
                    InvokeWithSeh([&]() {
                        found = syms.static_find_object(orig_cls, loaded_pkg, orig_name_w.c_str(), false);
                    });
                    if (IsFastUserPtr(found) && found != orig_sys && refl_.IsObjectAlive(found)) {
                        cloned_sys = found;
                    }
                }
            }
            if (!cloned_sys && syms.gobjects && prof.gobjects_chunk_size > 0) {
                const int32_t total = std::min<int32_t>(
                    ReadAt<int32_t>(syms.gobjects, prof.gobjects_num_elements), 2'000'000);
                const auto* chunks = ReadAt<const uint8_t* const*>(syms.gobjects, prof.gobjects_objects_ptr);
                const int32_t num_chunks = ReadAt<int32_t>(syms.gobjects, prof.gobjects_num_chunks);
                auto scan_range = [&](int32_t start_idx, int32_t end_idx) -> void* {
                    if (!IsFastUserPtr(chunks)) return nullptr;
                    for (int32_t idx = start_idx; idx < end_idx; ++idx) {
                        const uint32_t cidx = static_cast<uint32_t>(idx) / prof.gobjects_chunk_size;
                        if (num_chunks > 0 && cidx >= static_cast<uint32_t>(num_chunks)) break;
                        const uint8_t* chunk = chunks[cidx];
                        if (!IsFastUserPtr(chunk)) continue;
                        const uint32_t in_c = static_cast<uint32_t>(idx) % prof.gobjects_chunk_size;
                        const uint8_t* item = chunk + static_cast<size_t>(in_c) * prof.fuobject_item_size;
                        const uint32_t iflags = ReadAt<uint32_t>(item, prof.fuobject_item_flags);
                        if ((iflags & prof.garbage_flags_mask) != 0u) continue;
                        void* cand = ReadAt<void*>(item, prof.fuobject_item_object);
                        if (!IsFastUserPtr(cand) || cand == orig_sys) continue;
                        if (refl_.GetObjectOuter(cand) == loaded_pkg && refl_.GetObjectClass(cand) == orig_cls) {
                            return cand;
                        }
                    }
                    return nullptr;
                };
                const int32_t fast_start = std::clamp<int32_t>(gobj_before, 0, total);
                cloned_sys = scan_range(fast_start, total);
                if (!cloned_sys && fast_start > 0) {
                    cloned_sys = scan_range(0, fast_start);
                }
            }
        }

        if (cloned_sys && refl_.IsObjectAlive(cloned_sys)) {
            bool effect_type_cleared = false;
            int sprite_renderers_patched = 0;
            int mesh_renderers_added = 0;
            int curves_scaled = 0;
            void* created_mid = nullptr;
            uint32_t off_dump = UINT32_MAX;
            uint32_t off_req = UINT32_MAX;
            uint32_t fl_off = UINT32_MAX;
            uint8_t fl_mask = 0xFFu;
            const char* fl_src = "none";
            bool cleared_fully_loaded = false;
            bool fl_verified_reset = false;
            int post_loaded_renderers = 0;
            bool sys_post_loaded = false;

            uint32_t s1_seh_code = 0;
            const bool s1_ok = InvokeWithSeh([&]() {
            if (ov.clear_effect_type) {
                uint32_t et_off = 0;
                if (refl_.FindPropertyOffset(cloned_sys, "EffectType", et_off, nullptr, false)) {
                    WriteAt<void*>(cloned_sys, et_off, nullptr);
                    effect_type_cleared = true;
                }
            }

            const std::vector<EmitterTarget> targets = collect_emitters(cloned_sys);
            void* fallback_mat = extract_fallback_mat_from_targets(targets);
            if (ov.HasMaterialOverride()) {
                created_mid = CreateAndConfigureNiagaraMid(owner_actor, fallback_mat, decl);
            }

            // Decide whether 3D Mesh Renderer upgrade is requested & supported
            void* static_mesh_obj = nullptr;
            void* mesh_renderer_cls = nullptr;
            void* gps_cdo = nullptr;
            bool do_mesh_upgrade = false;
            if (!ov.mesh_path.empty()) {
                static_mesh_obj = ResolveObjectByPath(ov.mesh_path, false);
                mesh_renderer_cls = ResolveObjectByPath("/Script/Niagara.NiagaraMeshRendererProperties", true);
                if (!mesh_renderer_cls) {
                    mesh_renderer_cls = ResolveObjectByPath("NiagaraMeshRendererProperties", true);
                }
                gps_cdo = FindGameplayStaticsCdo();
                if (static_mesh_obj && mesh_renderer_cls && gps_cdo && syms.fmemory_realloc) {
                    do_mesh_upgrade = true;
                } else {
                    SpfLogger::Instance().Log(
                        LogLevel::Warn, "NIAGARA",
                        "Attach '%s': 3D mesh upgrade fallback to Sprite (mesh=%p cls=%p gps=%p realloc=%p)",
                        decl.id.c_str(), static_mesh_obj, mesh_renderer_cls, gps_cdo,
                        reinterpret_cast<void*>(syms.fmemory_realloc));
                }
            }

            // Helper to invalidate FNiagaraUserParameterBinding::Parameter.TypeDefHandle.RegisteredTypeIndex (-1)
            auto invalidate_user_param_binding = [&](uint8_t* elem_ptr, const void* elem_struct) {
                if (!elem_ptr || !elem_struct) return;
                uint32_t upb_off = 0;
                if (const void* upbf = refl_.FindPropertyField(elem_struct, "UserParamBinding", upb_off, nullptr, true)) {
                    if (const void* upbs = refl_.GetStructPropertyStruct(upbf)) {
                        uint32_t par_off = 0;
                        if (const void* parf = refl_.FindPropertyField(upbs, "Parameter", par_off, nullptr, true)) {
                            if (const void* pars = refl_.GetStructPropertyStruct(parf)) {
                                uint32_t tdh_off = 0;
                                if (const void* tdhf = refl_.FindPropertyField(pars, "TypeDefHandle", tdh_off, nullptr, true)) {
                                    if (const void* tdhs = refl_.GetStructPropertyStruct(tdhf)) {
                                        uint32_t rti_off = 0;
                                        int32_t rti_esz = 0;
                                        if (refl_.FindPropertyOffset(tdhs, "RegisteredTypeIndex", rti_off, &rti_esz, true) &&
                                            rti_esz == 4) {
                                            WriteAt<int32_t>(
                                                elem_ptr + upb_off + par_off + tdh_off,
                                                rti_off, -1);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            };

            // Track newly added mesh renderers + their emitter arrays so we can cleanly roll back if PostLoad fails!
            struct AddedMeshRendererRec {
                UeTArray<void*>* renderer_arr = nullptr;
                void* mesh_renderer = nullptr;
                int32_t prev_num = 0;
                std::vector<void*> disabled_sprites;
            };
            std::vector<AddedMeshRendererRec> added_mesh_recs;
            std::vector<void*> spawned_mesh_renderers;

            for (const auto& et : targets) {
                if (!et.renderer_arr || !IsFastUserPtr(et.renderer_arr->data)) continue;
                const int32_t orig_rnum = std::min<int32_t>(et.renderer_arr->num, 64);

                if (do_mesh_upgrade) {
                    void* mesh_r = nullptr;
                    InvokeReflectedFunction(
                        gps_cdo, "SpawnObject",
                        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                            for (const auto& p : ps) {
                                if (ParamNameMatches(p.name, {"ObjectClass"})) {
                                    Ue54ReflectionReader::WritePtrParam(buf, p, mesh_renderer_cls);
                                } else if (ParamNameMatches(p.name, {"Outer"})) {
                                    Ue54ReflectionReader::WritePtrParam(buf, p, et.emitter);
                                }
                            }
                        },
                        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                            for (const auto& p : ps) {
                                if (p.is_return_param) {
                                    mesh_r = Ue54ReflectionReader::ReadPtrParam(buf, p);
                                    break;
                                }
                            }
                        });

                    if (mesh_r && refl_.IsObjectAlive(mesh_r)) {
                        // Copy OuterEmitterVersion FGuid so GetEmitterData() / GetOuterEmitter() resolve properly!
                        if (et.has_version_guid) {
                            uint32_t oev_off = 0;
                            int32_t oev_esz = 0;
                            if (refl_.FindPropertyOffset(mesh_r, "OuterEmitterVersion", oev_off, &oev_esz, false) &&
                                oev_esz == 16) {
                                std::memcpy(static_cast<uint8_t*>(mesh_r) + oev_off, et.version_guid, 16u);
                            }
                        }
                        write_bool_prop(mesh_r, "bIsEnabled", true);

                        // Configure Meshes[] using UE's FMemory::Realloc with safe zero-init (never shallow-copying TArray VarData!)
                        const std::vector<float> eff_scales =
                            ov.mesh_scales.empty() ? std::vector<float>{1.0f} : ov.mesh_scales;
                        uint32_t meshes_off = 0;
                        bool meshes_configured = false;
                        if (const void* mf = refl_.FindPropertyField(mesh_r, "Meshes", meshes_off, nullptr, false)) {
                            const void* minner = refl_.GetArrayPropertyInner(mf);
                            const void* mstruct = minner ? refl_.GetStructPropertyStruct(minner) : nullptr;
                            const int32_t mesz = minner ? ReadAt<int32_t>(minner, prof.fprop_element_size) : 0;
                            uint32_t mesh_ptr_off = 0;
                            uint32_t scale_off = 0;
                            int32_t scale_esz = 0;
                            if (mstruct && mesz > 0 && mesz <= 2048 &&
                                refl_.FindPropertyOffset(mstruct, "Mesh", mesh_ptr_off, nullptr, true) &&
                                refl_.FindPropertyOffset(mstruct, "Scale", scale_off, &scale_esz, true)) {
                                auto* marr = reinterpret_cast<UeTArray<uint8_t>*>(
                                    static_cast<uint8_t*>(mesh_r) + meshes_off);
                                const bool marr_sane =
                                    (marr->num >= 0 && marr->num <= marr->max && marr->max <= 64 &&
                                     (marr->max == 0 || IsFastUserPtr(marr->data)));
                                const int32_t need = std::clamp<int32_t>(static_cast<int32_t>(eff_scales.size()), 1, 16);
                                if (marr_sane) {
                                    uint32_t ldf_off = UINT32_MAX;
                                    int32_t ldf_esz = 0;
                                    if (refl_.FindPropertyOffset(mstruct, "LODDistanceFactor", ldf_off, &ldf_esz, true) &&
                                        ldf_esz != 4) {
                                        ldf_off = UINT32_MAX;
                                    }
                                    float default_ldf = 1.0f;
                                    if (marr->num > 0 && IsFastUserPtr(marr->data) && ldf_off != UINT32_MAX) {
                                        const float cur_ldf = ReadAt<float>(marr->data, ldf_off);
                                        if (std::isfinite(cur_ldf) && cur_ldf > 0.0f) default_ldf = cur_ldf;
                                    }
                                    bool buf_ok = true;
                                    if (need > marr->max) {
                                        void* nb = nullptr;
                                        const bool rok = InvokeWithSeh([&]() {
                                            nb = syms.fmemory_realloc(
                                                marr->data,
                                                static_cast<size_t>(need) * static_cast<size_t>(mesz),
                                                16u);
                                        });
                                        if (rok && IsFastUserPtr(nb)) {
                                            marr->data = static_cast<uint8_t*>(nb);
                                            marr->max = need;
                                        } else {
                                            buf_ok = false;
                                        }
                                    }
                                    if (buf_ok && IsFastUserPtr(marr->data)) {
                                        const int32_t prev_num = marr->num;
                                        for (int32_t si = 0; si < need; ++si) {
                                            uint8_t* ep = marr->data + static_cast<size_t>(si) * static_cast<size_t>(mesz);
                                            if (si >= prev_num) {
                                                // Zero-initialize new elements so embedded TArrays (e.g. VarData) stay empty
                                                // instead of shallow-copying slot 0's heap pointers (double-free on GC)!
                                                std::memset(ep, 0, static_cast<size_t>(mesz));
                                                if (ldf_off != UINT32_MAX) {
                                                    WriteAt<float>(ep, ldf_off, default_ldf);
                                                }
                                                invalidate_user_param_binding(ep, mstruct);
                                            }
                                            WriteAt<void*>(ep, mesh_ptr_off, static_mesh_obj);
                                            const float s = eff_scales[static_cast<size_t>(si)];
                                            if (scale_esz >= 24) {
                                                const double sv[3] = {static_cast<double>(s), static_cast<double>(s), static_cast<double>(s)};
                                                std::memcpy(ep + scale_off, sv, sizeof(sv));
                                            } else if (scale_esz >= 12) {
                                                const float sv[3] = {s, s, s};
                                                std::memcpy(ep + scale_off, sv, sizeof(sv));
                                            }
                                        }
                                        marr->num = need;
                                        meshes_configured = true;
                                    }
                                }
                            }
                        }

                        // Configure OverrideMaterials[0].ExplicitMat = created_mid
                        if (meshes_configured && created_mid) {
                            uint32_t om_off = 0;
                            if (const void* omf = refl_.FindPropertyField(mesh_r, "OverrideMaterials", om_off, nullptr, false)) {
                                const void* oinner = refl_.GetArrayPropertyInner(omf);
                                const void* ostruct = oinner ? refl_.GetStructPropertyStruct(oinner) : nullptr;
                                const int32_t oesz = oinner ? ReadAt<int32_t>(oinner, prof.fprop_element_size) : 0;
                                uint32_t exp_off = 0;
                                if (ostruct && oesz > 0 && oesz <= 1024 &&
                                    refl_.FindPropertyOffset(ostruct, "ExplicitMat", exp_off, nullptr, true)) {
                                    auto* oarr = reinterpret_cast<UeTArray<uint8_t>*>(
                                        static_cast<uint8_t*>(mesh_r) + om_off);
                                    const bool oarr_sane =
                                        (oarr->num >= 0 && oarr->num <= oarr->max && oarr->max <= 64 &&
                                         (oarr->max == 0 || IsFastUserPtr(oarr->data)));
                                    bool obuf_ok = oarr_sane;
                                    if (obuf_ok && oarr->max < 1) {
                                        void* nb = nullptr;
                                        const bool rok = InvokeWithSeh([&]() {
                                            nb = syms.fmemory_realloc(oarr->data, static_cast<size_t>(oesz), 16u);
                                        });
                                        if (rok && IsFastUserPtr(nb)) {
                                            oarr->data = static_cast<uint8_t*>(nb);
                                            oarr->max = 1;
                                        } else {
                                            obuf_ok = false;
                                        }
                                    }
                                    if (obuf_ok && IsFastUserPtr(oarr->data)) {
                                        std::memset(oarr->data, 0, static_cast<size_t>(oesz));
                                        WriteAt<void*>(oarr->data, exp_off, created_mid);
                                        invalidate_user_param_binding(oarr->data, ostruct);
                                        oarr->num = 1;
                                        write_bool_prop(mesh_r, "bOverrideMaterials", true);
                                    }
                                }
                            }
                        }

                        if (meshes_configured) {
                            if (ov.has_sub_image) {
                                write_vec2_prop(mesh_r, "SubImageSize", ov.sub_image[0], ov.sub_image[1]);
                            }
                            write_bool_prop(mesh_r, "bCastShadows", ov.mesh_cast_shadows);

                            // Keep original SpriteRenderer(s) ALIVE (for SpriteRendererInfo DI shaders),
                            // sync SubImageSize and disable bIsEnabled instead of deleting!
                            AddedMeshRendererRec rec;
                            rec.renderer_arr = et.renderer_arr;
                            rec.mesh_renderer = mesh_r;
                            rec.prev_num = et.renderer_arr->num;
                            for (int32_t r = 0; r < orig_rnum; ++r) {
                                void* rp = et.renderer_arr->data[r];
                                if (!IsFastUserPtr(rp) || !refl_.IsObjectAlive(rp)) continue;
                                if (ov.has_sub_image) {
                                    write_vec2_prop(rp, "SubImageSize", ov.sub_image[0], ov.sub_image[1]);
                                }
                                write_bool_prop(rp, "bIsEnabled", false);
                                rec.disabled_sprites.push_back(rp);
                            }

                            if (AppendPointerToUeTArray(et.renderer_arr, mesh_r, syms.fmemory_realloc)) {
                                spawned_mesh_renderers.push_back(mesh_r);
                                added_mesh_recs.push_back(std::move(rec));
                                ++mesh_renderers_added;
                                continue; // This emitter upgraded to 3D Mesh successfully
                            }
                        }
                    }
                    SpfLogger::Instance().Log(
                        LogLevel::Warn, "NIAGARA",
                        "Attach '%s': failed to attach MeshRenderer on emitter=%p, falling back to Sprite override",
                        decl.id.c_str(), et.emitter);
                }

                // Sprite / existing renderer direct override (Material + SubImageSize)
                for (int32_t r = 0; r < orig_rnum; ++r) {
                    void* rp = et.renderer_arr->data[r];
                    if (!IsFastUserPtr(rp) || !refl_.IsObjectAlive(rp)) continue;
                    bool touched = false;
                    if (created_mid) {
                        uint32_t mat_off = 0;
                        if (refl_.FindPropertyOffset(rp, "Material", mat_off, nullptr, false)) {
                            WriteAt<void*>(rp, mat_off, created_mid);
                            touched = true;
                        }
                    }
                    if (ov.has_sub_image && write_vec2_prop(rp, "SubImageSize", ov.sub_image[0], ov.sub_image[1])) {
                        touched = true;
                    }
                    if (touched) ++sprite_renderers_patched;
                }
            }

            // Apply generic curve LUT scaling (niagara.curve_scale.<Name>=<float>) in-place on cloned
            // UNiagaraDataInterfaceCurveBase::ShaderLUT BEFORE PostLoad() -> CacheFromCompiledData() uploads to GPU!
            // Keep pre-scale backups so if PostLoad() fails to verify bFullyLoaded rebuild we restore cleanly!
            struct CurveScaleBackup {
                float* lut_data = nullptr;
                std::vector<float> orig_lut;
                uint8_t* keys_data = nullptr;
                int32_t keys_esz = 0;
                uint32_t kval_off = 0;
                std::vector<float> orig_keys;
            };
            std::vector<CurveScaleBackup> curve_backups;
            if (!ov.curve_scales.empty()) {
                std::vector<void*> scripts;
                std::unordered_set<void*> seen_scripts;
                auto add_script = [&](void* sc) {
                    if (IsFastUserPtr(sc) && refl_.IsObjectAlive(sc) && seen_scripts.insert(sc).second) {
                        scripts.push_back(sc);
                    }
                };
                auto add_script_from_props = [&](const uint8_t* vd_base, const void* vd_st, const char* props_name) {
                    if (!vd_base || !vd_st) return;
                    uint32_t sp_off = 0;
                    if (const void* spf = refl_.FindPropertyField(vd_st, props_name, sp_off, nullptr, true)) {
                        if (const void* sps = refl_.GetStructPropertyStruct(spf)) {
                            uint32_t sc_off = 0;
                            if (refl_.FindPropertyOffset(sps, "Script", sc_off, nullptr, true)) {
                                add_script(ReadAt<void*>(vd_base + sp_off, sc_off));
                            }
                        }
                    }
                };
                for (const auto& et : targets) {
                    if (!et.version_data || !et.vd_struct) continue;
                    add_script_from_props(et.version_data, et.vd_struct, "SpawnScriptProps");
                    add_script_from_props(et.version_data, et.vd_struct, "UpdateScriptProps");
                    add_script_from_props(et.version_data, et.vd_struct, "EmitterSpawnScriptProps");
                    add_script_from_props(et.version_data, et.vd_struct, "EmitterUpdateScriptProps");
                    uint32_t gpu_off = 0;
                    if (refl_.FindPropertyOffset(et.vd_struct, "GPUComputeScript", gpu_off, nullptr, true)) {
                        add_script(ReadAt<void*>(et.version_data, gpu_off));
                    }
                }
                for (const char* sys_sc_prop : {"SystemSpawnScript", "SystemUpdateScript"}) {
                    uint32_t off = 0;
                    if (refl_.FindPropertyOffset(cloned_sys, sys_sc_prop, off, nullptr, false)) {
                        add_script(ReadAt<void*>(cloned_sys, off));
                    }
                }

                std::unordered_set<void*> scaled_dis;
                std::vector<std::string> discovered_curve_names;
                for (void* sc : scripts) {
                    uint32_t rdi_off = 0;
                    const void* rdif = refl_.FindPropertyField(sc, "ResolvedDataInterfaces", rdi_off, nullptr, false);
                    if (!rdif) continue;
                    const void* rdi_inner = refl_.GetArrayPropertyInner(rdif);
                    const void* rdi_struct = rdi_inner ? refl_.GetStructPropertyStruct(rdi_inner) : nullptr;
                    const int32_t rdi_esz = rdi_inner ? ReadAt<int32_t>(rdi_inner, prof.fprop_element_size) : 0;
                    uint32_t di_ptr_off = 0;
                    if (!rdi_struct || rdi_esz <= 0 || rdi_esz > 1024 ||
                        !refl_.FindPropertyOffset(rdi_struct, "ResolvedDataInterface", di_ptr_off, nullptr, true)) {
                        continue;
                    }
                    uint32_t name_off = UINT32_MAX, cname_off = UINT32_MAX;
                    uint32_t rvar_off = UINT32_MAX, rvar_name_off = UINT32_MAX;
                    uint32_t pvar_off = UINT32_MAX, pvar_name_off = UINT32_MAX;
                    uint32_t tmp = 0;
                    if (refl_.FindPropertyOffset(rdi_struct, "Name", tmp, nullptr, true)) name_off = tmp;
                    if (refl_.FindPropertyOffset(rdi_struct, "CompileName", tmp, nullptr, true)) cname_off = tmp;
                    if (const void* rvf = refl_.FindPropertyField(rdi_struct, "ResolvedVariable", rvar_off, nullptr, true)) {
                        if (const void* rvs = refl_.GetStructPropertyStruct(rvf)) {
                            if (refl_.FindPropertyOffset(rvs, "Name", tmp, nullptr, true)) rvar_name_off = tmp;
                        }
                    }
                    if (const void* pvf = refl_.FindPropertyField(rdi_struct, "ParameterStoreVariable", pvar_off, nullptr, true)) {
                        if (const void* pvs = refl_.GetStructPropertyStruct(pvf)) {
                            if (refl_.FindPropertyOffset(pvs, "Name", tmp, nullptr, true)) pvar_name_off = tmp;
                        }
                    }

                    const auto rdi_arr = ReadAt<UeTArray<uint8_t>>(sc, rdi_off);
                    if (!IsFastUserPtr(rdi_arr.data) || rdi_arr.num <= 0 || rdi_arr.num > 256 || rdi_arr.num > rdi_arr.max) {
                        continue;
                    }
                    for (int32_t di_i = 0; di_i < rdi_arr.num; ++di_i) {
                        const uint8_t* ep = rdi_arr.data + static_cast<size_t>(di_i) * static_cast<size_t>(rdi_esz);
                        void* di = ReadAt<void*>(ep, di_ptr_off);
                        if (!IsFastUserPtr(di) || !refl_.IsObjectAlive(di)) continue;
                        uint32_t lut_off = 0;
                        if (!refl_.FindPropertyOffset(di, "ShaderLUT", lut_off, nullptr, false)) continue;

                        std::vector<std::string> cands;
                        auto push_cand = [&](const std::string& s) {
                            if (!s.empty() && !EqualsIgnoreCase(s, "None")) cands.push_back(s);
                        };
                        push_cand(refl_.GetObjectName(di));
                        if (name_off != UINT32_MAX) push_cand(refl_.ResolveFName(ReadAt<UeFName>(ep, name_off)));
                        if (cname_off != UINT32_MAX) push_cand(refl_.ResolveFName(ReadAt<UeFName>(ep, cname_off)));
                        if (rvar_off != UINT32_MAX && rvar_name_off != UINT32_MAX) {
                            push_cand(refl_.ResolveFName(ReadAt<UeFName>(ep + rvar_off, rvar_name_off)));
                        }
                        if (pvar_off != UINT32_MAX && pvar_name_off != UINT32_MAX) {
                            push_cand(refl_.ResolveFName(ReadAt<UeFName>(ep + pvar_off, pvar_name_off)));
                        }
                        uint32_t exp_nm_off = 0;
                        if (refl_.FindPropertyOffset(di, "ExposedName", exp_nm_off, nullptr, false)) {
                            push_cand(refl_.ResolveFName(ReadAt<UeFName>(di, exp_nm_off)));
                        }
                        if (discovered_curve_names.size() < 24u && !cands.empty()) {
                            std::string summary = cands[0];
                            if (cands.size() > 1u) summary += "(" + cands[1] + ")";
                            discovered_curve_names.push_back(std::move(summary));
                        }

                        // Compute combined multiplier for all matching niagara.curve_scale.<Name> rules
                        bool matched_any = false;
                        float total_mul = 1.0f;
                        for (const auto& [pat, mul] : ov.curve_scales) {
                            if (MatchCurveNameRule(pat, cands)) {
                                total_mul *= mul;
                                matched_any = true;
                            }
                        }
                        if (!matched_any || !scaled_dis.insert(di).second) continue;

                        const auto lut = ReadAt<UeTArray<float>>(di, lut_off);
                        CurveScaleBackup cbk;
                        int32_t lut_n = 0;
                        if (IsFastUserPtr(lut.data) && lut.num > 0 && lut.num <= 65536 && lut.num <= lut.max) {
                            cbk.lut_data = lut.data;
                            cbk.orig_lut.assign(lut.data, lut.data + lut.num);
                            for (int32_t k = 0; k < lut.num; ++k) {
                                lut.data[k] *= total_mul;
                            }
                            lut_n = lut.num;
                        }
                        // Also scale CPU FRichCurve::Keys[*].Value if present (when bUseLUT==false on CPU emitters)
                        uint32_t curve_off = 0;
                        if (const void* cf = refl_.FindPropertyField(di, "Curve", curve_off, nullptr, false)) {
                            if (const void* cs = refl_.GetStructPropertyStruct(cf)) {
                                uint32_t keys_off = 0;
                                if (const void* kf = refl_.FindPropertyField(cs, "Keys", keys_off, nullptr, true)) {
                                    const void* kinner = refl_.GetArrayPropertyInner(kf);
                                    const void* kstruct = kinner ? refl_.GetStructPropertyStruct(kinner) : nullptr;
                                    const int32_t kesz = kinner ? ReadAt<int32_t>(kinner, prof.fprop_element_size) : 0;
                                    uint32_t kval_off = 0;
                                    int32_t kval_esz = 0;
                                    if (kstruct && kesz > 0 && kesz <= 256 &&
                                        refl_.FindPropertyOffset(kstruct, "Value", kval_off, &kval_esz, true) &&
                                        kval_esz == 4) {
                                        const auto karr = ReadAt<UeTArray<uint8_t>>(static_cast<uint8_t*>(di) + curve_off, keys_off);
                                        if (IsFastUserPtr(karr.data) && karr.num > 0 && karr.num <= 4096 && karr.num <= karr.max) {
                                            cbk.keys_data = karr.data;
                                            cbk.keys_esz = kesz;
                                            cbk.kval_off = kval_off;
                                            cbk.orig_keys.reserve(static_cast<size_t>(karr.num));
                                            for (int32_t ki = 0; ki < karr.num; ++ki) {
                                                uint8_t* kp = karr.data + static_cast<size_t>(ki) * static_cast<size_t>(kesz);
                                                const float old_v = ReadAt<float>(kp, kval_off);
                                                cbk.orig_keys.push_back(old_v);
                                                WriteAt<float>(kp, kval_off, old_v * total_mul);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        if (!cbk.orig_lut.empty() || !cbk.orig_keys.empty()) {
                            curve_backups.push_back(std::move(cbk));
                        }
                        ++curves_scaled;
                        SpfLogger::Instance().Log(
                            LogLevel::Info, "NIAGARA",
                            "Scaled CurveDI [%s/%s]: %s lut_floats=%d mul=%.4f",
                            mod_id.c_str(), decl.id.c_str(),
                            cands.empty() ? "?" : cands[0].c_str(), lut_n, static_cast<double>(total_mul));
                    }
                }
                if (curves_scaled == 0) {
                    std::string avail;
                    for (size_t i = 0; i < discovered_curve_names.size(); ++i) {
                        if (i > 0) avail += ", ";
                        avail += discovered_curve_names[i];
                    }
                    SpfLogger::Instance().Log(
                        LogLevel::Warn, "NIAGARA",
                        "Attach '%s': niagara.curve_scale matched 0 curves (available=[%s])",
                        decl.id.c_str(), avail.empty() ? "none" : avail.c_str());
                }
            }

            // Rebuild internal NiagaraSystem scalability / draw-order / renderer layouts:
            // CRITICAL UE 5.4 Shipping fix: LoadPackage already set UNiagaraSystem::bFullyLoaded = true.
            // Without clearing bFullyLoaded, PostLoad() -> UpdateSystemAfterLoad() early-returns on line 1,
            // leaving UNiagaraMeshRendererProperties::RendererLayoutWith/WithoutCustomSorting empty (NULL+0x1A crash!).
            uint32_t pool_off = 0;
            int32_t pool_esz = 0;
            if (refl_.FindPropertyOffset(cloned_sys, "PoolPrimeSize", pool_off, &pool_esz, false) && pool_esz == 4) {
                WriteAt<int32_t>(cloned_sys, pool_off, 0);
            }

            {
                uint32_t tmp = 0;
                if (refl_.FindPropertyOffset(cloned_sys, "bDumpDebugEmitterInfo", tmp, nullptr, false) ||
                    refl_.FindPropertyOffset(cloned_sys, "bDumpDebugSystemInfo", tmp, nullptr, false)) {
                    off_dump = tmp;
                }
                if (refl_.FindPropertyOffset(cloned_sys, "bRequireCurrentFrameData", tmp, nullptr, false)) {
                    off_req = tmp;
                }
            }
            void* sys_cdo = ResolveClassDefaultObjectFast(refl_.GetObjectClass(cloned_sys));

            // Method 1 (Primary in live UE): Disassemble UNiagaraSystem::PostLoad() -> UpdateSystemAfterLoad()
            // to read the exact `if (bFullyLoaded) return; bFullyLoaded = true;` offset/bitmask directly!
            if (syms.module_base != 0 && syms.image_size != 0) {
                void** sys_vt = ReadAt<void**>(cloned_sys, prof.uobj_vtable);
                void* pl_fn = nullptr;
                if (IsFastUserPtr(sys_vt) && SafeReadPtrRaw(&sys_vt[prof.vtable_post_load], pl_fn) && IsFastUserPtr(pl_fn)) {
                    if (FindFullyLoadedFieldFromPostLoadCode(
                            reinterpret_cast<uintptr_t>(pl_fn),
                            syms.module_base,
                            syms.image_size,
                            cloned_sys,
                            sys_cdo,
                            off_dump,
                            off_req,
                            fl_off,
                            fl_mask)) {
                        fl_src = "disasm";
                    }
                }
            }

            // Method 2 (Property Sandwich + CDO Diff Fallback): handles stock UE 5.4.4 AND padded custom structs!
            if (fl_off == UINT32_MAX && off_dump != UINT32_MAX && off_req != UINT32_MAX && off_req > off_dump + 1u) {
                if (off_req == off_dump + 2u) {
                    const uint8_t cur_fl = ReadAt<uint8_t>(cloned_sys, off_dump + 1u);
                    if (cur_fl == 1u) {
                        fl_off = off_dump + 1u;
                        fl_mask = 0xFFu;
                        fl_src = "sandwich";
                    }
                } else if (off_req - off_dump <= 32u && sys_cdo && refl_.IsObjectAlive(sys_cdo)) {
                    uint32_t match_off = UINT32_MAX;
                    int match_cnt = 0;
                    for (uint32_t o = off_dump + 1u; o < off_req; ++o) {
                        uint8_t live_b = 0, cdo_b = 0;
                        if (SafeReadMemRaw(static_cast<const uint8_t*>(cloned_sys) + o, &live_b, 1u) &&
                            SafeReadMemRaw(static_cast<const uint8_t*>(sys_cdo) + o, &cdo_b, 1u)) {
                            if (live_b == 1u && cdo_b == 0u) {
                                match_off = o;
                                ++match_cnt;
                            }
                        }
                    }
                    if (match_cnt == 1) {
                        fl_off = match_off;
                        fl_mask = 0xFFu;
                        fl_src = "cdo_diff";
                    }
                }
            }

            if (fl_off != UINT32_MAX) {
                const uint8_t prev_b = ReadAt<uint8_t>(cloned_sys, fl_off);
                const uint8_t next_b = (fl_mask == 0xFFu) ? 0u : static_cast<uint8_t>(prev_b & ~fl_mask);
                WriteAt<uint8_t>(cloned_sys, fl_off, next_b);
                cleared_fully_loaded = true;
            }

            auto invoke_post_load_safe = [&](void* uobj) -> bool {
                if (!IsFastUserPtr(uobj) || !refl_.IsObjectAlive(uobj)) return false;
                void** vt = ReadAt<void**>(uobj, prof.uobj_vtable);
                if (!IsFastUserPtr(vt)) return false;
                void* fn = nullptr;
                if (!SafeReadPtrRaw(&vt[prof.vtable_post_load], fn) || !IsFastUserPtr(fn)) return false;
                if (syms.module_base != 0 && syms.image_size != 0 &&
                    !IsExecutableInModuleLocal(
                        reinterpret_cast<uintptr_t>(fn),
                        syms.module_base,
                        syms.module_base + syms.image_size)) {
                    return false;
                }
                using PostLoadFn = void(__fastcall*)(void*);
                return InvokeWithSeh([&]() { reinterpret_cast<PostLoadFn>(fn)(uobj); });
            };

            for (void* mr : spawned_mesh_renderers) {
                if (invoke_post_load_safe(mr)) ++post_loaded_renderers;
            }
            sys_post_loaded = invoke_post_load_safe(cloned_sys);

            // Live Post-Verification: UpdateSystemAfterLoad() MUST have flipped bFullyLoaded back from 0 -> 1!
            // If it didn't, an uncached UNiagaraMeshRendererProperties has an empty VFVariables_RT (NULL+0x1A crash!),
            // and GPU Curve LUTs were not re-uploaded, so roll back both cleanly!
            if (cleared_fully_loaded && sys_post_loaded && fl_off != UINT32_MAX) {
                const uint8_t after_b = ReadAt<uint8_t>(cloned_sys, fl_off);
                fl_verified_reset = (fl_mask == 0xFFu) ? (after_b == 1u) : ((after_b & fl_mask) != 0u);
            }
            if (!fl_verified_reset && !curve_backups.empty()) {
                for (const auto& cbk : curve_backups) {
                    if (cbk.lut_data && !cbk.orig_lut.empty()) {
                        std::memcpy(cbk.lut_data, cbk.orig_lut.data(), cbk.orig_lut.size() * sizeof(float));
                    }
                    if (cbk.keys_data && cbk.keys_esz > 0 && !cbk.orig_keys.empty()) {
                        for (size_t ki = 0; ki < cbk.orig_keys.size(); ++ki) {
                            uint8_t* kp = cbk.keys_data + ki * static_cast<size_t>(cbk.keys_esz);
                            WriteAt<float>(kp, cbk.kval_off, cbk.orig_keys[ki]);
                        }
                    }
                }
                curves_scaled = 0;
            }
            if (!fl_verified_reset && !added_mesh_recs.empty()) {
                for (auto& rec : added_mesh_recs) {
                    write_bool_prop(rec.mesh_renderer, "bIsEnabled", false);
                    if (rec.renderer_arr && rec.renderer_arr->num > rec.prev_num) {
                        rec.renderer_arr->num = rec.prev_num;
                    }
                    for (void* sr : rec.disabled_sprites) {
                        write_bool_prop(sr, "bIsEnabled", true);
                        if (created_mid) {
                            uint32_t mat_off = 0;
                            if (refl_.FindPropertyOffset(sr, "Material", mat_off, nullptr, false)) {
                                WriteAt<void*>(sr, mat_off, created_mid);
                                ++sprite_renderers_patched;
                            }
                        }
                    }
                }
                mesh_renderers_added = 0;
                SpfLogger::Instance().Log(
                    LogLevel::Warn, "NIAGARA",
                    "Attach '%s': bFullyLoaded rebuild NOT verified (src=%s off=0x%X mask=0x%02X dump=0x%X req=0x%X sys_pl=%d); rolled back MeshRenderer -> Sprite safely to prevent RenderThread crash!",
                    decl.id.c_str(), fl_src, fl_off == UINT32_MAX ? 0u : fl_off, static_cast<unsigned>(fl_mask),
                    off_dump == UINT32_MAX ? 0u : off_dump, off_req == UINT32_MAX ? 0u : off_req,
                    sys_post_loaded ? 1 : 0);
            }
            }, &s1_seh_code);

            if (!s1_ok) {
                SpfLogger::Instance().Log(
                    LogLevel::Error, "SEH",
                    "Niagara Scheme1 mutation faulted [%s/%s] (exc=0x%08X); falling back to unmodified system",
                    mod_id.c_str(), decl.id.c_str(), s1_seh_code);
                result.system = orig_sys;
                return result;
            }

            // Pin cloned package + system + MID in RootSet so they survive map transitions until F10 / shutdown!
            NiagaraTemplateCacheEntry entry;
            entry.pkg_weak = refl_.MakeWeak(loaded_pkg);
            entry.sys_weak = refl_.MakeWeak(cloned_sys);
            refl_.TryPinObjectRootSet(loaded_pkg, entry.pkg_was_root);
            refl_.TryPinObjectRootSet(cloned_sys, entry.sys_was_root);
            if (created_mid) {
                entry.mid_weak = refl_.MakeWeak(created_mid);
                refl_.TryPinObjectRootSet(created_mid, entry.mid_was_root);
            }

            {
                std::lock_guard<std::mutex> lk(cache_mu_);
                entry.last_use_seq = ++niagara_template_lru_seq_;
                niagara_template_cache_[cache_key] = std::move(entry);
                EvictLruNiagaraTemplatesIfNeededLocked(32u, cache_key);
            }

            SpfLogger::Instance().Log(
                LogLevel::Info, "NIAGARA",
                "Scheme1 Clone OK [%s/%s]: pkg=%s cloned=%p mid=%p et_clr=%d mesh_r=%d sprite_r=%d curves=%d fl=(%s:0x%X/0x%02X clr=%d ver=%d) postload=(r:%d sys:%d)",
                mod_id.c_str(), decl.id.c_str(), temp_pkg_buf, cloned_sys, created_mid,
                effect_type_cleared ? 1 : 0, mesh_renderers_added, sprite_renderers_patched,
                curves_scaled, fl_src, fl_off == UINT32_MAX ? 0u : fl_off, static_cast<unsigned>(fl_mask),
                cleared_fully_loaded ? 1 : 0, fl_verified_reset ? 1 : 0,
                post_loaded_renderers, sys_post_loaded ? 1 : 0);

            result.system = cloned_sys;
            result.mid = created_mid;
            return result;
        }

        SpfLogger::Instance().Log(
            LogLevel::Warn, "NIAGARA",
            "Scheme1 LoadPackage failed [%s/%s] (load_ok=%d exc=0x%X temp_pkg=%p loaded_pkg=%p cloned=%p); trying Scheme2 fallback",
            mod_id.c_str(), decl.id.c_str(), load_ok ? 1 : 0, exc_code, temp_pkg, loaded_pkg, cloned_sys);
    }

    // ========================================================================
    // Scheme 2 (Automatic Fallback): Bind MaterialUserParamBinding on template SpriteRenderer
    // + push dynamic MID per-instance via UNiagaraComponent::SetVariableMaterial (zero asset mutation of Material!)
    // ========================================================================
    if (ov.HasMaterialOverride()) {
        const std::vector<EmitterTarget> targets = collect_emitters(orig_sys);
        void* fallback_mat = extract_fallback_mat_from_targets(targets);
        void* created_mid = CreateAndConfigureNiagaraMid(owner_actor, fallback_mat, decl);
        if (created_mid) {
            static constexpr const char* kFallbackParamCandidates[] = {
                "User.SpfMat0",
                "User.Material",
                "OverrideMaterial",
                "Material",
            };
            std::string chosen_param;
            UeFName chosen_fn{};
            for (const char* cand : kFallbackParamCandidates) {
                const UeFName fn = refl_.MakeFName(cand);
                if (!fn.IsNone()) {
                    chosen_param = cand;
                    chosen_fn = fn;
                    break;
                }
            }
            if (!chosen_fn.IsNone()) {
                int bound_count = 0;
                std::vector<Scheme2BindingBackup> s2_backups;
                InvokeWithSeh([&]() {
                for (const auto& et : targets) {
                    if (!et.renderer_arr || !IsFastUserPtr(et.renderer_arr->data)) continue;
                    const int32_t n = std::min<int32_t>(et.renderer_arr->num, 64);
                    for (int32_t r = 0; r < n; ++r) {
                        void* rp = et.renderer_arr->data[r];
                        if (!IsFastUserPtr(rp) || !refl_.IsObjectAlive(rp)) continue;
                        uint32_t mupb_off = 0;
                        if (const void* mupbf = refl_.FindPropertyField(rp, "MaterialUserParamBinding", mupb_off, nullptr, false)) {
                            if (const void* mupbs = refl_.GetStructPropertyStruct(mupbf)) {
                                uint32_t par_off = 0;
                                if (const void* parf = refl_.FindPropertyField(mupbs, "Parameter", par_off, nullptr, true)) {
                                    if (const void* pars = refl_.GetStructPropertyStruct(parf)) {
                                        uint32_t name_off = 0;
                                        if (refl_.FindPropertyOffset(pars, "Name", name_off, nullptr, true)) {
                                            const uint32_t full_off = mupb_off + par_off + name_off;
                                            const UeFName orig_fn = ReadAt<UeFName>(rp, full_off);
                                            s2_backups.push_back({refl_.MakeWeak(rp), full_off, orig_fn});
                                            WriteAt<UeFName>(rp, full_off, chosen_fn);
                                            ++bound_count;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                });
                if (bound_count > 0) {
                    NiagaraTemplateCacheEntry entry;
                    entry.sys_weak = refl_.MakeWeak(orig_sys);
                    entry.mid_weak = refl_.MakeWeak(created_mid);
                    entry.sys_was_root = true; // Never mutate official asset's RootSet
                    refl_.TryPinObjectRootSet(created_mid, entry.mid_was_root);
                    entry.used_scheme2_fallback = true;
                    entry.fallback_mat_param = chosen_param;
                    entry.scheme2_backups = std::move(s2_backups);
                    {
                        std::lock_guard<std::mutex> lk(cache_mu_);
                        entry.last_use_seq = ++niagara_template_lru_seq_;
                        niagara_template_cache_[cache_key] = std::move(entry);
                        EvictLruNiagaraTemplatesIfNeededLocked(32u, cache_key);
                    }
                    SpfLogger::Instance().Log(
                        LogLevel::Info, "NIAGARA",
                        "Scheme2 Fallback OK [%s/%s]: bound MaterialUserParamBinding='%s' on %d renderer(s), mid=%p",
                        mod_id.c_str(), decl.id.c_str(), chosen_param.c_str(), bound_count, created_mid);
                    result.system = orig_sys;
                    result.mid = created_mid;
                    result.fallback_mat_param = chosen_param;
                    return result;
                }
            }
        }
    }

    // Safe degradation: return unmodified original system
    result.system = orig_sys;
    return result;
}

void SpfUe54LiveBridge::SetNiagaraVariableMaterialPtr(
    void* niagara_comp_obj,
    const std::string& param_name,
    void* mat_obj) {
    if (!niagara_comp_obj || param_name.empty() || !mat_obj ||
        !refl_.IsObjectAlive(niagara_comp_obj) || !refl_.IsObjectAlive(mat_obj)) {
        return;
    }
    const std::string full_name = StartsWithIgnoreCaseLocal(param_name, "User.")
                                      ? param_name
                                      : ("User." + param_name);
    UeFName vn = refl_.MakeFName(full_name);
    if (vn.IsNone()) vn = refl_.MakeFName(param_name);
    if (vn.IsNone()) return;
    InvokeReflectedFunction(
        niagara_comp_obj, "SetVariableMaterial",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InVariableName", "VariableName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &vn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"Object", "InValue", "Value", "Material"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, mat_obj);
                }
            }
        });
}

UeComponentHandle SpfUe54LiveBridge::SpawnAndAttachNiagara(
    UeComponentHandle parent_comp, const std::string& niagara_ue_path,
    const std::string& mount_bone, const std::array<float, 9>& offset) {
    AttachmentDecl tmp_decl;
    tmp_decl.id = "direct";
    tmp_decl.niagara_path = niagara_ue_path;
    tmp_decl.mount_bone = mount_bone;
    tmp_decl.offset = offset;
    const UeComponentHandle child = SpawnAndAttachNiagaraEx(parent_comp, "", tmp_decl);
    if (child != 0) {
        InvokeReflectedFunction(reinterpret_cast<void*>(child), "Activate",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"bReset"})) {
                        Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                    }
                }
            });
    }
    return child;
}

UeComponentHandle SpfUe54LiveBridge::SpawnAndAttachNiagaraEx(
    UeComponentHandle parent_comp,
    const std::string& mod_id,
    const AttachmentDecl& decl) {
    if (parent_comp == 0 || decl.niagara_path.empty()) return 0;
    void* parent_obj = reinterpret_cast<void*>(parent_comp);
    if (!refl_.IsObjectAlive(parent_obj)) return 0;

    void* owner_actor = nullptr;
    InvokeReflectedFunction(parent_obj, "GetOwner", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) { owner_actor = Ue54ReflectionReader::ReadPtrParam(buf, p); break; }
            }
        });
    if (!owner_actor) owner_actor = refl_.GetObjectOuter(parent_obj);
    if (!owner_actor || !refl_.IsObjectAlive(owner_actor)) return 0;

    const ResolvedNiagaraTemplate tpl = ResolveOrBuildNiagaraTemplate(owner_actor, mod_id, decl);
    void* ns_asset = tpl.system;
    if (!ns_asset || !refl_.IsObjectAlive(ns_asset)) return 0;

    void* nc_cls = ResolveObjectByPath("/Script/Niagara.NiagaraComponent", true);
    if (!nc_cls) return 0;

    void* child = nullptr;
    InvokeReflectedFunction(
        owner_actor, "AddComponentByClass",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"Class"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, nc_cls);
                } else if (ParamNameMatches(p.name, {"bManualAttachment", "bDeferredFinish"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                } else if (ParamNameMatches(p.name, {"RelativeTransform"})) {
                    if (p.element_size >= 96) {
                        double id_tr[12] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0};
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, id_tr, sizeof(id_tr));
                    } else if (p.element_size >= 48) {
                        float id_tr[12] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0};
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, id_tr, sizeof(id_tr));
                    }
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) { child = Ue54ReflectionReader::ReadPtrParam(buf, p); break; }
            }
        });
    if (!child || !refl_.IsObjectAlive(child)) return 0;

    if (!InvokeReflectedFunction(child, "SetAsset", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InAsset"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, ns_asset);
                } else if (ParamNameMatches(p.name, {"bResetExistingOverrideParameters"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                }
            }
        })) {
        DestroyAttachment(reinterpret_cast<UeComponentHandle>(child));
        return 0;
    }

    const UeFName sock_fn = decl.mount_bone.empty() ? UeFName{} : ResolveBoneFName(parent_obj, decl.mount_bone);
    InvokeReflectedFunction(child, "K2_AttachToComponent",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"Parent"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, parent_obj);
                } else if (ParamNameMatches(p.name, {"SocketName"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &sock_fn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"LocationRule", "RotationRule", "ScaleRule"})) {
                    Ue54ReflectionReader::WriteIntParam(buf, p, 0);
                }
            }
        });
    ApplyRelativeTransformOffset(child, decl.offset);

    if (!tpl.fallback_mat_param.empty() && tpl.mid && refl_.IsObjectAlive(tpl.mid)) {
        SetNiagaraVariableMaterialPtr(child, tpl.fallback_mat_param, tpl.mid);
    }

    // Do NOT call Activate(bReset=true) here: caller (SyncAttachments / SyncGlobalAttachmentsForComponent)
    // pushes initial User.* params, MID overrides, and initial ground-trace data FIRST, then calls SetNiagaraVisible(true)!
    // Track EVERY spawned Niagara component (including null-MID Scheme 1 clones!) so LRU eviction never unpins an in-use system!
    const UeComponentHandle child_handle = reinterpret_cast<UeComponentHandle>(child);
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (niagara_comp_usage_map_.size() >= 1024u) {
            for (auto it = niagara_comp_usage_map_.begin(); it != niagara_comp_usage_map_.end(); ) {
                if (!refl_.ResolveWeak(it->second.comp_weak)) {
                    it = niagara_comp_usage_map_.erase(it);
                } else {
                    ++it;
                }
            }
            if (niagara_comp_usage_map_.size() >= 1024u) EvictHalfMap(niagara_comp_usage_map_);
        }
        niagara_comp_usage_map_[child_handle] = {
            refl_.MakeWeak(child),
            refl_.MakeWeak(ns_asset),
            (tpl.mid && refl_.IsObjectAlive(tpl.mid)) ? refl_.MakeWeak(tpl.mid) : UeWeakObjectHandle{}};
    }
    return child_handle;
}

void SpfUe54LiveBridge::SetNiagaraVisible(UeComponentHandle niagara_comp, bool visible) {
    if (niagara_comp == 0) return;
    SetAttachmentVisible(niagara_comp, visible);
    void* obj = reinterpret_cast<void*>(niagara_comp);
    if (!refl_.IsObjectAlive(obj)) return;
    if (visible) {
        InvokeReflectedFunction(obj, "Activate", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"bReset"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                }
            }
        });
    } else {
        // Deactivate particle simulation while hidden so GPU/CPU VFX cost drops to 0!
        InvokeReflectedFunction(obj, "Deactivate", nullptr);
    }
}

void SpfUe54LiveBridge::SetNiagaraScalarParam(
    UeComponentHandle niagara_comp, const std::string& param_name, float value) {
    if (niagara_comp == 0 || param_name.empty()) return;
    void* obj = reinterpret_cast<void*>(niagara_comp);
    const std::string full_name = StartsWithIgnoreCaseLocal(param_name, "User.")
                                      ? param_name
                                      : ("User." + param_name);
    const UeFName vn = refl_.MakeFName(full_name);
    if (vn.IsNone()) return;
    InvokeReflectedFunction(obj, "SetVariableFloat", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"InVariableName", "VariableName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &vn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"InValue", "Value"})) {
                Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(value));
            }
        }
    });
}

void SpfUe54LiveBridge::SetNiagaraVectorParam(
    UeComponentHandle niagara_comp, const std::string& param_name, float x, float y, float z) {
    if (niagara_comp == 0 || param_name.empty()) return;
    void* obj = reinterpret_cast<void*>(niagara_comp);
    const std::string full_name = StartsWithIgnoreCaseLocal(param_name, "User.")
                                      ? param_name
                                      : ("User." + param_name);
    const UeFName vn = refl_.MakeFName(full_name);
    if (vn.IsNone()) return;
    InvokeReflectedFunction(obj, "SetVariableVec3", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"InVariableName", "VariableName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &vn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"InValue", "Value"})) {
                WriteUeVec3Param(buf, p, static_cast<double>(x), static_cast<double>(y), static_cast<double>(z));
            }
        }
    });
}

void SpfUe54LiveBridge::SetNiagaraColorParam(
    UeComponentHandle niagara_comp, const std::string& param_name,
    float r, float g, float b, float a) {
    if (niagara_comp == 0 || param_name.empty()) return;
    void* obj = reinterpret_cast<void*>(niagara_comp);
    const std::string full_name = StartsWithIgnoreCaseLocal(param_name, "User.")
                                      ? param_name
                                      : ("User." + param_name);
    const UeFName vn = refl_.MakeFName(full_name);
    if (vn.IsNone()) return;
    const float rgba[4] = {r, g, b, a};
    InvokeReflectedFunction(obj, "SetVariableLinearColor", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"InVariableName", "VariableName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &vn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"InValue", "Value"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, rgba, sizeof(rgba));
            }
        }
    });
}

void SpfUe54LiveBridge::SetNiagaraMaterialParam(
    UeComponentHandle niagara_comp, const std::string& param_name, const std::string& material_ue_path) {
    if (niagara_comp == 0 || param_name.empty() || material_ue_path.empty()) return;
    void* mat = ResolveObjectByPath(material_ue_path, false);
    if (!mat || !refl_.IsObjectAlive(mat)) return;
    SetNiagaraVariableMaterialPtr(reinterpret_cast<void*>(niagara_comp), param_name, mat);
}

void SpfUe54LiveBridge::SetNiagaraMidScalarParam(
    UeComponentHandle niagara_comp, const std::string& param_name, float value) {
    if (niagara_comp == 0 || param_name.empty()) return;
    void* mid = nullptr;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = niagara_comp_usage_map_.find(niagara_comp); it != niagara_comp_usage_map_.end()) {
            if (refl_.ResolveWeak(it->second.comp_weak) != reinterpret_cast<void*>(niagara_comp)) {
                niagara_comp_usage_map_.erase(it);
            } else if (it->second.mid_weak.IsSet()) {
                mid = refl_.ResolveWeak(it->second.mid_weak);
                if (!mid) it->second.mid_weak = {};
            }
        }
    }
    if (!mid || !refl_.IsObjectAlive(mid)) return;
    const UeFName pn = refl_.MakeFName(param_name);
    if (pn.IsNone()) return;
    InvokeReflectedFunction(mid, "SetScalarParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"ParameterName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"Value"})) {
                Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(value));
            }
        }
    });
}

void SpfUe54LiveBridge::SetNiagaraMidColorParam(
    UeComponentHandle niagara_comp, const std::string& param_name,
    float r, float g, float b, float a) {
    if (niagara_comp == 0 || param_name.empty()) return;
    void* mid = nullptr;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = niagara_comp_usage_map_.find(niagara_comp); it != niagara_comp_usage_map_.end()) {
            if (refl_.ResolveWeak(it->second.comp_weak) != reinterpret_cast<void*>(niagara_comp)) {
                niagara_comp_usage_map_.erase(it);
            } else if (it->second.mid_weak.IsSet()) {
                mid = refl_.ResolveWeak(it->second.mid_weak);
                if (!mid) it->second.mid_weak = {};
            }
        }
    }
    if (!mid || !refl_.IsObjectAlive(mid)) return;
    const UeFName pn = refl_.MakeFName(param_name);
    if (pn.IsNone()) return;
    const float rgba[4] = {r, g, b, a};
    InvokeReflectedFunction(mid, "SetVectorParameterValue", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"ParameterName"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &pn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"Value"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, rgba, sizeof(rgba));
            }
        }
    });
}

void SpfUe54LiveBridge::DestroyNiagara(UeComponentHandle niagara_comp) {
    if (niagara_comp != 0) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        niagara_comp_usage_map_.erase(niagara_comp);
        EvictLruNiagaraTemplatesIfNeededLocked(32u);
    }
    DestroyAttachment(niagara_comp);
}

bool SpfUe54LiveBridge::TraceNiagaraGround(
    UeComponentHandle parent_comp,
    UeComponentHandle niagara_comp,
    const std::array<float, 3>& local_offset,
    float max_dist,
    NiagaraGroundTraceResult& out_result) {
    out_result = NiagaraGroundTraceResult{};
    if (niagara_comp == 0 || !refl_.Symbols().process_event) return false;
    void* nobj = reinterpret_cast<void*>(niagara_comp);
    if (!IsFastUserPtr(nobj) || !refl_.IsObjectAlive(nobj)) return false;

    void* ksl = FindKismetSystemLibraryCdo();
    void* gps = FindGameplayStaticsCdo();
    if (!ksl || !gps) return false;

    // 1) Query UNiagaraComponent world transform in 1 ProcessEvent (K2_GetComponentToWorld -> FTransform)
    double comp_q[4] = {0.0, 0.0, 0.0, 1.0};
    double comp_pos[3] = {0.0, 0.0, 0.0};
    double comp_scale[3] = {1.0, 1.0, 1.0};
    bool got_tr = false;
    InvokeReflectedFunction(
        nobj, "K2_GetComponentToWorld", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (!p.is_return_param) continue;
                if (p.element_size >= 96) {
                    double d[12]{};
                    std::memcpy(d, static_cast<const uint8_t*>(buf) + p.offset, sizeof(d));
                    comp_q[0] = d[0]; comp_q[1] = d[1]; comp_q[2] = d[2]; comp_q[3] = d[3];
                    comp_pos[0] = d[4]; comp_pos[1] = d[5]; comp_pos[2] = d[6];
                    comp_scale[0] = d[8]; comp_scale[1] = d[9]; comp_scale[2] = d[10];
                    got_tr = true;
                } else if (p.element_size >= 48) {
                    float f[12]{};
                    std::memcpy(f, static_cast<const uint8_t*>(buf) + p.offset, sizeof(f));
                    comp_q[0] = f[0]; comp_q[1] = f[1]; comp_q[2] = f[2]; comp_q[3] = f[3];
                    comp_pos[0] = f[4]; comp_pos[1] = f[5]; comp_pos[2] = f[6];
                    comp_scale[0] = f[8]; comp_scale[1] = f[9]; comp_scale[2] = f[10];
                    got_tr = true;
                }
                break;
            }
        });
    if (!got_tr) {
        InvokeReflectedFunction(
            nobj, "K2_GetComponentLocation", nullptr,
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        ReadUeVec3Param(buf, p, comp_pos[0], comp_pos[1], comp_pos[2]);
                        got_tr = true;
                        break;
                    }
                }
            });
    }
    if (!got_tr || !std::isfinite(comp_pos[0]) || !std::isfinite(comp_pos[1]) || !std::isfinite(comp_pos[2])) {
        return false;
    }

    const double qlen2 = comp_q[0] * comp_q[0] + comp_q[1] * comp_q[1] + comp_q[2] * comp_q[2] + comp_q[3] * comp_q[3];
    if (!std::isfinite(qlen2) || qlen2 < 1e-10) {
        comp_q[0] = 0.0; comp_q[1] = 0.0; comp_q[2] = 0.0; comp_q[3] = 1.0;
    } else {
        const double inv_q = 1.0 / std::sqrt(qlen2);
        for (int i = 0; i < 4; ++i) comp_q[i] *= inv_q;
    }
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(comp_scale[i]) || std::fabs(comp_scale[i]) < 1e-4 || std::fabs(comp_scale[i]) > 100.0) {
            comp_scale[i] = 1.0;
        }
    }

    // Rotate local_offset into world space via component quaternion so trace follows character 360-deg facing.
    const double sx = static_cast<double>(local_offset[0]) * comp_scale[0];
    const double sy = static_cast<double>(local_offset[1]) * comp_scale[1];
    const double sz = static_cast<double>(local_offset[2]) * comp_scale[2];
    const double tx = 2.0 * (comp_q[1] * sz - comp_q[2] * sy);
    const double ty = 2.0 * (comp_q[2] * sx - comp_q[0] * sz);
    const double tz = 2.0 * (comp_q[0] * sy - comp_q[1] * sx);
    const double off_wx = sx + comp_q[3] * tx + (comp_q[1] * tz - comp_q[2] * ty);
    const double off_wy = sy + comp_q[3] * ty + (comp_q[2] * tx - comp_q[0] * tz);
    const double off_wz = sz + comp_q[3] * tz + (comp_q[0] * ty - comp_q[1] * tx);

    const double dist = std::clamp(static_cast<double>(max_dist), 10.0, 5000.0);
    const double start_x = comp_pos[0] + off_wx;
    const double start_y = comp_pos[1] + off_wy;
    const double start_z = comp_pos[2] + off_wz;
    const double end_x = start_x;
    const double end_y = start_y;
    const double end_z = start_z - dist;

    // 2) Resolve owning character Actor as WorldContextObject so bIgnoreSelf=true ignores the entire character!
    // Fast-path: USceneComponent's Outer is its owning AActor; avoid a redundant ProcessEvent("GetOwner") when
    // Outer already reflects RootComponent (an AActor property), falling back to GetOwner only otherwise.
    auto query_owner = [&](void* comp_ptr) -> void* {
        if (!IsFastUserPtr(comp_ptr) || !refl_.IsObjectAlive(comp_ptr)) return nullptr;
        void* outer = refl_.GetObjectOuter(comp_ptr);
        if (IsFastUserPtr(outer) && refl_.IsObjectAlive(outer)) {
            uint32_t root_off = off_actor_root_comp_;
            if (root_off == UINT32_MAX) {
                if (refl_.FindPropertyOffset(outer, "RootComponent", root_off, nullptr, false)) {
                    off_actor_root_comp_ = root_off;
                }
            } else {
                // Verify Outer actually has RootComponent (not a UPackage/ULevel/Component) via cached class check
                void* root_cand = nullptr;
                if (SafeReadPtrRaw(static_cast<const uint8_t*>(outer) + root_off, root_cand) &&
                    IsFastUserPtr(root_cand) && refl_.IsObjectAlive(root_cand) &&
                    refl_.GetObjectOuter(root_cand) == outer) {
                    return outer;
                }
            }
        }
        void* owner = nullptr;
        InvokeReflectedFunction(
            comp_ptr, "GetOwner", nullptr,
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        owner = Ue54ReflectionReader::ReadPtrParam(buf, p);
                        break;
                    }
                }
            });
        return (IsFastUserPtr(owner) && refl_.IsObjectAlive(owner)) ? owner : nullptr;
    };
    void* world_ctx = (parent_comp != 0) ? query_owner(reinterpret_cast<void*>(parent_comp)) : nullptr;
    if (!world_ctx) world_ctx = query_owner(nobj);
    if (!world_ctx) world_ctx = nobj;

    // 3) Pure Blueprint UKismetSystemLibrary::LineTraceSingle (zero AOBs, zero FHitResult offset guesses, 0 heap allocs)
    bool trace_hit = false;
    alignas(16) uint8_t hit_bytes[512]{};
    size_t hit_size = 0;
    const bool trace_invoked = InvokeReflectedFunction(
        ksl, "LineTraceSingle",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"WorldContextObject"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, world_ctx);
                } else if (ParamNameMatches(p.name, {"Start"})) {
                    WriteUeVec3Param(buf, p, start_x, start_y, start_z);
                } else if (ParamNameMatches(p.name, {"End"})) {
                    WriteUeVec3Param(buf, p, end_x, end_y, end_z);
                } else if (ParamNameMatches(p.name, {"TraceChannel"})) {
                    // ETraceTypeQuery::TraceTypeQuery1 (0) = ECC_Visibility (hits ground/stairs/furniture, ignores capsules)
                    const uint8_t ch0 = 0u;
                    if (p.element_size >= 1) std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &ch0, 1u);
                } else if (ParamNameMatches(p.name, {"bTraceComplex"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                } else if (ParamNameMatches(p.name, {"DrawDebugType"})) {
                    const uint8_t dbg0 = 0u; // EDrawDebugTrace::None
                    if (p.element_size >= 1) std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &dbg0, 1u);
                } else if (ParamNameMatches(p.name, {"bIgnoreSelf"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    trace_hit = Ue54ReflectionReader::ReadBoolParam(buf, p);
                } else if (ParamNameMatches(p.name, {"OutHit"}) &&
                           p.element_size > 0 && static_cast<size_t>(p.element_size) <= sizeof(hit_bytes)) {
                    hit_size = static_cast<size_t>(p.element_size);
                    std::memcpy(hit_bytes, static_cast<const uint8_t*>(buf) + p.offset, hit_size);
                }
            }
        });
    if (!trace_invoked) return false;

    out_result.traced = true;
    out_result.has_ground = false;
    if (!trace_hit || hit_size == 0) {
        return true;
    }

    // 4) Pure Blueprint UGameplayStatics::BreakHitResult
    bool blocking_hit = false;
    double impact_pt[3] = {0.0, 0.0, 0.0};
    double impact_nrm[3] = {0.0, 0.0, 1.0};
    bool got_impact_pt = false;
    bool got_impact_nrm = false;
    const bool break_invoked = InvokeReflectedFunction(
        gps, "BreakHitResult",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"Hit"}) && p.element_size > 0) {
                    const size_t copy_n = std::min(hit_size, static_cast<size_t>(p.element_size));
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, hit_bytes, copy_n);
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"bBlockingHit"})) {
                    blocking_hit = Ue54ReflectionReader::ReadBoolParam(buf, p);
                } else if (ParamNameMatches(p.name, {"ImpactPoint"})) {
                    ReadUeVec3Param(buf, p, impact_pt[0], impact_pt[1], impact_pt[2]);
                    got_impact_pt = true;
                } else if (ParamNameMatches(p.name, {"ImpactNormal"})) {
                    ReadUeVec3Param(buf, p, impact_nrm[0], impact_nrm[1], impact_nrm[2]);
                    got_impact_nrm = true;
                }
            }
        });
    if (!break_invoked || !blocking_hit || !got_impact_pt || !got_impact_nrm) {
        return true;
    }

    if (std::isfinite(impact_pt[2]) && std::isfinite(impact_nrm[0]) &&
        std::isfinite(impact_nrm[1]) && std::isfinite(impact_nrm[2])) {
        const double nlen = std::sqrt(
            impact_nrm[0] * impact_nrm[0] + impact_nrm[1] * impact_nrm[1] + impact_nrm[2] * impact_nrm[2]);
        if (nlen > 1e-4) {
            const double nx = impact_nrm[0] / nlen;
            const double ny = impact_nrm[1] / nlen;
            const double nz = impact_nrm[2] / nlen;
            // Filter out vertical walls (ImpactNormal.Z <= 0.45); accept floors, stairs, and slopes!
            if (nz > 0.45) {
                out_result.has_ground = true;
                out_result.ground_offset_z = static_cast<float>(impact_pt[2] - comp_pos[2]);
                out_result.ground_normal = {
                    static_cast<float>(nx), static_cast<float>(ny), static_cast<float>(nz)};
            }
        }
    }
    return true;
}

void SpfUe54LiveBridge::PlayChildSingleNodeAnimation(
    void* child_comp, const std::string& ue_asset_path, bool loop, float rate) {
    if (!child_comp || ue_asset_path.empty()) return;
    void* anim_asset = ResolveObjectByPath(ue_asset_path, false);
    if (!anim_asset) return;
    InvokeReflectedFunction(child_comp, "PlayAnimation", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"NewAnimToPlay"})) {
                Ue54ReflectionReader::WritePtrParam(buf, p, anim_asset);
            } else if (ParamNameMatches(p.name, {"bLooping"})) {
                Ue54ReflectionReader::WriteBoolParam(buf, p, loop);
            }
        }
    });
    if (std::fabs(rate - 1.0f) > 1e-3f) {
        SetAttachmentPlayRate(reinterpret_cast<UeComponentHandle>(child_comp), rate);
    }
}

UeComponentHandle SpfUe54LiveBridge::ResolveSiblingMeshComponent(
    UeComponentHandle parent_comp, MeshComponentTarget target) {
    if (target == MeshComponentTarget::Body) return parent_comp;
    if (parent_comp == 0 || !IsComponentAlive(parent_comp)) return 0;

    void* parent_ptr = reinterpret_cast<void*>(parent_comp);
    const uint64_t cache_key = (static_cast<uint64_t>(parent_comp) << 2) | static_cast<uint64_t>(target);
    const uint64_t now_ms = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = sibling_comp_cache_.find(cache_key); it != sibling_comp_cache_.end()) {
            if (refl_.ResolveWeak(it->second.parent_weak) == parent_ptr) {
                if (it->second.negative_expire_ms != 0) {
                    if (now_ms < it->second.negative_expire_ms) {
                        return 0; // Short-TTL negative cache hit: avoids 60Hz BFS on single-mesh actors!
                    }
                } else if (void* sib = refl_.ResolveWeak(it->second.sibling_weak)) {
                    return reinterpret_cast<UeComponentHandle>(sib);
                }
            }
            sibling_comp_cache_.erase(it);
        }
    }

    // Resolve owning AActor* (Outer fast-path verified against RootComponent, GetOwner fallback)
    void* owner_actor = nullptr;
    if (void* outer = refl_.GetObjectOuter(parent_ptr); IsFastUserPtr(outer) && refl_.IsObjectAlive(outer)) {
        uint32_t root_off = off_actor_root_comp_;
        if (root_off == UINT32_MAX) {
            if (refl_.FindPropertyOffset(outer, "RootComponent", root_off, nullptr, false)) {
                off_actor_root_comp_ = root_off;
            }
        }
        if (root_off != UINT32_MAX) {
            void* root_cand = nullptr;
            if (SafeReadPtrRaw(static_cast<const uint8_t*>(outer) + root_off, root_cand) &&
                IsFastUserPtr(root_cand) && refl_.IsObjectAlive(root_cand) &&
                refl_.GetObjectOuter(root_cand) == outer) {
                owner_actor = outer;
            }
        }
    }
    if (!owner_actor) {
        InvokeReflectedFunction(
            parent_ptr, "GetOwner", nullptr,
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        owner_actor = Ue54ReflectionReader::ReadPtrParam(buf, p);
                        break;
                    }
                }
            });
        if (!IsFastUserPtr(owner_actor) || !refl_.IsObjectAlive(owner_actor)) owner_actor = nullptr;
    }

    auto is_skeletal_mesh_comp = [&](const void* sc) -> bool {
        const void* cur = refl_.GetObjectClass(sc);
        const uint32_t super_off = refl_.Profile().ustruct_super;
        for (int depth = 0; cur && depth < 32 && IsFastUserPtr(cur); ++depth) {
            const std::string cname = refl_.GetObjectName(cur);
            if (cname == "SkeletalMeshComponent" || cname.find("SkeletalMeshComponent") != std::string::npos) {
                return true;
            }
            if (super_off == 0) break;
            void* next = nullptr;
            if (!SafeReadPtrRaw(static_cast<const uint8_t*>(cur) + super_off, next) || next == cur) break;
            cur = next;
        }
        return false;
    };
    auto extract_short_asset = [](const std::string& full_low) -> std::string_view {
        std::string_view sv(full_low);
        if (const size_t sl = sv.find_last_of('/'); sl != std::string_view::npos) sv = sv.substr(sl + 1);
        if (const size_t dt = sv.find_last_of('.'); dt != std::string_view::npos) sv = sv.substr(dt + 1);
        return sv;
    };

    // Keep all C++ containers OUTSIDE SEH; guard ONLY raw memory reads via SafeReadPtrRaw / SafeReadMemRaw!
    void* best_sib = nullptr;
    int best_score = 0;
    std::unordered_set<void*> visited;
    std::vector<void*> stack;
    stack.reserve(24u);

    if (owner_actor) {
        uint32_t root_off = off_actor_root_comp_;
        if (root_off == UINT32_MAX) {
            if (refl_.FindPropertyOffset(owner_actor, "RootComponent", root_off, nullptr, false)) {
                off_actor_root_comp_ = root_off;
            }
        }
        if (root_off != UINT32_MAX) {
            void* root = nullptr;
            if (SafeReadPtrRaw(static_cast<const uint8_t*>(owner_actor) + root_off, root) &&
                IsFastUserPtr(root) && refl_.IsObjectAlive(root) && visited.insert(root).second) {
                stack.push_back(root);
            }
        }
    }
    if (visited.insert(parent_ptr).second) stack.push_back(parent_ptr);

    size_t walked = 0;
    while (!stack.empty() && walked < 128u) {
        void* sc = stack.back();
        stack.pop_back();
        ++walked;
        if (!IsFastUserPtr(sc) || !refl_.IsObjectAlive(sc)) continue;

        if (sc != parent_ptr && is_skeletal_mesh_comp(sc)) {
            const std::string comp_low = ToLowerAscii(refl_.GetObjectName(sc));
            const std::string mesh_low = ResolveMeshAssetLowPathFast(sc);
            const std::string_view mesh_short = extract_short_asset(mesh_low);
            const auto has_tok = [](std::string_view s, const char* tok) {
                return !s.empty() && s.find(tok) != std::string_view::npos;
            };
            int score = 0;
            if (target == MeshComponentTarget::Face) {
                const bool has_face = has_tok(mesh_short, "face") || has_tok(comp_low, "face");
                const bool has_head = has_tok(mesh_short, "head") || has_tok(comp_low, "head");
                const bool excluded =
                    has_tok(mesh_short, "weapon") || has_tok(comp_low, "weapon") ||
                    has_tok(mesh_short, "hair") || has_tok(comp_low, "hair") ||
                    has_tok(mesh_short, "hat") || has_tok(comp_low, "hat");
                const bool is_body = has_tok(mesh_short, "body") || has_tok(comp_low, "body");
                if (has_face && !is_body && !excluded) score = 40;
                else if (has_face && !excluded) score = 30;
                else if (has_head && !is_body && !excluded) score = 20;
            } else if (target == MeshComponentTarget::Hair) {
                const bool has_hair = has_tok(mesh_short, "hair") || has_tok(comp_low, "hair");
                const bool excluded =
                    has_tok(mesh_short, "weapon") || has_tok(comp_low, "weapon") ||
                    has_tok(mesh_short, "body") || has_tok(mesh_short, "face");
                if (has_hair && !excluded) score = 40;
                else if (has_tok(comp_low, "hair")) score = 20;
            }
            if (score > 0 && !mesh_short.empty()) score += 5;
            if (score > best_score) {
                best_score = score;
                best_sib = sc;
            }
        }

        if (off_scene_attach_children_ == UINT32_MAX) {
            uint32_t off = 0;
            if (refl_.FindPropertyOffset(sc, "AttachChildren", off, nullptr, false)) {
                off_scene_attach_children_ = off;
            }
        }
        if (off_scene_attach_children_ != UINT32_MAX) {
            UeTArray<void*> children{};
            if (SafeReadMemRaw(static_cast<const uint8_t*>(sc) + off_scene_attach_children_, &children, sizeof(children)) &&
                IsFastUserPtr(children.data) && children.num > 0 && children.num <= 128 &&
                children.num <= children.max) {
                for (int32_t ci = 0; ci < children.num; ++ci) {
                    void* ch = nullptr;
                    if (SafeReadPtrRaw(reinterpret_cast<const uint8_t*>(children.data) + static_cast<size_t>(ci) * sizeof(void*), ch) &&
                        IsFastUserPtr(ch) && refl_.IsObjectAlive(ch) && visited.insert(ch).second) {
                        stack.push_back(ch);
                    }
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (sibling_comp_cache_.size() >= 512u) {
            size_t dropped = 0;
            const size_t target_drop = sibling_comp_cache_.size() / 2u;
            for (auto it = sibling_comp_cache_.begin(); it != sibling_comp_cache_.end() && dropped < target_drop; ) {
                it = sibling_comp_cache_.erase(it);
                ++dropped;
            }
        }
        if (best_sib) {
            sibling_comp_cache_[cache_key] = {refl_.MakeWeak(parent_ptr), refl_.MakeWeak(best_sib), 0};
            return reinterpret_cast<UeComponentHandle>(best_sib);
        }
        sibling_comp_cache_[cache_key] = {refl_.MakeWeak(parent_ptr), {}, now_ms + 2000u};
    }
    return 0;
}

bool SpfUe54LiveBridge::HasLiveAnimInstance(UeComponentHandle comp) const {
    if (comp == 0 || !IsComponentAlive(comp)) return false;
    void* obj = reinterpret_cast<void*>(comp);
    const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(obj);
    // A follower mesh driven by LeaderPoseComponent skips ticking its own AnimInstance/PPABP in UE 5.4!
    if (lay.leader_pose_off != UINT32_MAX) {
        int32_t l_idx = -1;
        int32_t l_ser = 0;
        if (SafeReadInt32Raw(static_cast<const uint8_t*>(obj) + lay.leader_pose_off, l_idx) &&
            SafeReadInt32Raw(static_cast<const uint8_t*>(obj) + lay.leader_pose_off + 4u, l_ser) &&
            l_idx >= 0 && l_ser > 0) {
            return false;
        }
    }
    // Only EAnimationMode::AnimationBlueprint (0) supports AnimGraph slots & PlaySlotAnimationAsDynamicMontage.
    if (lay.anim_mode_off != UINT32_MAX) {
        uint8_t mode = 0;
        if (SafeReadMemRaw(static_cast<const uint8_t*>(obj) + lay.anim_mode_off, &mode, sizeof(mode)) &&
            mode != 0u) {
            return false;
        }
    }
    if (lay.main_inst_off != UINT32_MAX) {
        void* main_inst = nullptr;
        if (SafeReadPtrRaw(static_cast<const uint8_t*>(obj) + lay.main_inst_off, main_inst) &&
            IsFastUserPtr(main_inst) && refl_.IsObjectAlive(main_inst)) {
            return true;
        }
    }
    if (lay.pp_inst_off != UINT32_MAX) {
        void* pp_inst = nullptr;
        if (SafeReadPtrRaw(static_cast<const uint8_t*>(obj) + lay.pp_inst_off, pp_inst) &&
            IsFastUserPtr(pp_inst) && refl_.IsObjectAlive(pp_inst)) {
            return true;
        }
    }
    if (lay.main_inst_off == UINT32_MAX && lay.pp_inst_off == UINT32_MAX) {
        auto* self = const_cast<SpfUe54LiveBridge*>(this);
        return self->GetMainAnimInstance(comp) != nullptr || self->GetPostProcessAnimInstance(comp) != nullptr;
    }
    return false;
}

void SpfUe54LiveBridge::PlayCharacterAnimationAsset(
    UeComponentHandle comp,
    const std::string& ue_asset_path,
    AnimPlayMode mode,
    const std::string& slot_name,
    bool loop,
    float rate,
    float blend_in,
    float blend_out,
    PhysicsPhase phase,
    const std::string& section_name) {
    if (comp == 0 || ue_asset_path.empty()) return;
    void* anim_asset = ResolveObjectByPath(ue_asset_path, false);
    if (!anim_asset) return;
    EnsureMorphTargetCompatibleOnComponent(comp);

    // Native UE 5.4 character animation overlay: NEVER calls USkeletalMeshComponent::PlayAnimation
    // (which switches AnimationMode to SingleNode and kills the game's movement/combat/cutscene AnimBP!).
    // Routing policy:
    //   - layered_bone / additive / phase=post / Spf* slots -> PostProcessAnimInstance (unified ABP_<ModId>_PP
    //     LayeredBoneBlend / ApplyAdditive / Post-Full Slot), preserving 100% of game locomotion & unmasked limbs!
    //   - full-body pre-phase -> Main AnimInstance (falls back cleanly if only one exists).
    const std::string slot_low = ToLowerAscii(slot_name);
    const bool prefer_ppabp =
        (mode == AnimPlayMode::LayeredBone ||
         mode == AnimPlayMode::Additive ||
         phase == PhysicsPhase::Post ||
         slot_low.rfind("spf", 0) == 0);
    void* pp_inst = GetPostProcessAnimInstance(comp);
    void* main_inst = GetMainAnimInstance(comp);
    void* anim_inst = prefer_ppabp ? (pp_inst ? pp_inst : main_inst) : (main_inst ? main_inst : pp_inst);
    if (!anim_inst) return;

    auto jump_to_section = [&](void* inst, void* montage) {
        if (section_name.empty() || !inst || !montage) return;
        const UeFName sec_fn = refl_.MakeFName(section_name);
        if (sec_fn.IsNone()) return;
        InvokeReflectedFunction(inst, "Montage_JumpToSection", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"SectionName"})) {
                    if (p.element_size >= sizeof(UeFName)) {
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &sec_fn, sizeof(UeFName));
                    }
                } else if (ParamNameMatches(p.name, {"Montage"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, montage);
                }
            }
        });
    };

    const std::string cls_name = refl_.GetClassName(anim_asset);
    const std::string mkey = std::to_string(comp) + "|" + ToLowerAscii(NormalizeUePath(ue_asset_path));

    // If this looping animation is already actively playing on the EXACT same live UAnimInstance,
    // update its play rate (and Montage section if changed) in-place without restarting/popping the loop!
    if (loop) {
        void* existing_montage = nullptr;
        void* existing_inst = nullptr;
        std::string existing_section;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto it = active_montages_.find(mkey); it != active_montages_.end()) {
                existing_montage = refl_.ResolveWeak(it->second.montage);
                existing_inst = refl_.ResolveWeak(it->second.anim_inst);
                existing_section = it->second.section_name;
            }
        }
        if (existing_montage && existing_inst == anim_inst) {
            bool is_playing = false;
            InvokeReflectedFunction(
                anim_inst, "Montage_IsPlaying",
                [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (ParamNameMatches(p.name, {"Montage"})) {
                            Ue54ReflectionReader::WritePtrParam(buf, p, existing_montage);
                        }
                    }
                },
                [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (p.is_return_param) {
                            is_playing = Ue54ReflectionReader::ReadBoolParam(buf, p);
                            break;
                        }
                    }
                });
            if (is_playing) {
                InvokeReflectedFunction(anim_inst, "Montage_SetPlayRate", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (ParamNameMatches(p.name, {"Montage"})) {
                            Ue54ReflectionReader::WritePtrParam(buf, p, existing_montage);
                        } else if (ParamNameMatches(p.name, {"NewPlayRate", "InPlayRate"})) {
                            Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(rate));
                        }
                    }
                });
                if (!section_name.empty() && !EqualsIgnoreCase(existing_section, section_name)) {
                    jump_to_section(anim_inst, existing_montage);
                    std::lock_guard<std::mutex> lk(cache_mu_);
                    if (auto it = active_montages_.find(mkey); it != active_montages_.end()) {
                        it->second.section_name = section_name;
                    }
                }
                return;
            }
        }
    }

    void* played_montage = nullptr;

    if (cls_name.find("Montage") != std::string::npos) {
        bool accepted = true;
        if (InvokeReflectedFunction(anim_inst, "Montage_Play", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"MontageToPlay"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, anim_asset);
                    } else if (ParamNameMatches(p.name, {"InPlayRate"})) {
                        Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(rate));
                    } else if (ParamNameMatches(p.name, {"bStopAllMontages"})) {
                        Ue54ReflectionReader::WriteBoolParam(buf, p, false);
                    }
                }
            }, [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) accepted = Ue54ReflectionReader::ReadFloatOrDoubleParam(buf, p) > 0.0;
                }
            }) && accepted) {
            played_montage = anim_asset;
            jump_to_section(anim_inst, played_montage);
        }
    } else {
        const UeFName slot_fn = refl_.MakeFName(slot_name.empty() ? "DefaultSlot" : slot_name);
        InvokeReflectedFunction(
            anim_inst, "PlaySlotAnimationAsDynamicMontage",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"Asset"})) {
                        Ue54ReflectionReader::WritePtrParam(buf, p, anim_asset);
                    } else if (ParamNameMatches(p.name, {"SlotNodeName"})) {
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &slot_fn, sizeof(UeFName));
                    } else if (ParamNameMatches(p.name, {"BlendInTime"})) {
                        Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(blend_in));
                    } else if (ParamNameMatches(p.name, {"BlendOutTime"})) {
                        Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(blend_out));
                    } else if (ParamNameMatches(p.name, {"InPlayRate"})) {
                        Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(rate));
                    } else if (ParamNameMatches(p.name, {"LoopCount"})) {
                        Ue54ReflectionReader::WriteIntParam(buf, p, loop ? 999999 : 1);
                    } else if (ParamNameMatches(p.name, {"BlendOutTriggerTime"})) {
                        Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, -1.0);
                    } else if (ParamNameMatches(p.name, {"InTimeToStartMontageAt"})) {
                        Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, 0.0);
                    }
                }
            },
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        played_montage = Ue54ReflectionReader::ReadPtrParam(buf, p);
                        break;
                    }
                }
            });
    }

    if (played_montage) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        active_montages_[mkey] = ActiveMontageRecord{refl_.MakeWeak(played_montage), refl_.MakeWeak(anim_inst), loop, section_name};
        TrackCompMontageKeyLocked(comp, mkey);
    }
}

void SpfUe54LiveBridge::StopCharacterAnimationAsset(
    UeComponentHandle comp, const std::string& ue_asset_path, float blend_out) {
    if (comp == 0) return;

    void* montage = nullptr;
    void* anim_inst = nullptr;
    const std::string mkey = std::to_string(comp) + "|" + ToLowerAscii(NormalizeUePath(ue_asset_path));
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = active_montages_.find(mkey); it != active_montages_.end()) {
            montage = refl_.ResolveWeak(it->second.montage);
            anim_inst = refl_.ResolveWeak(it->second.anim_inst);
            active_montages_.erase(it);
        }
    }
    // No weak reference means SPF cannot establish ownership of a montage (or its AnimInstance already died).
    // Never stop another action merely because it uses the same asset path.
    if (montage && anim_inst) {
        InvokeReflectedFunction(anim_inst, "Montage_Stop", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InBlendOutTime", "BlendOutTime"})) {
                    Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(blend_out));
                } else if (ParamNameMatches(p.name, {"Montage"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, montage);
                }
            }
        });
    }
}

void SpfUe54LiveBridge::PlayAnimationAsset(
    UeComponentHandle comp, const std::string& ue_asset_path, AnimPlayMode mode, bool loop, float rate) {
    PlayCharacterAnimationAsset(comp, ue_asset_path, mode, "DefaultSlot", loop, rate, 0.2f, 0.2f);
}

void SpfUe54LiveBridge::StopAnimationAsset(UeComponentHandle comp, const std::string& ue_asset_path) {
    StopCharacterAnimationAsset(comp, ue_asset_path, 0.2f);
}

void* SpfUe54LiveBridge::GetMainAnimInstance(UeComponentHandle comp) {
    if (comp == 0 || !IsComponentAlive(comp)) return nullptr;
    void* obj = reinterpret_cast<void*>(comp);
    void* inst = nullptr;
    InvokeReflectedFunction(
        obj, "GetAnimInstance", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    inst = Ue54ReflectionReader::ReadPtrParam(buf, p);
                    break;
                }
            }
        });
    return (inst && refl_.IsObjectAlive(inst)) ? inst : nullptr;
}

void* SpfUe54LiveBridge::GetPostProcessAnimInstance(UeComponentHandle comp) {
    if (comp == 0 || !IsComponentAlive(comp)) return nullptr;
    void* obj = reinterpret_cast<void*>(comp);
    void* inst = nullptr;
    InvokeReflectedFunction(
        obj, "GetPostProcessInstance", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    inst = Ue54ReflectionReader::ReadPtrParam(buf, p);
                    break;
                }
            }
        });
    // NEVER fall back to GetMainAnimInstance: main locomotion AnimBPs contain 500+ non-physics properties
    // and have zero KawaiiPhysics nodes; falling back would cause every NPC/hair/head mesh to scan them!
    return (inst && refl_.IsObjectAlive(inst)) ? inst : nullptr;
}

SpfUe54LiveBridge::CachedCompAnimLayout SpfUe54LiveBridge::GetOrBuildCompAnimLayout(const void* comp_obj) const {
    CachedCompAnimLayout lay{};
    if (!comp_obj) return lay;
    const void* cls = refl_.GetObjectClass(comp_obj);
    if (!cls || !IsFastUserPtr(cls)) return lay;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = comp_anim_layout_cache_.find(cls); it != comp_anim_layout_cache_.end()) {
            if (refl_.ResolveWeak(it->second.cls_weak) == cls) return it->second;
            comp_anim_layout_cache_.erase(it);
        }
    }

    lay.cls_weak = refl_.MakeWeak(const_cast<void*>(cls));
    uint32_t off = 0;
    if (refl_.FindPropertyOffset(cls, "PostProcessAnimInstance", off, nullptr, true)) lay.pp_inst_off = off;
    if (refl_.FindPropertyOffset(cls, "AnimScriptInstance", off, nullptr, true)) lay.main_inst_off = off;
    if (refl_.FindPropertyOffset(cls, "AnimationMode", off, nullptr, true)) lay.anim_mode_off = off;
    if (refl_.FindPropertyOffset(cls, "LeaderPoseComponent", off, nullptr, true) ||
        refl_.FindPropertyOffset(cls, "MasterPoseComponent", off, nullptr, true)) {
        lay.leader_pose_off = off;
    }
    if (refl_.FindPropertyOffset(cls, "AnimClass", off, nullptr, true)) lay.anim_class_off = off;
    if (refl_.FindPropertyOffset(cls, "LinkedInstances", off, nullptr, true)) lay.linked_instances_off = off;
    if (const void* dpp = refl_.FindPropertyField(cls, "bDisablePostProcessBlueprint", off, nullptr, true)) {
        lay.disable_pp_off = off;
        const BoolBitSpec bs = ExtractBoolBitSpec(refl_, dpp);
        lay.disable_pp_bool = {bs.byte_off, bs.byte_mask, bs.field_mask};
    }
    if (const void* nipp = refl_.FindPropertyField(cls, "bNeedInitPostProcessAnimInstance", off, nullptr, true)) {
        lay.need_init_pp_off = off;
        const BoolBitSpec bs = ExtractBoolBitSpec(refl_, nipp);
        lay.need_init_pp_bool = {bs.byte_off, bs.byte_mask, bs.field_mask};
    }

    std::lock_guard<std::mutex> lk(cache_mu_);
    if (comp_anim_layout_cache_.size() >= 512u) comp_anim_layout_cache_.clear();
    comp_anim_layout_cache_[cls] = lay;
    return lay;
}

SpfUe54LiveBridge::AnimInstPair SpfUe54LiveBridge::CollectComponentAnimInstancesFast(UeComponentHandle comp) {
    AnimInstPair out;
    if (comp == 0 || !IsComponentAlive(comp)) return out;
    void* obj = reinterpret_cast<void*>(comp);
    const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(obj);

    // Fast path: reuse GC-safe weak handles cached per component (0 ProcessEvent calls, 0 heap allocs per frame!)
    // Always verify live PostProcessAnimInstance / AnimScriptInstance pointers in O(1) so late-spawned
    // or hot-reinitialized PPABPs are NEVER locked out by an earlier has_pp==false cache entry!
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = comp_anim_cache_.find(comp); it != comp_anim_cache_.end()) {
            if (refl_.ResolveWeak(it->second.comp_weak) == obj) {
                void* pp = it->second.has_pp ? refl_.ResolveWeak(it->second.pp_weak) : nullptr;
                void* ma = it->second.has_main ? refl_.ResolveWeak(it->second.main_weak) : nullptr;
                bool live_matches = true;
                if (lay.pp_inst_off != UINT32_MAX) {
                    void* live_pp = ReadAt<void*>(obj, lay.pp_inst_off);
                    if (live_pp != pp) live_matches = false;
                }
                if (live_matches && lay.main_inst_off != UINT32_MAX) {
                    void* live_ma = ReadAt<void*>(obj, lay.main_inst_off);
                    if (live_ma != ma) live_matches = false;
                }
                if (live_matches && (!it->second.has_pp || pp) && (!it->second.has_main || ma) && (pp || ma)) {
                    if (pp) out.ptrs[out.count++] = pp;
                    if (ma && ma != pp) out.ptrs[out.count++] = ma;
                    out.diag_logged = it->second.diag_logged;
                    out.matched_logged = it->second.matched_logged;
                    return out;
                }
            } else {
                comp_anim_cache_.erase(it);
            }
        }
    }

    void* pp = nullptr;
    InvokeReflectedFunction(
        obj, "GetPostProcessInstance", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    pp = Ue54ReflectionReader::ReadPtrParam(buf, p);
                    break;
                }
            }
        });
    if (!pp && lay.pp_inst_off != UINT32_MAX) {
        void* direct_pp = ReadAt<void*>(obj, lay.pp_inst_off);
        if (IsFastUserPtr(direct_pp) && refl_.IsObjectAlive(direct_pp)) pp = direct_pp;
    }
    if (pp && !refl_.IsObjectAlive(pp)) pp = nullptr;

    void* main_ai = GetMainAnimInstance(comp);

    CachedCompAnimInstances rec;
    rec.comp_weak = refl_.MakeWeak(obj);
    if (pp) {
        rec.pp_weak = refl_.MakeWeak(pp);
        rec.has_pp = true;
        out.ptrs[out.count++] = pp;
    }
    if (main_ai) {
        rec.main_weak = refl_.MakeWeak(main_ai);
        rec.has_main = true;
        if (main_ai != pp) out.ptrs[out.count++] = main_ai;
    }
    if (rec.has_pp || rec.has_main) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto check_weak_logged = [&](std::unordered_map<UeComponentHandle, UeWeakObjectHandle>& m) -> bool {
            if (auto dit = m.find(comp); dit != m.end()) {
                if (refl_.ResolveWeak(dit->second) == obj) return true;
                m.erase(dit);
            }
            return false;
        };
        rec.diag_logged = check_weak_logged(anim_var_diag_logged_comps_);
        rec.matched_logged = check_weak_logged(anim_var_matched_logged_comps_);
        out.diag_logged = rec.diag_logged;
        out.matched_logged = rec.matched_logged;
        comp_anim_cache_[comp] = rec;
    }
    return out;
}

void SpfUe54LiveBridge::SetAnimInstancePropsBatch(
    UeComponentHandle comp,
    const std::vector<AnimScalarWrite>& scalars,
    const std::vector<AnimVectorWrite>& vectors) {
    if (comp == 0 || (scalars.empty() && vectors.empty()) ||
        physics_tripped_.load(std::memory_order_acquire)) {
        return;
    }
    const AnimInstPair instances = CollectComponentAnimInstancesFast(comp);
    if (instances.count == 0) return;

    std::shared_ptr<const CachedClassAnimProps> tables[2];
    for (int i = 0; i < instances.count; ++i) {
        tables[i] = GetOrBuildAnimClassProps(refl_.GetObjectClass(instances.ptrs[i]));
    }

    int matched = 0;
    const std::string* first_matched_name = nullptr;
    bool first_matched_is_vec = false;
    double first_matched_scalar = 0.0;
    std::array<float, 3> first_matched_vec{0.0f, 0.0f, 0.0f};
    uint32_t seh_code = 0;

    const bool ok = InvokeWithSeh([&]() {
        for (const auto& sw : scalars) {
            if (!sw.name || sw.name->empty()) continue;
            const uint64_t h = Ue54ReflectionReader::HashShortNameLowerFnv1a(*sw.name);
            for (int i = 0; i < instances.count; ++i) {
                if (!tables[i]) continue;
                const auto it = tables[i]->by_hash.find(h);
                if (it == tables[i]->by_hash.end()) continue;
                const CachedAnimProp& cap = it->second;
                void* inst = instances.ptrs[i];
                switch (cap.kind) {
                    case AnimPropKind::Float:
                        WriteAt<float>(inst, cap.offset, static_cast<float>(sw.value));
                        ++matched;
                        break;
                    case AnimPropKind::Double:
                        WriteAt<double>(inst, cap.offset, sw.value);
                        ++matched;
                        break;
                    case AnimPropKind::Bool: {
                        const bool bv = std::fabs(sw.value) >= 1e-12;
                        if (cap.bool_field_mask != 0u) {
                            WriteBoolBitSpec(inst, cap.offset,
                                {cap.bool_byte_offset, cap.bool_byte_mask, cap.bool_field_mask}, bv);
                        } else {
                            WriteAt<uint8_t>(inst, cap.offset, bv ? 1u : 0u);
                        }
                        ++matched;
                        break;
                    }
                    case AnimPropKind::Int:
                        WriteAt<int32_t>(inst, cap.offset, static_cast<int32_t>(std::llround(sw.value)));
                        ++matched;
                        break;
                    default:
                        break;
                }
                if (matched == 1 && !first_matched_name) {
                    first_matched_name = sw.name;
                    first_matched_is_vec = false;
                    first_matched_scalar = sw.value;
                }
            }
        }
        for (const auto& vw : vectors) {
            if (!vw.name || vw.name->empty()) continue;
            const uint64_t h = Ue54ReflectionReader::HashShortNameLowerFnv1a(*vw.name);
            for (int i = 0; i < instances.count; ++i) {
                if (!tables[i]) continue;
                const auto it = tables[i]->by_hash.find(h);
                if (it == tables[i]->by_hash.end()) continue;
                const CachedAnimProp& cap = it->second;
                void* inst = instances.ptrs[i];
                if (cap.kind == AnimPropKind::StructVec3D) {
                    const double v[3] = {
                        static_cast<double>(vw.value[0]),
                        static_cast<double>(vw.value[1]),
                        static_cast<double>(vw.value[2])};
                    std::memcpy(static_cast<uint8_t*>(inst) + cap.offset, v, sizeof(v));
                    ++matched;
                } else if (cap.kind == AnimPropKind::StructVec3F) {
                    std::memcpy(static_cast<uint8_t*>(inst) + cap.offset, vw.value.data(), sizeof(float) * 3u);
                    ++matched;
                }
                if (matched == 1 && !first_matched_name) {
                    first_matched_name = vw.name;
                    first_matched_is_vec = true;
                    first_matched_vec = vw.value;
                }
            }
        }
    }, &seh_code);

    if (!ok) {
        if (physics_faults_.fetch_add(1u, std::memory_order_acq_rel) + 1u >= 3u) {
            physics_tripped_.store(true, std::memory_order_release);
        }
        SpfLogger::Instance().Log(
            LogLevel::Error, "SEH",
            "SetAnimInstancePropsBatch faulted (scalars=%zu vecs=%zu exc=0x%08X tripped=%d)",
            scalars.size(), vectors.size(), seh_code,
            physics_tripped_.load(std::memory_order_relaxed) ? 1 : 0);
        return;
    }

    if (!instances.diag_logged || (matched > 0 && !instances.matched_logged)) {
        bool log_first = false;
        bool log_matched = false;
        void* comp_obj = reinterpret_cast<void*>(comp);
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            auto insert_weak_logged = [&](std::unordered_map<UeComponentHandle, UeWeakObjectHandle>& m) -> bool {
                if (m.size() >= 2048u) {
                    for (auto dit = m.begin(); dit != m.end(); ) {
                        if (!refl_.ResolveWeak(dit->second)) dit = m.erase(dit);
                        else ++dit;
                    }
                    if (m.size() >= 2048u) EvictHalfMap(m);
                }
                auto [dit, inserted] = m.emplace(comp, refl_.MakeWeak(comp_obj));
                if (inserted) return true;
                if (refl_.ResolveWeak(dit->second) != comp_obj) {
                    dit->second = refl_.MakeWeak(comp_obj);
                    return true;
                }
                return false;
            };
            log_first = insert_weak_logged(anim_var_diag_logged_comps_);
            if (matched > 0) {
                log_matched = insert_weak_logged(anim_var_matched_logged_comps_) && !log_first;
            }
            if (auto it = comp_anim_cache_.find(comp); it != comp_anim_cache_.end()) {
                it->second.diag_logged = true;
                if (matched > 0) it->second.matched_logged = true;
            }
        }
        if (log_first || log_matched) {
            // Reuse already-collected instances (0 redundant ProcessEvents!)
            void* pp = (instances.count >= 1) ? instances.ptrs[0] : nullptr;
            void* main_ai = (instances.count >= 2) ? instances.ptrs[1] : nullptr;
            const char* sample_name = first_matched_name
                                          ? first_matched_name->c_str()
                                          : (!scalars.empty() && scalars[0].name
                                                 ? scalars[0].name->c_str()
                                                 : (!vectors.empty() && vectors[0].name ? vectors[0].name->c_str() : "?"));
            if (first_matched_is_vec || (!first_matched_name && scalars.empty() && !vectors.empty())) {
                const auto v = first_matched_name ? first_matched_vec : vectors[0].value;
                SpfLogger::Instance().Log(
                    LogLevel::Info, "ANIM",
                    "%s AnimVar write on comp=0x%llX prop=%s(vec=%.2f,%.2f,%.2f) instances=%d matched=%d pp=%s main=%s",
                    log_matched ? "First matched" : "First",
                    static_cast<unsigned long long>(comp), sample_name,
                    static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2]),
                    instances.count, matched,
                    pp ? refl_.GetClassName(pp).c_str() : "none",
                    main_ai ? refl_.GetClassName(main_ai).c_str() : "none");
            } else {
                const double sv = first_matched_name ? first_matched_scalar : (!scalars.empty() ? scalars[0].value : 0.0);
                SpfLogger::Instance().Log(
                    LogLevel::Info, "ANIM",
                    "%s AnimVar write on comp=0x%llX prop=%s(scalar=%.3f) instances=%d matched=%d pp=%s main=%s",
                    log_matched ? "First matched" : "First",
                    static_cast<unsigned long long>(comp), sample_name, sv,
                    instances.count, matched,
                    pp ? refl_.GetClassName(pp).c_str() : "none",
                    main_ai ? refl_.GetClassName(main_ai).c_str() : "none");
            }
        }
    }
}

void SpfUe54LiveBridge::SetAnimInstanceScalarProperty(
    UeComponentHandle comp, const std::string& prop_name, double value) {
    if (comp == 0 || prop_name.empty()) return;
    std::vector<AnimScalarWrite> one(1);
    one[0] = {&prop_name, value};
    static const std::vector<AnimVectorWrite> kEmptyVecs;
    SetAnimInstancePropsBatch(comp, one, kEmptyVecs);
}

void SpfUe54LiveBridge::SetAnimInstanceVectorProperty(
    UeComponentHandle comp, const std::string& prop_name, float x, float y, float z) {
    if (comp == 0 || prop_name.empty()) return;
    static const std::vector<AnimScalarWrite> kEmptyScalars;
    std::vector<AnimVectorWrite> one(1);
    one[0] = {&prop_name, {x, y, z}};
    SetAnimInstancePropsBatch(comp, kEmptyScalars, one);
}

bool SpfUe54LiveBridge::IsObjectClassOrDerivedFrom(const void* obj, const void* expected_cls) const {
    if (!obj || !expected_cls) return false;
    const void* cur = refl_.GetObjectClass(obj);
    const uint32_t super_off = refl_.Profile().ustruct_super;
    for (int depth = 0; cur && depth < 32 && IsFastUserPtr(cur); ++depth) {
        if (cur == expected_cls) return true;
        if (super_off == 0) break;
        const void* next = ReadAt<const void*>(cur, super_off);
        if (next == cur) break;
        cur = next;
    }
    return false;
}

UeAnimInstanceHandle SpfUe54LiveBridge::CreateSecondaryAnimInstance(
    UeComponentHandle comp, const std::string& ppabp_class_path) {
    if (comp == 0 || ppabp_class_path.empty() || !IsComponentAlive(comp)) return 0;
    void* obj = reinterpret_cast<void*>(comp);

    // O(1) zero-scan fast resolution: if the requested PPABP class is ALREADY running on this component
    // or baked on USkeletalMesh::PostProcessAnimBlueprint, grab the live UClass* directly in ~200ns
    // instead of invoking KismetSystemLibrary::LoadClassAsset_Blocking or a 488k GUObjectArray scan!
    void* anim_cls = nullptr;
    {
        const std::string want_norm = ToLowerAscii(NormalizeUePath(ppabp_class_path));
        std::string want_short = ppabp_class_path;
        if (const size_t sl = want_short.find_last_of('/'); sl != std::string::npos) want_short = want_short.substr(sl + 1);
        if (const size_t dt = want_short.find_last_of('.'); dt != std::string::npos) want_short = want_short.substr(dt + 1);
        const std::string want_short_low = ToLowerAscii(want_short);

        auto matches_pp_cls = [&](void* cand_cls) -> bool {
            if (!cand_cls || !IsFastUserPtr(cand_cls) || !refl_.IsObjectAlive(cand_cls)) return false;
            const std::string cand_norm = ToLowerAscii(NormalizeUePath(refl_.GetFullObjectPath(cand_cls)));
            if (!cand_norm.empty() && cand_norm == want_norm) return true;
            if (!want_short_low.empty()) {
                const std::string cand_short = ToLowerAscii(refl_.GetObjectName(cand_cls));
                if (cand_short == want_short_low &&
                    !cand_norm.empty() && !want_norm.empty() &&
                    (cand_norm.find(want_norm) != std::string::npos || want_norm.find(cand_norm) != std::string::npos)) {
                    return true;
                }
            }
            return false;
        };

        if (void* cur_pp = GetPostProcessAnimInstancePtr(comp); cur_pp && refl_.IsObjectAlive(cur_pp)) {
            void* pp_cls = const_cast<void*>(refl_.GetObjectClass(cur_pp));
            if (matches_pp_cls(pp_cls)) anim_cls = pp_cls;
        }
        if (!anim_cls && refl_.Profile().skinned_mesh_asset != 0) {
            void* mesh_asset = ReadAt<void*>(obj, refl_.Profile().skinned_mesh_asset);
            if (mesh_asset && IsFastUserPtr(mesh_asset) && refl_.IsObjectAlive(mesh_asset)) {
                const CachedSkelMeshLayout sk_lay = GetOrBuildSkelMeshLayout(mesh_asset);
                if (sk_lay.ppabp_prop_off != UINT32_MAX) {
                    void* baked_cls = ReadAt<void*>(mesh_asset, sk_lay.ppabp_prop_off);
                    if (matches_pp_cls(baked_cls)) anim_cls = baked_cls;
                }
            }
        }
        if (anim_cls) {
            const std::string cache_key = "c:" + want_norm;
            std::lock_guard<std::mutex> lk(cache_mu_);
            asset_ptr_cache_[cache_key] = refl_.MakeWeak(anim_cls);
            failed_asset_cache_.erase(cache_key);
        }
    }
    if (!anim_cls) {
        anim_cls = ResolveObjectByPath(ppabp_class_path, true);
    }
    if (!anim_cls) {
        SpfLogger::Instance().Log(
            LogLevel::Warn, "PHYS",
            "Author PPABP class failed to resolve on comp=0x%llX: %s",
            static_cast<unsigned long long>(comp), ppabp_class_path.c_str());
        return 0;
    }

    // 1) Fast adoption: if this SkeletalMeshComponent ALREADY runs this PPABP (e.g. baked directly onto
    //    USkeletalMesh::PostProcessAnimBlueprint in the mod's Pak), adopt it in O(1) with ZERO
    //    SetOverridePostProcessAnimBP / LinkAnimClassLayers stalls!
    if (IsAuthorPpabpActiveOnComponent(comp, reinterpret_cast<UeAnimInstanceHandle>(anim_cls))) {
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            adopted_author_ppabp_[comp] = refl_.MakeWeak(obj);
        }
        SpfLogger::Instance().Log(
            LogLevel::Info, "PHYS",
            "Adopted already-active baked PPABP on comp=0x%llX: %s",
            static_cast<unsigned long long>(comp), ppabp_class_path.c_str());
        return reinterpret_cast<UeAnimInstanceHandle>(anim_cls);
    }

    // Check if the mesh asset already bakes this exact PostProcessAnimBlueprint class (awaiting PP init).
    bool baked_matches_mesh = false;
    if (refl_.Profile().skinned_mesh_asset != 0) {
        void* mesh_asset = ReadAt<void*>(obj, refl_.Profile().skinned_mesh_asset);
        if (mesh_asset && IsFastUserPtr(mesh_asset) && refl_.IsObjectAlive(mesh_asset)) {
            const CachedSkelMeshLayout sk_lay = GetOrBuildSkelMeshLayout(mesh_asset);
            if (sk_lay.ppabp_prop_off != UINT32_MAX) {
                void* baked_cls = ReadAt<void*>(mesh_asset, sk_lay.ppabp_prop_off);
                if (baked_cls == anim_cls) {
                    baked_matches_mesh = true;
                }
            }
        }
    }

    // Some game builds expose the override as a reflected property. Snapshot
    // the actual override, not the default class on the skeletal mesh.
    SavedOverridePpabp baseline;
    baseline.comp_weak = refl_.MakeWeak(obj);
    uint32_t offset = 0;
    if (refl_.FindPropertyOffset(obj, "OverridePostProcessAnimBP", offset, nullptr, false)) {
        void* original = ReadAt<void*>(obj, offset);
        if (original && refl_.IsObjectAlive(original)) baseline.orig_override_cls_weak = refl_.MakeWeak(original);
    }

    // Optional game extension: USkeletalMeshComponent::SetOverridePostProcessAnimBP(InPostProcessAnimBlueprint, ReinitAnimInstances)
    // Author's PPABP receives the game's MainAnimInstance / Cutscene pose via Sub-Graph Input and can chain
    // the game's original SP_PABP via LinkedAnimGraph without modifying game logic!
    if (InvokeReflectedFunction(obj, "SetOverridePostProcessAnimBP", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InPostProcessAnimBlueprint", "PostProcessAnimBlueprint"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, anim_cls);
                } else if (ParamNameMatches(p.name, {"ReinitAnimInstances", "bReinitAnimInstances"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                }
            }
        })) {
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            adopted_author_ppabp_.erase(comp);
            // Preserve the original game baseline when Mod B replaces Mod A's PPABP!
            auto [bit, inserted] = author_override_baselines_.try_emplace(comp, baseline);
            if (!inserted && refl_.ResolveWeak(bit->second.comp_weak) != obj) {
                bit->second = baseline;
            }
        }
        InvalidateComponentAnimCache(comp);
        SpfLogger::Instance().Log(
            LogLevel::Info, "PHYS",
            "Mounted author PPABP via SetOverridePostProcessAnimBP on comp=0x%llX: %s",
            static_cast<unsigned long long>(comp), ppabp_class_path.c_str());
        return reinterpret_cast<UeAnimInstanceHandle>(anim_cls);
    }

    // Never misuse LinkAnimClassLayers on a mesh's own baked PostProcessAnimBlueprint (LinkAnimClassLayers
    // is for UAnimLayerInterface classes and triggers a ~5ms layer rebuild hitch on PPABPs).
    if (baked_matches_mesh) {
        void* pp_after = GetPostProcessAnimInstance(comp);
        bool reinit_invoked = false;
        int32_t cur_anim_mode = -1;
        bool cur_disable_pp = false;
        int need_init_before = -1;
        int need_init_after = -1;
        bool has_leader = false;
        std::string anim_cls_name = "none";
        std::string mesh_skel_name = "none";
        std::string pp_skel_name = "none";

        if (!pp_after) {
            const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(obj);
            bool got_dpp = InvokeReflectedFunction(
                obj, "GetDisablePostProcessBlueprint", nullptr,
                [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (p.is_return_param) {
                            cur_disable_pp = Ue54ReflectionReader::ReadBoolParam(buf, p);
                            break;
                        }
                    }
                });
            if (!got_dpp && lay.disable_pp_off != UINT32_MAX) {
                const BoolBitSpec dbs{lay.disable_pp_bool.byte_off, lay.disable_pp_bool.byte_mask, lay.disable_pp_bool.field_mask};
                cur_disable_pp = ReadBoolBitSpec(obj, lay.disable_pp_off, dbs);
            }
            if (lay.need_init_pp_off != UINT32_MAX) {
                const BoolBitSpec nbs{lay.need_init_pp_bool.byte_off, lay.need_init_pp_bool.byte_mask, lay.need_init_pp_bool.field_mask};
                need_init_before = ReadBoolBitSpec(obj, lay.need_init_pp_off, nbs) ? 1 : 0;
                need_init_after = need_init_before;
            }
            bool got_mode = InvokeReflectedFunction(
                obj, "GetAnimationMode", nullptr,
                [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (p.is_return_param) {
                            cur_anim_mode = (p.element_size == 1)
                                                ? static_cast<int32_t>(ReadAt<uint8_t>(buf, p.offset))
                                                : static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(buf, p));
                            break;
                        }
                    }
                });
            if (!got_mode && lay.anim_mode_off != UINT32_MAX) {
                cur_anim_mode = static_cast<int32_t>(ReadAt<uint8_t>(obj, lay.anim_mode_off));
            }
            if (lay.leader_pose_off != UINT32_MAX) {
                const int32_t l_idx = ReadAt<int32_t>(obj, lay.leader_pose_off);
                const int32_t l_ser = ReadAt<int32_t>(obj, lay.leader_pose_off + 4u);
                has_leader = (l_idx >= 0 && l_ser > 0);
            }
            if (lay.anim_class_off != UINT32_MAX) {
                void* ac = ReadAt<void*>(obj, lay.anim_class_off);
                if (IsFastUserPtr(ac) && refl_.IsObjectAlive(ac)) anim_cls_name = refl_.GetObjectName(ac);
            }
            if (refl_.Profile().skinned_mesh_asset != 0) {
                void* mesh_asset = ReadAt<void*>(obj, refl_.Profile().skinned_mesh_asset);
                if (IsFastUserPtr(mesh_asset) && refl_.IsObjectAlive(mesh_asset)) {
                    uint32_t sk_off = 0;
                    if (refl_.FindPropertyOffset(mesh_asset, "Skeleton", sk_off, nullptr, false)) {
                        void* msk = ReadAt<void*>(mesh_asset, sk_off);
                        if (IsFastUserPtr(msk) && refl_.IsObjectAlive(msk)) mesh_skel_name = refl_.GetObjectName(msk);
                    }
                }
            }
            {
                uint32_t tsk_off = 0;
                if (refl_.FindPropertyOffset(anim_cls, "TargetSkeleton", tsk_off, nullptr, false)) {
                    void* psk = ReadAt<void*>(anim_cls, tsk_off);
                    if (IsFastUserPtr(psk) && refl_.IsObjectAlive(psk)) pp_skel_name = refl_.GetObjectName(psk);
                }
            }

            // Normal spawns already received bNeedInitPostProcessAnimInstance=1 in Pre-Hook BEFORE InitAnim!
            // If this component was already spawned prior to attach / F10 hot-reload, run our safe single-shot
            // LinkedInstances-guarded fallback once.
            if (!cur_disable_pp && cur_anim_mode == 0 && !has_leader) {
                (void)TryLateUnlockAndInitPpabp(
                    comp, "CreateSecondaryAnimInstance", false,
                    &reinit_invoked, &need_init_before, &need_init_after);
                pp_after = GetPostProcessAnimInstance(comp);
            }
        }
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            adopted_author_ppabp_[comp] = refl_.MakeWeak(obj);
        }
        SpfLogger::Instance().Log(
            LogLevel::Info, "PHYS",
            "Baked PPABP matches mesh asset on comp=0x%llX: %s (reinit=%d disable_pp=%d need_init_pp=%d->%d mode=%d leader=%d anim=%s mesh_skel=%s pp_skel=%s pp_after=%s)",
            static_cast<unsigned long long>(comp), ppabp_class_path.c_str(),
            reinit_invoked ? 1 : 0, cur_disable_pp ? 1 : 0, need_init_before, need_init_after,
            cur_anim_mode, has_leader ? 1 : 0,
            anim_cls_name.c_str(), mesh_skel_name.c_str(), pp_skel_name.c_str(),
            pp_after ? refl_.GetClassName(pp_after).c_str() : "none");
        return reinterpret_cast<UeAnimInstanceHandle>(anim_cls);
    }

    // Fallback for custom AnimLayerInterface classes on games exposing LinkedAnimLayer slots
    if (InvokeReflectedFunction(obj, "LinkAnimClassLayers", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InClass", "Class"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, anim_cls);
                }
            }
        })) {
        InvalidateComponentAnimCache(comp);
        SpfLogger::Instance().Log(
            LogLevel::Info, "PHYS",
            "Mounted author PPABP via LinkAnimClassLayers on comp=0x%llX: %s",
            static_cast<unsigned long long>(comp), ppabp_class_path.c_str());
        return reinterpret_cast<UeAnimInstanceHandle>(anim_cls);
    }
    SpfLogger::Instance().Log(
        LogLevel::Warn, "PHYS",
        "Author PPABP mount failed (neither SetOverridePostProcessAnimBP nor LinkAnimClassLayers succeeded) on comp=0x%llX: %s",
        static_cast<unsigned long long>(comp), ppabp_class_path.c_str());
    return 0;
}

void SpfUe54LiveBridge::DestroySecondaryAnimInstance(UeComponentHandle comp, UeAnimInstanceHandle inst) {
    if (comp == 0 || inst == 0) return;
    void* obj = reinterpret_cast<void*>(comp);
    void* anim_cls = reinterpret_cast<void*>(inst);

    bool was_adopted = false;
    bool owned_override = false;
    void* original = nullptr;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto ait = adopted_author_ppabp_.find(comp); ait != adopted_author_ppabp_.end()) {
            was_adopted = (refl_.ResolveWeak(ait->second) == obj);
            adopted_author_ppabp_.erase(ait);
        }
        auto it = author_override_baselines_.find(comp);
        if (it != author_override_baselines_.end()) {
            owned_override = refl_.ResolveWeak(it->second.comp_weak) == obj;
            original = refl_.ResolveWeak(it->second.orig_override_cls_weak);
            if (!owned_override && !was_adopted) {
                author_override_baselines_.erase(it);
                return;
            }
        }
    }
    const bool comp_alive = IsComponentAlive(comp);
    uint32_t offset = 0;
    const bool other_owner = comp_alive && owned_override &&
        refl_.FindPropertyOffset(obj, "OverridePostProcessAnimBP", offset, nullptr, false) &&
        ReadAt<void*>(obj, offset) != anim_cls;
    if (!other_owner) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        author_override_baselines_.erase(comp);
    }
    if (comp_alive && owned_override && !other_owner) {
        InvokeReflectedFunction(obj, "SetOverridePostProcessAnimBP", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InPostProcessAnimBlueprint", "PostProcessAnimBlueprint"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, original);
                } else if (ParamNameMatches(p.name, {"ReinitAnimInstances", "bReinitAnimInstances"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                }
            }
        });
    } else if (comp_alive && !owned_override && !was_adopted) {
        InvokeReflectedFunction(obj, "UnlinkAnimClassLayers", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InClass", "Class"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, anim_cls);
                }
            }
        });
    }
    InvalidateComponentAnimCache(comp);

    // Restore original bDisablePostProcessBlueprint & bNeedInitPostProcessAnimInstance if we forced them enabled earlier
    bool had_saved = false;
    bool orig_disabled = false;
    bool had_saved_need_init = false;
    bool orig_need_init = true;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = saved_disable_ppabp_.find(comp); it != saved_disable_ppabp_.end()) {
            if (refl_.ResolveWeak(it->second.comp_weak) == obj) {
                had_saved = true;
                orig_disabled = it->second.orig_disabled;
            }
            saved_disable_ppabp_.erase(it);
        }
        if (auto nit = saved_need_init_pp_.find(comp); nit != saved_need_init_pp_.end()) {
            if (refl_.ResolveWeak(nit->second.comp_weak) == obj) {
                had_saved_need_init = true;
                orig_need_init = nit->second.orig_need_init;
            }
            saved_need_init_pp_.erase(nit);
            RebuildSavedNeedInitBloomLocked();
        }
        need_init_reinit_attempted_.erase(comp);
        prehook_need_init_logged_.erase(comp);
    }
    if (comp_alive && had_saved_need_init) {
        const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(obj);
        if (lay.need_init_pp_off != UINT32_MAX) {
            const BoolBitSpec nbs{lay.need_init_pp_bool.byte_off, lay.need_init_pp_bool.byte_mask, lay.need_init_pp_bool.field_mask};
            WriteBoolBitSpec(obj, lay.need_init_pp_off, nbs, orig_need_init);
        }
    }
    if (comp_alive && had_saved) {
        InvokeReflectedFunction(obj, "SetDisablePostProcessBlueprint", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"bInDisablePostProcess", "InDisablePostProcess"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, orig_disabled);
                }
            }
        });
    }
}

UeAnimInstanceHandle SpfUe54LiveBridge::LinkPostProcessAnimGraphByTag(
    UeComponentHandle comp,
    const std::string& tag_name,
    const std::string& anim_bp_class_path) {
    if (comp == 0 || tag_name.empty() || anim_bp_class_path.empty() || !IsComponentAlive(comp)) return 0;
    void* pp_inst = GetPostProcessAnimInstance(comp);
    if (!pp_inst || !refl_.IsObjectAlive(pp_inst)) return 0;
    void* anim_cls = ResolveObjectByPath(anim_bp_class_path, true);
    if (!anim_cls || !refl_.IsObjectAlive(anim_cls)) {
        SpfLogger::Instance().Log(
            LogLevel::Warn, "PHYS",
            "LinkPostProcessAnimGraphByTag failed to resolve addon AnimBP class: %s (tag=%s)",
            anim_bp_class_path.c_str(), tag_name.c_str());
        return 0;
    }
    const UeFName tag_fn = refl_.MakeFName(tag_name);
    if (tag_fn.IsNone()) return 0;
    if (!InvokeReflectedFunction(pp_inst, "LinkAnimGraphByTag", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InTag", "Tag"})) {
                    std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &tag_fn, sizeof(UeFName));
                } else if (ParamNameMatches(p.name, {"InClass", "Class"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, anim_cls);
                }
            }
        })) {
        return 0;
    }
    InvalidateComponentAnimCache(comp);
    SpfLogger::Instance().Log(
        LogLevel::Info, "PHYS",
        "Linked composable PPABP addon on comp=0x%llX tag=%s class=%s",
        static_cast<unsigned long long>(comp), tag_name.c_str(), anim_bp_class_path.c_str());
    return reinterpret_cast<UeAnimInstanceHandle>(anim_cls);
}

void SpfUe54LiveBridge::UnlinkPostProcessAnimGraphByTag(UeComponentHandle comp, const std::string& tag_name) {
    if (comp == 0 || tag_name.empty() || !IsComponentAlive(comp)) return;
    void* pp_inst = GetPostProcessAnimInstance(comp);
    if (!pp_inst || !refl_.IsObjectAlive(pp_inst)) return;
    const UeFName tag_fn = refl_.MakeFName(tag_name);
    if (tag_fn.IsNone()) return;
    InvokeReflectedFunction(pp_inst, "LinkAnimGraphByTag", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"InTag", "Tag"})) {
                std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &tag_fn, sizeof(UeFName));
            } else if (ParamNameMatches(p.name, {"InClass", "Class"})) {
                Ue54ReflectionReader::WritePtrParam(buf, p, nullptr);
            }
        }
    });
    InvalidateComponentAnimCache(comp);
}

bool SpfUe54LiveBridge::IsAuthorPpabpActiveOnComponent(
    UeComponentHandle comp, UeAnimInstanceHandle expected_cls) const {
    if (comp == 0 || expected_cls == 0) return false;
    void* pp = GetPostProcessAnimInstancePtr(comp);
    if (!pp || !refl_.IsObjectAlive(pp)) return false;
    return IsObjectClassOrDerivedFrom(pp, reinterpret_cast<const void*>(expected_cls));
}

void SpfUe54LiveBridge::SetDisablePostProcessBlueprint(UeComponentHandle comp, bool disable) {
    if (comp == 0 || !IsComponentAlive(comp)) return;
    void* obj = reinterpret_cast<void*>(comp);

    bool cur_val = !disable;
    const bool got_cur = InvokeReflectedFunction(
        obj, "GetDisablePostProcessBlueprint", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    cur_val = Ue54ReflectionReader::ReadBoolParam(buf, p);
                    break;
                }
            }
        });
    if (got_cur) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto it = saved_disable_ppabp_.find(comp);
        if (it == saved_disable_ppabp_.end() || refl_.ResolveWeak(it->second.comp_weak) != obj) {
            saved_disable_ppabp_[comp] = {refl_.MakeWeak(obj), cur_val};
        }
    }
    if (!got_cur || cur_val != disable) {
        InvokeReflectedFunction(obj, "SetDisablePostProcessBlueprint", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"bInDisablePostProcess", "InDisablePostProcess"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, disable);
                }
            }
        });
    }

    // Silver Palace gate fallback (late-attach / F10 hot-reload ONLY):
    // Normal spawns already received bNeedInitPostProcessAnimInstance=1 in Pre-Hook BEFORE InitAnim!
    // If this component was already alive before attach/hot-reload with PostProcessAnimInstance==nullptr,
    // attempt a single LinkedInstances-guarded native reinit.
    if (!disable && GetPostProcessAnimInstance(comp) == nullptr) {
        (void)TryLateUnlockAndInitPpabp(comp, "SetDisablePostProcessBlueprint", true);
    }
}

bool SpfUe54LiveBridge::EnsurePostProcessAnimInitializedIfNotDisabled(UeComponentHandle comp) {
    if (comp == 0 || !IsComponentAlive(comp)) return false;
    if (GetPostProcessAnimInstance(comp) != nullptr) return true;
    void* obj = reinterpret_cast<void*>(comp);
    const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(obj);
    if (lay.need_init_pp_off == UINT32_MAX) return false;

    // Respect bDisablePostProcessBlueprint strictly: if game explicitly disabled PPABP, do NOT unlock!
    bool cur_disable_pp = false;
    const bool got_dpp = InvokeReflectedFunction(
        obj, "GetDisablePostProcessBlueprint", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    cur_disable_pp = Ue54ReflectionReader::ReadBoolParam(buf, p);
                    break;
                }
            }
        });
    if (!got_dpp && lay.disable_pp_off != UINT32_MAX) {
        const BoolBitSpec dbs{lay.disable_pp_bool.byte_off, lay.disable_pp_bool.byte_mask, lay.disable_pp_bool.field_mask};
        cur_disable_pp = ReadBoolBitSpec(obj, lay.disable_pp_off, dbs);
    }
    if (cur_disable_pp) return false;
    return TryLateUnlockAndInitPpabp(comp, "EnsurePpabpIfNotDisabled", true);
}

void SpfUe54LiveBridge::RestoreSavedNeedInitPpabpMemoryOnly() {
    std::vector<std::pair<void*, bool>> to_restore;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        to_restore.reserve(saved_need_init_pp_.size());
        for (const auto& [_, rec] : saved_need_init_pp_) {
            if (void* alive = refl_.ResolveWeak(rec.comp_weak)) {
                to_restore.emplace_back(alive, rec.orig_need_init);
            }
        }
        saved_need_init_pp_.clear();
        RebuildSavedNeedInitBloomLocked();
        need_init_reinit_attempted_.clear();
        prehook_need_init_logged_.clear();
    }
    for (const auto& [obj, orig_val] : to_restore) {
        if (!IsFastUserPtr(obj) || !refl_.IsObjectAlive(obj)) continue;
        const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(obj);
        if (lay.need_init_pp_off == UINT32_MAX) continue;
        const BoolBitSpec nbs{lay.need_init_pp_bool.byte_off, lay.need_init_pp_bool.byte_mask, lay.need_init_pp_bool.field_mask};
        WriteBoolBitSpec(obj, lay.need_init_pp_off, nbs, orig_val);
    }
}

bool SpfUe54LiveBridge::PreHookNeedsWorkFast(void* comp_obj, void* incoming_mesh_asset) const {
    if (!comp_obj || !IsFastUserPtr(comp_obj)) return false;
    // 1) Lock-free 4096-bit 2-hash bloom: if this pooled component may have a saved override, enter slow path!
    if (HasSavedNeedInitForCompFast(comp_obj)) {
        return true;
    }
    // 2) Not in saved_need_init_pp_: we only ever need work if incoming_mesh has a baked PPABP,
    //    component has bNeedInitPostProcessAnimInstance == false, and component is NOT a LeaderPose follower!
    if (!incoming_mesh_asset || !IsFastUserPtr(incoming_mesh_asset)) return false;
    const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(comp_obj);
    if (lay.need_init_pp_off == UINT32_MAX) return false;
    const BoolBitSpec nbs{lay.need_init_pp_bool.byte_off, lay.need_init_pp_bool.byte_mask, lay.need_init_pp_bool.field_mask};
    if (ReadBoolBitSpec(comp_obj, lay.need_init_pp_off, nbs)) return false;
    if (lay.leader_pose_off != UINT32_MAX) {
        if (ReadAt<int32_t>(comp_obj, lay.leader_pose_off) >= 0 &&
            ReadAt<int32_t>(comp_obj, lay.leader_pose_off + 4u) > 0) {
            return false;
        }
    }
    const CachedSkelMeshLayout sk_lay = GetOrBuildSkelMeshLayout(incoming_mesh_asset);
    if (sk_lay.ppabp_prop_off == UINT32_MAX) return false;
    void* baked = ReadAt<void*>(incoming_mesh_asset, sk_lay.ppabp_prop_off);
    return baked != nullptr && IsFastUserPtr(baked);
}

void SpfUe54LiveBridge::PreHookRestoreNeedInitPpabp(void* comp_obj) {
    if (!comp_obj || saved_need_init_count_.load(std::memory_order_relaxed) == 0) return;
    const UeComponentHandle comp = reinterpret_cast<UeComponentHandle>(comp_obj);
    bool had_saved = false;
    bool orig_need_init = false;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = saved_need_init_pp_.find(comp); it != saved_need_init_pp_.end()) {
            if (refl_.ResolveWeak(it->second.comp_weak) == comp_obj) {
                had_saved = true;
                orig_need_init = it->second.orig_need_init;
            }
            saved_need_init_pp_.erase(it);
            RebuildSavedNeedInitBloomLocked();
        }
        need_init_reinit_attempted_.erase(comp);
        prehook_need_init_logged_.erase(comp);
    }
    if (!had_saved || !IsFastUserPtr(comp_obj) || !refl_.IsObjectAlive(comp_obj)) return;
    const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(comp_obj);
    if (lay.need_init_pp_off == UINT32_MAX) return;
    const BoolBitSpec nbs{lay.need_init_pp_bool.byte_off, lay.need_init_pp_bool.byte_mask, lay.need_init_pp_bool.field_mask};
    WriteBoolBitSpec(comp_obj, lay.need_init_pp_off, nbs, orig_need_init);
}

bool SpfUe54LiveBridge::PreHookSyncNeedInitPpabp(
    void* comp_obj,
    void* incoming_mesh_asset,
    const SpfStateStore& store,
    const ExprEvalContext& env_ctx) {
    if (!comp_obj || !IsFastUserPtr(comp_obj) || !refl_.IsObjectAlive(comp_obj)) return false;
    if (store.IsGlobalPaused()) {
        PreHookRestoreNeedInitPpabp(comp_obj);
        return false;
    }
    const bool any_saved = HasAnySavedNeedInitPpabpFast();
    const bool has_consumers = store.HasAuthorPhysicsLayers() || store.HasPhysicsRules();
    if (!any_saved && !has_consumers) return false;

    const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(comp_obj);
    if (lay.need_init_pp_off == UINT32_MAX) return false;

    bool has_leader = false;
    if (lay.leader_pose_off != UINT32_MAX) {
        has_leader = (ReadAt<int32_t>(comp_obj, lay.leader_pose_off) >= 0 &&
                      ReadAt<int32_t>(comp_obj, lay.leader_pose_off + 4u) > 0);
    }

    // Fast path: if follower mesh, incoming mesh is null, or has NO baked PostProcessAnimBlueprint, skip
    // (and restore original false if this pooled SceneNPCActor was previously unlocked for a matched mesh!).
    void* baked_ppabp_cls = nullptr;
    if (!has_leader && has_consumers && incoming_mesh_asset && IsFastUserPtr(incoming_mesh_asset) && refl_.IsObjectAlive(incoming_mesh_asset)) {
        const CachedSkelMeshLayout sk_lay = GetOrBuildSkelMeshLayout(incoming_mesh_asset);
        if (sk_lay.ppabp_prop_off != UINT32_MAX) {
            void* p = ReadAt<void*>(incoming_mesh_asset, sk_lay.ppabp_prop_off);
            if (IsFastUserPtr(p) && refl_.IsObjectAlive(p)) baked_ppabp_cls = p;
        }
    }

    bool want_unlock = false;
    const char* unlock_reason = "none";
    std::string short_name;

    if (baked_ppabp_cls) {
        std::string norm_path;
        if (ResolveAssetPathInfoFast(incoming_mesh_asset, &norm_path, &short_name, nullptr)) {
            const auto matches = store.MatchMesh(norm_path, short_name);
            // Respect author [PhysicsLayer*] when= conditions & live enable toggles!
            for (const ModProgram* mp : matches) {
                if (!mp || mp->physics_layers.empty()) continue;
                SectionAppearanceState app;
                if (store.EvaluateAppearance(mp->mod_id, env_ctx, app, false, kDomPhysics)) {
                    for (const auto& decl : mp->physics_layers) {
                        if (decl.ppabp_path.empty()) continue;
                        const auto eit = app.physics_enabled.find(decl.id);
                        if (eit == app.physics_enabled.end() || eit->second) {
                            want_unlock = true;
                            unlock_reason = "author_ppabp";
                            break;
                        }
                    }
                }
                if (want_unlock) break;
            }
            if (!want_unlock && store.HasPhysicsRules()) {
                // O(1) cached class check: only inspect bones if this baked PPABP actually contains
                // native KawaiiPhysics/AnimDynamics nodes or LinkedAnimGraph sub-instances.
                std::vector<uint32_t> linked_offs;
                const auto pnodes = GetOrBuildAnimClassPhysicsNodes(baked_ppabp_cls, &linked_offs);
                if (!pnodes.empty() || !linked_offs.empty()) {
                    const std::string primary_mod = matches.empty() ? std::string{} : matches.front()->mod_id;
                    auto rules = store.EvaluateActiveNativePhysicsRules(env_ctx, primary_mod);
                    if (matches.size() > 1) {
                        std::unordered_set<std::string> seen;
                        for (const auto& r : rules) seen.insert(r.mod_id + "\n" + r.rule_id);
                        for (size_t i = 1; i < matches.size(); ++i) {
                            auto extra = store.EvaluateActiveNativePhysicsRules(env_ctx, matches[i]->mod_id);
                            for (auto& r : extra) {
                                if (seen.insert(r.mod_id + "\n" + r.rule_id).second) rules.push_back(std::move(r));
                            }
                        }
                    }
                    if (!rules.empty()) {
                        // O(1) per-asset bone-match cache keyed by (mesh_asset, store_gen, active_rules_hash):
                        // 50 town NPCs sharing 5 meshes evaluate bone globs only ONCE per unique mesh asset!
                        const uint64_t cur_gen = store.Generation();
                        uint64_t rules_hash = 14695981039346656037ULL;
                        auto hash_str = [&](std::string_view sv) {
                            for (char c : sv) {
                                rules_hash ^= static_cast<uint8_t>(c);
                                rules_hash *= 1099511628211ULL;
                            }
                            rules_hash ^= 0xFFu;
                            rules_hash *= 1099511628211ULL;
                        };
                        for (const auto& r : rules) {
                            hash_str(r.mod_id);
                            hash_str(r.rule_id);
                        }

                        bool cache_hit = false;
                        bool cached_matched = false;
                        {
                            std::lock_guard<std::mutex> lk(cache_mu_);
                            if (auto cit = prehook_bone_match_cache_.find(incoming_mesh_asset);
                                cit != prehook_bone_match_cache_.end()) {
                                if (refl_.ResolveWeak(cit->second.asset_weak) == incoming_mesh_asset &&
                                    cit->second.store_gen == cur_gen &&
                                    cit->second.rules_hash == rules_hash) {
                                    cache_hit = true;
                                    cached_matched = cit->second.matched;
                                }
                            }
                        }

                        if (cache_hit) {
                            if (cached_matched) {
                                want_unlock = true;
                                unlock_reason = "native_physics";
                            }
                        } else {
                            bool any_tag_or_nonbody = false;
                            for (const auto& r : rules) {
                                if (!r.kawaii_tag_patterns.empty()) {
                                    any_tag_or_nonbody = true;
                                    break;
                                }
                            }
                            bool skip_non_body = false;
                            if (!any_tag_or_nonbody && IsNonBodyPartMeshShortName(short_name)) {
                                skip_non_body = true;
                                for (const auto& r : rules) {
                                    for (const auto& pat : r.bone_match_patterns) {
                                        if (pat.empty() || pat[0] == '!') continue;
                                        if (pat == "*" || pat == "**") { skip_non_body = false; break; }
                                        const std::string low = ToLowerAscii(pat);
                                        for (const char* tok : {"hair", "pigtail", "bang", "ponytail", "hat", "head", "ear", "tail", "ribbon", "skirt", "cloth", "cape", "acc", "shoe", "glove"}) {
                                            if (low.find(tok) != std::string::npos) { skip_non_body = false; break; }
                                        }
                                        if (!skip_non_body) break;
                                    }
                                    if (!skip_non_body) break;
                                }
                            }
                            if (!skip_non_body) {
                                if (any_tag_or_nonbody) {
                                    want_unlock = true;
                                    unlock_reason = "native_physics_tag";
                                } else {
                                    const auto bone_paths = GetAssetBonePathsPureMemory(incoming_mesh_asset);
                                    for (const auto& r : rules) {
                                        if (r.bone_match_patterns.empty()) continue;
                                        for (const auto& bp : bone_paths) {
                                            if (MatchBonePatternList(bp, r.bone_match_patterns)) {
                                                want_unlock = true;
                                                unlock_reason = "native_physics";
                                                break;
                                            }
                                        }
                                        if (want_unlock) break;
                                    }
                                }
                            }
                            std::lock_guard<std::mutex> lk(cache_mu_);
                            if (prehook_bone_match_cache_.size() >= 512u) EvictHalfMap(prehook_bone_match_cache_);
                            prehook_bone_match_cache_[incoming_mesh_asset] = {
                                refl_.MakeWeak(incoming_mesh_asset), cur_gen, rules_hash, want_unlock};
                        }
                    }
                }
            }
        }
    }

    const UeComponentHandle comp = reinterpret_cast<UeComponentHandle>(comp_obj);
    const BoolBitSpec nbs{lay.need_init_pp_bool.byte_off, lay.need_init_pp_bool.byte_mask, lay.need_init_pp_bool.field_mask};
    if (want_unlock) {
        if (!ReadBoolBitSpec(comp_obj, lay.need_init_pp_off, nbs)) {
            bool log_now = false;
            {
                std::lock_guard<std::mutex> lk(cache_mu_);
                auto it = saved_need_init_pp_.find(comp);
                if (it == saved_need_init_pp_.end() || refl_.ResolveWeak(it->second.comp_weak) != comp_obj) {
                    saved_need_init_pp_[comp] = {refl_.MakeWeak(comp_obj), false};
                    AddSavedNeedInitBloomLocked(comp);
                }
                need_init_reinit_attempted_.erase(comp);
                if (prehook_need_init_logged_.size() >= 2048u) {
                    for (auto dit = prehook_need_init_logged_.begin(); dit != prehook_need_init_logged_.end(); ) {
                        if (!refl_.ResolveWeak(dit->second)) dit = prehook_need_init_logged_.erase(dit);
                        else ++dit;
                    }
                    if (prehook_need_init_logged_.size() >= 2048u) EvictHalfMap(prehook_need_init_logged_);
                }
                auto [dit, inserted] = prehook_need_init_logged_.emplace(comp, refl_.MakeWeak(comp_obj));
                if (inserted) {
                    log_now = true;
                } else if (refl_.ResolveWeak(dit->second) != comp_obj) {
                    dit->second = refl_.MakeWeak(comp_obj);
                    log_now = true;
                }
            }
            WriteBoolBitSpec(comp_obj, lay.need_init_pp_off, nbs, true);
            if (log_now) {
                SpfLogger::Instance().Log(
                    LogLevel::Info, "PHYS",
                    "Pre-hook unlocked bNeedInitPostProcessAnimInstance=1 before InitAnim on comp=0x%llX mesh=%s reason=%s",
                    static_cast<unsigned long long>(comp), short_name.c_str(), unlock_reason);
            }
            return true;
        }
        return false;
    }

    // Incoming mesh does NOT require PPABP unlock: if this pooled SceneNPCActor was previously
    // unlocked by SPF for another character, restore false BEFORE orig(...) runs (zero pool pollution!).
    if (any_saved) {
        PreHookRestoreNeedInitPpabp(comp_obj);
    }
    return false;
}

bool SpfUe54LiveBridge::TryLateUnlockAndInitPpabp(
    UeComponentHandle comp,
    const char* caller_tag,
    bool require_need_init_flag_flip,
    bool* out_reinit_invoked,
    int* out_need_init_before,
    int* out_need_init_after) {
    if (out_reinit_invoked) *out_reinit_invoked = false;
    if (comp == 0 || !IsComponentAlive(comp)) return false;
    if (GetPostProcessAnimInstance(comp) != nullptr) return true;

    void* obj = reinterpret_cast<void*>(comp);
    const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(obj);
    const bool has_need_init_prop = (lay.need_init_pp_off != UINT32_MAX);
    if (require_need_init_flag_flip && !has_need_init_prop) return false;

    // Only attempt late unlock if the mesh actually has a baked PostProcessAnimBlueprint.
    if (refl_.Profile().skinned_mesh_asset != 0) {
        void* mesh_asset = ReadAt<void*>(obj, refl_.Profile().skinned_mesh_asset);
        if (!mesh_asset || !IsFastUserPtr(mesh_asset) || !refl_.IsObjectAlive(mesh_asset)) return false;
        const CachedSkelMeshLayout sk_lay = GetOrBuildSkelMeshLayout(mesh_asset);
        if (sk_lay.ppabp_prop_off == UINT32_MAX) return false;
        void* baked_cls = ReadAt<void*>(mesh_asset, sk_lay.ppabp_prop_off);
        if (!baked_cls || !IsFastUserPtr(baked_cls) || !refl_.IsObjectAlive(baked_cls)) return false;
    }

    const BoolBitSpec nbs{lay.need_init_pp_bool.byte_off, lay.need_init_pp_bool.byte_mask, lay.need_init_pp_bool.field_mask};
    const bool cur_need_init = has_need_init_prop ? ReadBoolBitSpec(obj, lay.need_init_pp_off, nbs) : true;
    if (has_need_init_prop) {
        if (out_need_init_before) *out_need_init_before = cur_need_init ? 1 : 0;
        if (out_need_init_after) *out_need_init_after = cur_need_init ? 1 : 0;
    }
    if (require_need_init_flag_flip && cur_need_init) return false;

    // Check LeaderPose & AnimationMode (must be AnimationBlueprint=0 with no LeaderPose).
    if (lay.leader_pose_off != UINT32_MAX) {
        if (ReadAt<int32_t>(obj, lay.leader_pose_off) >= 0 &&
            ReadAt<int32_t>(obj, lay.leader_pose_off + 4u) > 0) {
            return false;
        }
    }
    int32_t cur_mode = -1;
    const bool got_mode = InvokeReflectedFunction(
        obj, "GetAnimationMode", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    cur_mode = (p.element_size == 1)
                                   ? static_cast<int32_t>(ReadAt<uint8_t>(buf, p.offset))
                                   : static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(buf, p));
                    break;
                }
            }
        });
    if (!got_mode && lay.anim_mode_off != UINT32_MAX) {
        cur_mode = static_cast<int32_t>(ReadAt<uint8_t>(obj, lay.anim_mode_off));
    }
    if (cur_mode != 0) return false;

    // Safety guard #1: NEVER call SetAnimationMode(0, true) if the component has active LinkedInstances
    // (UE's InitializeAnimScriptInstance(true) calls ResetLinkedAnimInstances(), which would wipe combat/weapon layers!).
    if (lay.linked_instances_off != UINT32_MAX) {
        const int32_t linked_num = ReadAt<int32_t>(obj, lay.linked_instances_off + 8u);
        if (linked_num > 0) {
            bool log_skip = false;
            {
                std::lock_guard<std::mutex> lk(cache_mu_);
                auto it = need_init_reinit_attempted_.find(comp);
                if (it == need_init_reinit_attempted_.end() || refl_.ResolveWeak(it->second) != obj) {
                    need_init_reinit_attempted_[comp] = refl_.MakeWeak(obj);
                    log_skip = true;
                }
            }
            if (log_skip) {
                SpfLogger::Instance().Log(
                    LogLevel::Info, "PHYS",
                    "Skipped late SetAnimationMode fallback on comp=0x%llX (%s): active LinkedInstances=%d",
                    static_cast<unsigned long long>(comp), caller_tag ? caller_tag : "late", linked_num);
            }
            return false;
        }
    }

    // Safety guard #2: Single-shot per component-mesh binding (prevents repeated T-Pose reinit loops!).
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto it = need_init_reinit_attempted_.find(comp);
        if (it != need_init_reinit_attempted_.end() && refl_.ResolveWeak(it->second) == obj) {
            return false;
        }
        need_init_reinit_attempted_[comp] = refl_.MakeWeak(obj);
        if (!cur_need_init) {
            auto sit = saved_need_init_pp_.find(comp);
            if (sit == saved_need_init_pp_.end() || refl_.ResolveWeak(sit->second.comp_weak) != obj) {
                saved_need_init_pp_[comp] = {refl_.MakeWeak(obj), false};
                AddSavedNeedInitBloomLocked(comp);
            }
        }
    }

    if (has_need_init_prop && !cur_need_init) {
        WriteBoolBitSpec(obj, lay.need_init_pp_off, nbs, true);
        if (out_need_init_after) *out_need_init_after = ReadBoolBitSpec(obj, lay.need_init_pp_off, nbs) ? 1 : 0;
    }

    const bool reinit_ok = InvokeReflectedFunction(
        obj, "SetAnimationMode",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InAnimationMode", "AnimationMode"})) {
                    if (p.element_size == 1) WriteAt<uint8_t>(buf, p.offset, 0u);
                    else Ue54ReflectionReader::WriteIntParam(buf, p, 0);
                } else if (ParamNameMatches(p.name, {"bForceInitAnimScriptInstance", "ForceInitAnimScriptInstance"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                }
            }
        });
    if (out_reinit_invoked) *out_reinit_invoked = reinit_ok;
    if (!reinit_ok) return false;

    InvalidateComponentAnimCache(comp);
    void* pp_now = GetPostProcessAnimInstance(comp);
    SpfLogger::Instance().Log(
        LogLevel::Info, "PHYS",
        "Late fallback unlocked bNeedInitPostProcessAnimInstance=%d->%d & reinitialized PPABP on comp=0x%llX (%s) -> pp=%s",
        has_need_init_prop ? (cur_need_init ? 1 : 0) : -1,
        has_need_init_prop ? (ReadBoolBitSpec(obj, lay.need_init_pp_off, nbs) ? 1 : 0) : -1,
        static_cast<unsigned long long>(comp), caller_tag ? caller_tag : "late",
        pp_now ? refl_.GetClassName(pp_now).c_str() : "none");
    return pp_now != nullptr;
}

void SpfUe54LiveBridge::RestoreDisablePostProcessBlueprint(UeComponentHandle comp) {
    if (comp == 0) return;
    void* obj = reinterpret_cast<void*>(comp);
    bool had_saved = false;
    bool orig_val = false;
    bool had_saved_need_init = false;
    bool orig_need_init = true;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = saved_disable_ppabp_.find(comp); it != saved_disable_ppabp_.end()) {
            if (refl_.ResolveWeak(it->second.comp_weak) == obj) {
                had_saved = true;
                orig_val = it->second.orig_disabled;
            }
            saved_disable_ppabp_.erase(it);
        }
        if (auto nit = saved_need_init_pp_.find(comp); nit != saved_need_init_pp_.end()) {
            if (refl_.ResolveWeak(nit->second.comp_weak) == obj) {
                had_saved_need_init = true;
                orig_need_init = nit->second.orig_need_init;
            }
            saved_need_init_pp_.erase(nit);
            RebuildSavedNeedInitBloomLocked();
        }
        need_init_reinit_attempted_.erase(comp);
        prehook_need_init_logged_.erase(comp);
    }
    if (!IsComponentAlive(comp)) return;
    if (had_saved_need_init) {
        const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(obj);
        if (lay.need_init_pp_off != UINT32_MAX) {
            const BoolBitSpec nbs{lay.need_init_pp_bool.byte_off, lay.need_init_pp_bool.byte_mask, lay.need_init_pp_bool.field_mask};
            WriteBoolBitSpec(obj, lay.need_init_pp_off, nbs, orig_need_init);
        }
    }
    if (!had_saved) return;
    InvokeReflectedFunction(obj, "SetDisablePostProcessBlueprint", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"bInDisablePostProcess", "InDisablePostProcess"})) {
                Ue54ReflectionReader::WriteBoolParam(buf, p, orig_val);
            }
        }
    });
}

bool SpfUe54LiveBridge::ReinitPostProcessAnimInstance(UeComponentHandle comp) {
    if (comp == 0 || !refl_.Symbols().process_event || !IsComponentAlive(comp)) return false;
    void* obj = reinterpret_cast<void*>(comp);

    // Strictly query TRUE PostProcessAnimInstance (NEVER fall back to GetMainAnimInstance!).
    void* old_anim = nullptr;
    InvokeReflectedFunction(
        obj, "GetPostProcessInstance", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    old_anim = Ue54ReflectionReader::ReadPtrParam(buf, p);
                    break;
                }
            }
        });
    if (!old_anim || !refl_.IsObjectAlive(old_anim)) return false;
    const void* anim_cls = refl_.GetObjectClass(old_anim);
    if (!anim_cls || !refl_.IsObjectAlive(const_cast<void*>(anim_cls))) return false;

    void* cur_override = nullptr;
    uint32_t ov_off = 0;
    if (refl_.FindPropertyOffset(obj, "OverridePostProcessAnimBP", ov_off, nullptr, false)) {
        cur_override = ReadAt<void*>(obj, ov_off);
    }

    auto call_set_override = [&](void* cls_ptr, bool reinit) -> bool {
        return InvokeReflectedFunction(obj, "SetOverridePostProcessAnimBP", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InPostProcessAnimBlueprint", "PostProcessAnimBlueprint"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, cls_ptr);
                } else if (ParamNameMatches(p.name, {"ReinitAnimInstances", "bReinitAnimInstances"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, reinit);
                }
            }
        });
    };

    // UE 5.4 early-outs if InPostProcessAnimBlueprint == OverridePostProcessAnimBP: toggle via nullptr when equal!
    if (cur_override == anim_cls) {
        call_set_override(nullptr, false);
    }
    const bool used_set_override = call_set_override(const_cast<void*>(anim_cls), true);
    bool ok = used_set_override;
    if (used_set_override) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (saved_override_ppabp_.find(comp) == saved_override_ppabp_.end()) {
            SavedOverridePpabp rec;
            rec.comp_weak = refl_.MakeWeak(obj);
            if (cur_override && refl_.IsObjectAlive(cur_override)) {
                rec.orig_override_cls_weak = refl_.MakeWeak(cur_override);
            }
            saved_override_ppabp_[comp] = rec;
        }
    }
    if (!ok) {
        // Stock UE 5.4 fallback when SetOverridePostProcessAnimBP is absent:
        // SetAnimationMode(EAnimationMode::AnimationBlueprint, true) calls InitializeAnimScriptInstance(true).
        // Safety guard: NEVER call SetAnimationMode(0, true) when LinkedInstances is non-empty (would wipe weapon/combat layers!).
        const CachedCompAnimLayout anim_lay = GetOrBuildCompAnimLayout(obj);
        bool has_linked = false;
        if (anim_lay.linked_instances_off != UINT32_MAX) {
            const int32_t linked_num = ReadAt<int32_t>(obj, anim_lay.linked_instances_off + 8u);
            has_linked = (linked_num > 0);
        }
        int32_t cur_mode = -1;
        const bool got_mode = !has_linked && InvokeReflectedFunction(
            obj, "GetAnimationMode", nullptr,
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        cur_mode = (p.element_size == 1)
                                       ? static_cast<int32_t>(ReadAt<uint8_t>(buf, p.offset))
                                       : static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(buf, p));
                        break;
                    }
                }
            });
        if (got_mode && cur_mode == 0) {
            ok = InvokeReflectedFunction(
                obj, "SetAnimationMode",
                [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                    for (const auto& p : ps) {
                        if (ParamNameMatches(p.name, {"InAnimationMode", "AnimationMode"})) {
                            if (p.element_size == 1) WriteAt<uint8_t>(buf, p.offset, 0u);
                            else Ue54ReflectionReader::WriteIntParam(buf, p, 0);
                        } else if (ParamNameMatches(p.name, {"bForceInitAnimScriptInstance", "ForceInitAnimScriptInstance"})) {
                            Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                        }
                    }
                });
        }
    }
    InvalidateComponentAnimCache(comp);

    // Immediately restore temporary CDO ExcludeBones unlock after this component's instance has been
    // constructed, so no other character/NPC sharing this AnimBP class inherits a mutated shared CDO!
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        RestoreCdoExcludedBonesOnlyLocked();
        if (ok && old_anim) {
            for (auto it = native_phys_backups_.begin(); it != native_phys_backups_.end(); ) {
                if (refl_.ResolveWeak(it->second.anim_inst_weak) == old_anim) {
                    it = native_phys_backups_.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    if (ok) {
        SpfLogger::Instance().Log(
            LogLevel::Info, "PHYSICS",
            "Live hot-rebuilt PostProcessAnimInstance on comp=0x%llX (%s) to apply the updated bone filter",
            static_cast<unsigned long long>(comp), refl_.GetObjectName(anim_cls).c_str());
    }
    return ok;
}

void* SpfUe54LiveBridge::GetPostProcessAnimInstancePtr(UeComponentHandle comp) const {
    return const_cast<SpfUe54LiveBridge*>(this)->GetPostProcessAnimInstance(comp);
}

void SpfUe54LiveBridge::ResetSecondaryDynamics(UeAnimInstanceHandle inst) {
    void* obj = reinterpret_cast<void*>(inst);
    InvokeReflectedFunction(obj, "ResetDynamics", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"InTeleportType"})) {
                Ue54ReflectionReader::WriteIntParam(buf, p, kTeleportResetPhysics);
            }
        }
    });
}

bool SpfUe54LiveBridge::TryReadRefSkeletonBonePaths(
    void* mesh_asset,
    std::vector<std::string>& out) const {
    out.clear();
    if (!mesh_asset || !refl_.IsObjectAlive(mesh_asset)) return false;

    struct RawTArrayHeader {
        const uint8_t* data = nullptr;
        int32_t num = 0;
        int32_t max_n = 0;
    };
    struct RawMeshBoneInfo {
        UeFName name{};
        int32_t parent_index = -1;
    };

    auto try_extract_from_tarray = [&](const uint8_t* arr_addr, uint32_t elem_stride) -> bool {
        if (elem_stride < sizeof(RawMeshBoneInfo) || elem_stride > 48u) return false;
        RawTArrayHeader hdr{};
        if (!SafeReadMemRaw(arr_addr, &hdr, sizeof(hdr))) return false;
        if (!IsFastUserPtr(hdr.data) || hdr.num <= 0 || hdr.num > 1024 || hdr.num > hdr.max_n) return false;

        const int32_t limit = std::min<int32_t>(hdr.num, 512);
        std::vector<std::string> bone_names(static_cast<size_t>(limit));
        std::vector<int32_t> parents(static_cast<size_t>(limit), -1);
        std::unordered_map<std::string, UeFName> bone_fnames;
        bone_fnames.reserve(static_cast<size_t>(limit));
        int32_t non_root_parents = 0;

        for (int32_t bi = 0; bi < limit; ++bi) {
            RawMeshBoneInfo info{};
            if (!SafeReadMemRaw(
                    hdr.data + static_cast<size_t>(bi) * static_cast<size_t>(elem_stride),
                    &info, sizeof(info))) {
                return false;
            }
            if (bi == 0) {
                if (info.parent_index != -1) return false;
            } else {
                if (info.parent_index < -1 || info.parent_index >= bi) return false;
                if (info.parent_index >= 0) ++non_root_parents;
            }
            const std::string bn = refl_.ResolveFName(info.name);
            if (bn.empty() || bn.size() > 192u || EqualsIgnoreCase(bn, "None")) return false;
            for (unsigned char c : bn) {
                if (c < 0x20u || c == 0x7Fu) return false;
            }
            bone_names[static_cast<size_t>(bi)] = bn;
            parents[static_cast<size_t>(bi)] = info.parent_index;
            refl_.RememberFName(bn, info.name);
            bone_fnames[ToLowerAscii(bn)] = info.name;
        }
        if (limit > 1 && non_root_parents == 0) return false;

        out.clear();
        out.reserve(static_cast<size_t>(limit));
        for (int32_t bi = 0; bi < limit; ++bi) {
            std::vector<std::string> chain;
            int32_t cur = bi;
            for (int guard = 0; cur >= 0 && cur < limit && guard < 64; ++guard) {
                chain.push_back(bone_names[static_cast<size_t>(cur)]);
                cur = parents[static_cast<size_t>(cur)];
            }
            std::reverse(chain.begin(), chain.end());
            std::string full;
            for (size_t ci = 0; ci < chain.size(); ++ci) {
                if (ci > 0) full.push_back('/');
                full += chain[ci];
            }
            out.push_back(std::move(full));
        }
        if (!out.empty() && !bone_fnames.empty()) {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (mesh_bone_fnames_cache_.size() >= 512u) EvictHalfMap(mesh_bone_fnames_cache_);
            mesh_bone_fnames_cache_[mesh_asset] = {refl_.MakeWeak(mesh_asset), std::move(bone_fnames)};
        }
        return !out.empty();
    };

    auto probe_object_ref_skeleton = [&](void* target_obj, const char* start_prop, const char* end_prop) -> bool {
        if (!target_obj || !refl_.IsObjectAlive(target_obj)) return false;
        const void* cls = refl_.GetObjectClass(target_obj);
        if (!cls) return false;

        uint32_t cached_off = UINT32_MAX;
        uint32_t cached_stride = 0;
        bool has_cached_layout = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            auto it = ref_skel_layout_cache_.find(cls);
            if (it != ref_skel_layout_cache_.end() && refl_.ResolveWeak(it->second.cls_weak) == cls) {
                has_cached_layout = true;
                cached_off = it->second.final_info_arr_off;
                cached_stride = it->second.elem_stride;
            }
        }
        if (has_cached_layout) {
            if (cached_off == UINT32_MAX) return false;
            return try_extract_from_tarray(
                static_cast<const uint8_t*>(target_obj) + cached_off,
                cached_stride);
        }

        auto cache_layout = [&](uint32_t off, uint32_t stride) {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (ref_skel_layout_cache_.size() > 256u) EvictHalfMap(ref_skel_layout_cache_);
            ref_skel_layout_cache_[cls] = {refl_.MakeWeak(cls), off, stride};
        };

        // Strategy 1: Direct reflected FinalRefBoneInfo or RefSkeleton.FinalRefBoneInfo (works in tests/custom builds)
        uint32_t direct_off = 0;
        if (const void* f = refl_.FindPropertyField(cls, "FinalRefBoneInfo", direct_off, nullptr, true)) {
            int32_t esz = 12;
            if (const void* inner = refl_.GetArrayPropertyInner(f)) {
                const int32_t e = ReadAt<int32_t>(inner, refl_.Profile().fprop_element_size);
                if (e >= 12 && e <= 48) esz = e;
            }
            if (try_extract_from_tarray(static_cast<const uint8_t*>(target_obj) + direct_off, static_cast<uint32_t>(esz))) {
                cache_layout(direct_off, static_cast<uint32_t>(esz));
                return true;
            }
        }
        if (const void* rs_f = refl_.FindPropertyField(cls, "RefSkeleton", direct_off, nullptr, true)) {
            if (const void* rs_st = refl_.GetStructPropertyStruct(rs_f)) {
                uint32_t sub_off = 0;
                if (const void* fi_f = refl_.FindPropertyField(rs_st, "FinalRefBoneInfo", sub_off, nullptr, true)) {
                    int32_t esz = 12;
                    if (const void* inner = refl_.GetArrayPropertyInner(fi_f)) {
                        const int32_t e = ReadAt<int32_t>(inner, refl_.Profile().fprop_element_size);
                        if (e >= 12 && e <= 48) esz = e;
                    }
                    const uint32_t full_off = direct_off + sub_off;
                    if (try_extract_from_tarray(static_cast<const uint8_t*>(target_obj) + full_off, static_cast<uint32_t>(esz))) {
                        cache_layout(full_off, static_cast<uint32_t>(esz));
                        return true;
                    }
                }
            }
        }

        // Strategy 2: Bounded UPROPERTY-anchored FReferenceSkeleton probe (Shipping UE 5.4 layout:
        //   +0x00 RawRefBoneInfo, +0x10 RawRefBonePose, +0x20 FinalRefBoneInfo, +0x30 FinalRefBonePose)
        uint32_t win_start = 0;
        uint32_t win_end = 0;
        if (start_prop && end_prop &&
            refl_.FindPropertyOffset(cls, start_prop, win_start, nullptr, true) &&
            refl_.FindPropertyOffset(cls, end_prop, win_end, nullptr, true) &&
            win_end > win_start + 80u && (win_end - win_start) <= 1024u) {
            // Try standard 8-byte aligned candidate offsets after the 16-byte start TArray property
            const uint32_t scan_begin = (win_start + 16u + 7u) & ~7u;
            const uint32_t scan_limit = win_end - 64u;
            for (uint32_t off = scan_begin; off <= scan_limit; off += 8u) {
                RawTArrayHeader arrs[4]{};
                if (!SafeReadMemRaw(static_cast<const uint8_t*>(target_obj) + off, arrs, sizeof(arrs))) {
                    continue;
                }
                const auto& raw_info = arrs[0];
                const auto& raw_pose = arrs[1];
                const auto& fin_info = arrs[2];
                const auto& fin_pose = arrs[3];
                if (!IsFastUserPtr(raw_info.data) || !IsFastUserPtr(raw_pose.data) ||
                    !IsFastUserPtr(fin_info.data) || !IsFastUserPtr(fin_pose.data)) {
                    continue;
                }
                if (raw_info.num <= 0 || raw_info.num > 1024 || raw_info.num > raw_info.max_n) continue;
                if (raw_pose.num != raw_info.num || raw_pose.num > raw_pose.max_n) continue;
                if (fin_info.num < raw_info.num || fin_info.num > 1024 || fin_info.num > fin_info.max_n) continue;
                if (fin_pose.num != fin_info.num || fin_pose.num > fin_pose.max_n) continue;

                // Validate FinalRefBoneInfo with Shipping stride 12B (and fallback 32B WITH_EDITORONLY_DATA)
                const uint32_t fin_off = off + 32u;
                for (uint32_t stride : {12u, 32u}) {
                    if (try_extract_from_tarray(static_cast<const uint8_t*>(target_obj) + fin_off, stride)) {
                        cache_layout(fin_off, stride);
                        return true;
                    }
                }
            }
        }

        cache_layout(UINT32_MAX, 12u);
        return false;
    };

    if (probe_object_ref_skeleton(mesh_asset, "MorphTargets", "PostProcessAnimBlueprint")) {
        return true;
    }

    // Fallback: follow USkeletalMesh::Skeleton -> USkeleton::ReferenceSkeleton
    const void* mesh_cls = refl_.GetObjectClass(mesh_asset);
    uint32_t skel_off = 0;
    if (mesh_cls && refl_.FindPropertyOffset(mesh_cls, "Skeleton", skel_off, nullptr, true)) {
        void* skel_obj = ReadAt<void*>(mesh_asset, skel_off);
        if (skel_obj && refl_.IsObjectAlive(skel_obj)) {
            if (probe_object_ref_skeleton(skel_obj, "BoneTree", "VirtualBoneGuid")) {
                return true;
            }
        }
    }
    return false;
}

std::vector<std::string> SpfUe54LiveBridge::GetAssetBonePathsPureMemory(void* mesh_asset) const {
    if (!mesh_asset || !IsFastUserPtr(mesh_asset) || !refl_.IsObjectAlive(mesh_asset)) return {};
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto cit = bone_paths_cache_.find(mesh_asset);
        if (cit != bone_paths_cache_.end()) {
            if (refl_.ResolveWeak(cit->second.asset_weak) == mesh_asset) {
                return cit->second.bones;
            }
            bone_paths_cache_.erase(cit);
        }
    }
    std::vector<std::string> fast_bones;
    if (TryReadRefSkeletonBonePaths(mesh_asset, fast_bones) && !fast_bones.empty()) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (bone_paths_cache_.size() > 512u) EvictHalfMap(bone_paths_cache_);
        bone_paths_cache_[mesh_asset] = {refl_.MakeWeak(mesh_asset), fast_bones};
        return fast_bones;
    }
    return {};
}

std::vector<std::string> SpfUe54LiveBridge::GetComponentBonePaths(UeComponentHandle comp) const {
    if (comp == 0 || !IsComponentAlive(comp)) return {};
    void* obj = reinterpret_cast<void*>(comp);

    void* asset_key = nullptr;
    if (refl_.Profile().skinned_mesh_asset != 0) {
        asset_key = ReadAt<void*>(obj, refl_.Profile().skinned_mesh_asset);
        if (asset_key && !refl_.IsObjectAlive(asset_key)) asset_key = nullptr;
        if (asset_key) {
            auto fast_bones = GetAssetBonePathsPureMemory(asset_key);
            if (!fast_bones.empty()) return fast_bones;
        }
    }

    if (!refl_.Symbols().process_event) return {};

    auto* self = const_cast<SpfUe54LiveBridge*>(this);
    bone_query_count_.fetch_add(1, std::memory_order_relaxed);
    int32_t num_bones = 0;
    if (!self->InvokeReflectedFunction(
            obj, "GetNumBones", nullptr,
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        num_bones = static_cast<int32_t>(Ue54ReflectionReader::ReadIntParam(buf, p));
                        break;
                    }
                }
            }) || num_bones <= 0) {
        return {};
    }

    const int32_t limit = std::min<int32_t>(num_bones, 512);
    std::vector<UeFName> bone_fnames(static_cast<size_t>(limit));
    std::vector<std::string> bone_names(static_cast<size_t>(limit));
    std::unordered_map<std::string, int32_t> name_to_idx;
    name_to_idx.reserve(static_cast<size_t>(limit));

    for (int32_t bi = 0; bi < limit; ++bi) {
        UeFName bn{};
        self->InvokeReflectedFunction(
            obj, "GetBoneName",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"BoneIndex"})) {
                        Ue54ReflectionReader::WriteIntParam(buf, p, bi);
                    }
                }
            },
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param && p.element_size >= static_cast<int32_t>(sizeof(UeFName))) {
                        std::memcpy(&bn, static_cast<const uint8_t*>(buf) + p.offset, sizeof(UeFName));
                        break;
                    }
                }
            });
        bone_fnames[static_cast<size_t>(bi)] = bn;
        bone_names[static_cast<size_t>(bi)] = refl_.ResolveFName(bn);
        if (!bone_names[static_cast<size_t>(bi)].empty()) {
            name_to_idx[ToLowerAscii(bone_names[static_cast<size_t>(bi)])] = bi;
        }
    }

    std::vector<int32_t> parents(static_cast<size_t>(limit), -1);
    for (int32_t bi = 0; bi < limit; ++bi) {
        if (bone_names[static_cast<size_t>(bi)].empty()) continue;
        UeFName pn{};
        self->InvokeReflectedFunction(
            obj, "GetParentBone",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"BoneName"})) {
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset,
                                    &bone_fnames[static_cast<size_t>(bi)], sizeof(UeFName));
                    }
                }
            },
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param && p.element_size >= static_cast<int32_t>(sizeof(UeFName))) {
                        std::memcpy(&pn, static_cast<const uint8_t*>(buf) + p.offset, sizeof(UeFName));
                        break;
                    }
                }
            });
        const std::string pstr = refl_.ResolveFName(pn);
        if (!pstr.empty() && !EqualsIgnoreCase(pstr, "None")) {
            auto pit = name_to_idx.find(ToLowerAscii(pstr));
            if (pit != name_to_idx.end() && pit->second != bi) parents[static_cast<size_t>(bi)] = pit->second;
        }
    }

    std::vector<std::string> out;
    out.reserve(static_cast<size_t>(limit));
    for (int32_t bi = 0; bi < limit; ++bi) {
        if (bone_names[static_cast<size_t>(bi)].empty()) continue;
        std::vector<std::string> chain;
        int32_t cur = bi;
        for (int guard = 0; cur >= 0 && cur < limit && guard < 64; ++guard) {
            chain.push_back(bone_names[static_cast<size_t>(cur)]);
            cur = parents[static_cast<size_t>(cur)];
        }
        std::reverse(chain.begin(), chain.end());
        std::string full;
        for (size_t ci = 0; ci < chain.size(); ++ci) {
            if (ci > 0) full.push_back('/');
            full += chain[ci];
        }
        out.push_back(std::move(full));
    }

    if (asset_key && !out.empty()) {
        std::unordered_map<std::string, UeFName> bone_fnames_map;
        bone_fnames_map.reserve(static_cast<size_t>(limit));
        for (int32_t bi = 0; bi < limit; ++bi) {
            if (!bone_names[static_cast<size_t>(bi)].empty() && !bone_fnames[static_cast<size_t>(bi)].IsNone()) {
                bone_fnames_map[ToLowerAscii(bone_names[static_cast<size_t>(bi)])] =
                    bone_fnames[static_cast<size_t>(bi)];
            }
        }
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (bone_paths_cache_.size() >= 512u) EvictHalfMap(bone_paths_cache_);
        bone_paths_cache_[asset_key] = {refl_.MakeWeak(asset_key), out};
        if (!bone_fnames_map.empty()) {
            if (mesh_bone_fnames_cache_.size() >= 512u) EvictHalfMap(mesh_bone_fnames_cache_);
            mesh_bone_fnames_cache_[asset_key] = {refl_.MakeWeak(asset_key), std::move(bone_fnames_map)};
        }
    }
    return out;
}

UeFName SpfUe54LiveBridge::ResolveBoneFName(void* comp_obj, const std::string& bone_name) {
    if (!comp_obj || bone_name.empty()) return UeFName{};
    const std::string low_bn = ToLowerAscii(bone_name);

    void* mesh_asset = (refl_.Profile().skinned_mesh_asset != 0)
                           ? ReadAt<void*>(comp_obj, refl_.Profile().skinned_mesh_asset)
                           : nullptr;
    if (mesh_asset && (!IsFastUserPtr(mesh_asset) || !refl_.IsObjectAlive(mesh_asset))) {
        mesh_asset = nullptr;
    }

    if (mesh_asset) {
        bool have_cache = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto it = mesh_bone_fnames_cache_.find(mesh_asset); it != mesh_bone_fnames_cache_.end()) {
                if (refl_.ResolveWeak(it->second.mesh_weak) == mesh_asset) {
                    have_cache = true;
                    if (auto bit = it->second.by_low_name.find(low_bn); bit != it->second.by_low_name.end()) {
                        return bit->second; // O(1) hit (also covers cached negative misses -> 0 GNames scans!)
                    }
                } else {
                    mesh_bone_fnames_cache_.erase(it);
                }
            }
        }
        if (!have_cache) {
            std::vector<std::string> fast_bones;
            if (TryReadRefSkeletonBonePaths(mesh_asset, fast_bones) && !fast_bones.empty()) {
                std::lock_guard<std::mutex> lk(cache_mu_);
                if (bone_paths_cache_.find(mesh_asset) == bone_paths_cache_.end()) {
                    if (bone_paths_cache_.size() >= 512u) EvictHalfMap(bone_paths_cache_);
                    bone_paths_cache_[mesh_asset] = {refl_.MakeWeak(mesh_asset), std::move(fast_bones)};
                }
                if (auto it = mesh_bone_fnames_cache_.find(mesh_asset); it != mesh_bone_fnames_cache_.end()) {
                    have_cache = true;
                    if (auto bit = it->second.by_low_name.find(low_bn); bit != it->second.by_low_name.end()) {
                        return bit->second;
                    }
                }
            }
        }
        // Fallback for custom USkeletalMeshSocket names: resolve ONCE via MakeFName, then cache BOTH hits
        // and misses per mesh so 60Hz ProjectBoneToScreenEx NEVER triggers repeated 30MB GNames linear scans!
        const UeFName resolved = refl_.MakeFName(bone_name);
        if (have_cache) {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto it = mesh_bone_fnames_cache_.find(mesh_asset); it != mesh_bone_fnames_cache_.end()) {
                if (it->second.by_low_name.size() < 1024u) {
                    it->second.by_low_name[low_bn] = resolved;
                }
            }
        }
        return resolved;
    }

    // Minimal test mocks without SkinnedAsset
    return refl_.MakeFName(bone_name);
}

bool SpfUe54LiveBridge::ProjectBoneToScreen(
    UeComponentHandle comp,
    const std::string& bone_name,
    const Vec3f& local_offset,
    BoneScreenProjection& out_proj) {
    return ProjectBoneToScreenInSpace(comp, bone_name, local_offset, "actor", out_proj);
}

bool SpfUe54LiveBridge::ProjectBoneToScreenInSpace(
    UeComponentHandle comp,
    const std::string& bone_name,
    const Vec3f& local_offset,
    std::string_view drag_space,
    BoneScreenProjection& out_proj) {
    return ProjectBoneToScreenEx(comp, bone_name, local_offset, drag_space, BoneProjectionMode::Full, out_proj);
}

bool SpfUe54LiveBridge::ProjectBoneToScreenEx(
    UeComponentHandle comp,
    const std::string& bone_name,
    const Vec3f& local_offset,
    std::string_view drag_space,
    BoneProjectionMode mode,
    BoneScreenProjection& out_proj) {
    out_proj = BoneScreenProjection{};
    if (comp == 0 || bone_name.empty() || !refl_.Symbols().process_event || !IsComponentAlive(comp)) return false;
    void* obj = reinterpret_cast<void*>(comp);

    const UeFName bn = ResolveBoneFName(obj, bone_name);
    if (bn.IsNone()) return false;

    auto read_ue_transform = [](const void* buf, const ReflectedParamInfo& p, double out_q[4], double out_t[3]) -> bool {
        if (p.element_size >= 96) {
            // UE 5.4 LWC double FTransform: Quat(32B) + Translation(32B) + Scale3D(32B)
            double d[12]{};
            std::memcpy(d, static_cast<const uint8_t*>(buf) + p.offset, sizeof(d));
            out_q[0] = d[0]; out_q[1] = d[1]; out_q[2] = d[2]; out_q[3] = d[3];
            out_t[0] = d[4]; out_t[1] = d[5]; out_t[2] = d[6];
        } else if (p.element_size >= 48) {
            float f[12]{};
            std::memcpy(f, static_cast<const uint8_t*>(buf) + p.offset, sizeof(f));
            out_q[0] = f[0]; out_q[1] = f[1]; out_q[2] = f[2]; out_q[3] = f[3];
            out_t[0] = f[4]; out_t[1] = f[5]; out_t[2] = f[6];
        } else {
            return false;
        }
        const double qlen2 = out_q[0] * out_q[0] + out_q[1] * out_q[1] + out_q[2] * out_q[2] + out_q[3] * out_q[3];
        if (!std::isfinite(qlen2) || qlen2 < 1e-10) {
            out_q[0] = 0.0; out_q[1] = 0.0; out_q[2] = 0.0; out_q[3] = 1.0;
        } else {
            const double inv_len = 1.0 / std::sqrt(qlen2);
            out_q[0] *= inv_len; out_q[1] *= inv_len; out_q[2] *= inv_len; out_q[3] *= inv_len;
        }
        return std::isfinite(out_t[0]) && std::isfinite(out_t[1]) && std::isfinite(out_t[2]);
    };

    auto rotate_by_quat = [](const double q[4], double vx, double vy, double vz, double& ox, double& oy, double& oz) {
        // Matches UE TQuat::RotateVector: t = 2 * cross(q.xyz, v); res = v + q.w * t + cross(q.xyz, t)
        const double tx = 2.0 * (q[1] * vz - q[2] * vy);
        const double ty = 2.0 * (q[2] * vx - q[0] * vz);
        const double tz = 2.0 * (q[0] * vy - q[1] * vx);
        ox = vx + q[3] * tx + (q[1] * tz - q[2] * ty);
        oy = vy + q[3] * ty + (q[2] * tx - q[0] * tz);
        oz = vz + q[3] * tz + (q[0] * ty - q[1] * tx);
    };

    auto query_socket_transform = [&](const UeFName& sock, double out_q[4], double out_t[3]) -> bool {
        bool ok_tr = false;
        const bool invoked = InvokeReflectedFunction(
            obj, "GetSocketTransform",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"InSocketName", "SocketName"})) {
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &sock, sizeof(UeFName));
                    } else if (ParamNameMatches(p.name, {"TransformSpace"})) {
                        // ERelativeTransformSpace::RTS_World == 0
                        const uint8_t rts_world = 0u;
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &rts_world, 1);
                    }
                }
            },
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        ok_tr = read_ue_transform(buf, p, out_q, out_t);
                        break;
                    }
                }
            });
        return invoked && ok_tr;
    };

    double bone_q[4] = {0.0, 0.0, 0.0, 1.0};
    double bone_t[3] = {0.0, 0.0, 0.0};
    if (!query_socket_transform(bn, bone_q, bone_t)) {
        const bool got_loc = InvokeReflectedFunction(
            obj, "GetSocketLocation",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"InSocketName", "SocketName"})) {
                        std::memcpy(static_cast<uint8_t*>(buf) + p.offset, &bn, sizeof(UeFName));
                    }
                }
            },
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        ReadUeVec3Param(buf, p, bone_t[0], bone_t[1], bone_t[2]);
                        break;
                    }
                }
            });
        if (!got_loc) return false;
    }

    // Apply local_offset in true BONE-LOCAL space (rotates cleanly with the character & bone!).
    double off_wx = 0.0, off_wy = 0.0, off_wz = 0.0;
    rotate_by_quat(
        bone_q,
        static_cast<double>(local_offset.x),
        static_cast<double>(local_offset.y),
        static_cast<double>(local_offset.z),
        off_wx, off_wy, off_wz);
    const double wx = bone_t[0] + off_wx;
    const double wy = bone_t[1] + off_wy;
    const double wz = bone_t[2] + off_wz;

    void* pc = FindPrimaryPlayerController();
    if (!pc) return false;

    auto project_point = [&](double px, double py, double pz, double& sx, double& sy) -> bool {
        bool ok_ret = false;
        const bool invoked = InvokeReflectedFunction(
            pc, "ProjectWorldLocationToScreen",
            [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (ParamNameMatches(p.name, {"WorldLocation"})) {
                        WriteUeVec3Param(buf, p, px, py, pz);
                    } else if (ParamNameMatches(p.name, {"bPlayerViewportRelative"})) {
                        Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                    }
                }
            },
            [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
                for (const auto& p : ps) {
                    if (p.is_return_param) {
                        ok_ret = Ue54ReflectionReader::ReadBoolParam(buf, p);
                    } else if (ParamNameMatches(p.name, {"ScreenLocation"})) {
                        ReadUeVec2Param(buf, p, sx, sy);
                    }
                }
            });
        return invoked && ok_ret;
    };

    double sx0 = 0.0, sy0 = 0.0;
    if (!project_point(wx, wy, wz, sx0, sy0)) return false;

    out_proj.world_pos = {static_cast<float>(wx), static_cast<float>(wy), static_cast<float>(wz)};
    out_proj.screen_x = static_cast<float>(sx0);
    out_proj.screen_y = static_cast<float>(sy0);
    {
        double bax[3]{1.0, 0.0, 0.0}, bay[3]{0.0, 1.0, 0.0}, baz[3]{0.0, 0.0, 1.0};
        rotate_by_quat(bone_q, 1.0, 0.0, 0.0, bax[0], bax[1], bax[2]);
        rotate_by_quat(bone_q, 0.0, 1.0, 0.0, bay[0], bay[1], bay[2]);
        rotate_by_quat(bone_q, 0.0, 0.0, 1.0, baz[0], baz[1], baz[2]);
        out_proj.has_bone_frame = true;
        out_proj.bone_origin = {static_cast<float>(bone_t[0]), static_cast<float>(bone_t[1]), static_cast<float>(bone_t[2])};
        out_proj.bone_axis_x = {static_cast<float>(bax[0]), static_cast<float>(bax[1]), static_cast<float>(bax[2])};
        out_proj.bone_axis_y = {static_cast<float>(bay[0]), static_cast<float>(bay[1]), static_cast<float>(bay[2])};
        out_proj.bone_axis_z = {static_cast<float>(baz[0]), static_cast<float>(baz[1]), static_cast<float>(baz[2])};
    }

    // Fast 2-ProcessEvent tier for capsule bone_b endpoint (never needs Jacobian or component transform).
    if (mode == BoneProjectionMode::ScreenPointOnly) {
        out_proj.pixels_per_cm = 4.0f;
        out_proj.is_partial = true;
        out_proj.valid = true;
        return true;
    }

    constexpr double kProbeCm = 10.0;
    // Fast 4-ProcessEvent tier for hover hit-testing: skips GetSocketTransform(None) and 3rd axis probe;
    // probes world +Z and +X (orthogonal pair guaranteed >= 0.707 perpendicular to any camera angle).
    if (mode == BoneProjectionMode::ScreenAndScale) {
        double best_d = 0.0;
        double sxp = 0.0, syp = 0.0;
        if (project_point(wx, wy, wz + kProbeCm, sxp, syp)) {
            best_d = std::max(best_d, std::hypot((sxp - sx0) / kProbeCm, (syp - sy0) / kProbeCm));
        }
        if (project_point(wx + kProbeCm, wy, wz, sxp, syp)) {
            best_d = std::max(best_d, std::hypot((sxp - sx0) / kProbeCm, (syp - sy0) / kProbeCm));
        }
        out_proj.pixels_per_cm = (best_d > 0.01) ? static_cast<float>(best_d) : 4.0f;
        out_proj.is_partial = true;
        out_proj.valid = true;
        return true;
    }

    // Full 6-ProcessEvent tier (drag start / active hit upgrade):
    // Resolve component world transform + exact 2x3 screen Jacobian in chosen drag_space.
    double comp_q[4] = {0.0, 0.0, 0.0, 1.0};
    double comp_t[3] = {0.0, 0.0, 0.0};
    const bool has_comp_tr = query_socket_transform(UeFName{}, comp_q, comp_t);

    double space_q[4] = {0.0, 0.0, 0.0, 1.0};
    if (EqualsIgnoreCase(drag_space, "bone")) {
        std::memcpy(space_q, bone_q, sizeof(space_q));
    } else if (!EqualsIgnoreCase(drag_space, "world") && !EqualsIgnoreCase(drag_space, "screen")) {
        if (has_comp_tr) {
            std::memcpy(space_q, comp_q, sizeof(space_q));
        }
    }

    double ax[3]{1.0, 0.0, 0.0};
    double ay[3]{0.0, 1.0, 0.0};
    double az[3]{0.0, 0.0, 1.0};
    rotate_by_quat(space_q, 1.0, 0.0, 0.0, ax[0], ax[1], ax[2]);
    rotate_by_quat(space_q, 0.0, 1.0, 0.0, ay[0], ay[1], ay[2]);
    rotate_by_quat(space_q, 0.0, 0.0, 1.0, az[0], az[1], az[2]);

    double bx_x = 0.0, bx_y = 0.0, by_x = 0.0, by_y = 0.0, bz_x = 0.0, bz_y = 0.0;
    double sxp = 0.0, syp = 0.0;
    int ok_probes = 0;
    double best_d = 0.0;

    if (project_point(wx + ax[0] * kProbeCm, wy + ax[1] * kProbeCm, wz + ax[2] * kProbeCm, sxp, syp)) {
        bx_x = (sxp - sx0) / kProbeCm;
        bx_y = (syp - sy0) / kProbeCm;
        best_d = std::max(best_d, std::hypot(bx_x, bx_y));
        ++ok_probes;
    }
    if (project_point(wx + ay[0] * kProbeCm, wy + ay[1] * kProbeCm, wz + ay[2] * kProbeCm, sxp, syp)) {
        by_x = (sxp - sx0) / kProbeCm;
        by_y = (syp - sy0) / kProbeCm;
        best_d = std::max(best_d, std::hypot(by_x, by_y));
        ++ok_probes;
    }
    if (project_point(wx + az[0] * kProbeCm, wy + az[1] * kProbeCm, wz + az[2] * kProbeCm, sxp, syp)) {
        bz_x = (sxp - sx0) / kProbeCm;
        bz_y = (syp - sy0) / kProbeCm;
        best_d = std::max(best_d, std::hypot(bz_x, bz_y));
        ++ok_probes;
    }

    const float px_per_cm = (best_d > 0.01) ? static_cast<float>(best_d) : 4.0f;

    const double g00 = bx_x * bx_x + by_x * by_x + bz_x * bz_x;
    const double g01 = bx_x * bx_y + by_x * by_y + bz_x * bz_y;
    const double g11 = bx_y * bx_y + by_y * by_y + bz_y * bz_y;
    const double det = g00 * g11 - g01 * g01;

    out_proj.pixels_per_cm = px_per_cm;
    out_proj.world_axis_x = {static_cast<float>(ax[0]), static_cast<float>(ax[1]), static_cast<float>(ax[2])};
    out_proj.world_axis_y = {static_cast<float>(ay[0]), static_cast<float>(ay[1]), static_cast<float>(ay[2])};
    out_proj.world_axis_z = {static_cast<float>(az[0]), static_cast<float>(az[1]), static_cast<float>(az[2])};
    if (has_comp_tr) {
        double cax[3]{1.0, 0.0, 0.0}, cay[3]{0.0, 1.0, 0.0}, caz[3]{0.0, 0.0, 1.0};
        rotate_by_quat(comp_q, 1.0, 0.0, 0.0, cax[0], cax[1], cax[2]);
        rotate_by_quat(comp_q, 0.0, 1.0, 0.0, cay[0], cay[1], cay[2]);
        rotate_by_quat(comp_q, 0.0, 0.0, 1.0, caz[0], caz[1], caz[2]);
        out_proj.has_comp_frame = true;
        out_proj.comp_origin = {static_cast<float>(comp_t[0]), static_cast<float>(comp_t[1]), static_cast<float>(comp_t[2])};
        out_proj.comp_axis_x = {static_cast<float>(cax[0]), static_cast<float>(cax[1]), static_cast<float>(cax[2])};
        out_proj.comp_axis_y = {static_cast<float>(cay[0]), static_cast<float>(cay[1]), static_cast<float>(cay[2])};
        out_proj.comp_axis_z = {static_cast<float>(caz[0]), static_cast<float>(caz[1]), static_cast<float>(caz[2])};
    }
    if (ok_probes >= 2 && std::isfinite(det) && det > 1e-4) {
        out_proj.has_basis = true;
        out_proj.basis_x = {static_cast<float>(bx_x), static_cast<float>(bx_y)};
        out_proj.basis_y = {static_cast<float>(by_x), static_cast<float>(by_y)};
        out_proj.basis_z = {static_cast<float>(bz_x), static_cast<float>(bz_y)};
    }
    out_proj.is_partial = false;
    out_proj.valid = true;
    return true;
}

bool SpfUe54LiveBridge::DeprojectScreenToWorldRay(
    float screen_x,
    float screen_y,
    Vec3f& out_origin,
    Vec3f& out_dir) {
    if (!refl_.Symbols().process_event) return false;
    void* pc = FindPrimaryPlayerController();
    if (!pc) return false;

    bool ok_ret = false;
    double wx = 0.0, wy = 0.0, wz = 0.0;
    double dx = 0.0, dy = 0.0, dz = 1.0;
    const bool invoked = InvokeReflectedFunction(
        pc, "DeprojectScreenPositionToWorld",
        [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"ScreenX"})) {
                    Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(screen_x));
                } else if (ParamNameMatches(p.name, {"ScreenY"})) {
                    Ue54ReflectionReader::WriteFloatOrDoubleParam(buf, p, static_cast<double>(screen_y));
                }
            }
        },
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) {
                    ok_ret = Ue54ReflectionReader::ReadBoolParam(buf, p);
                } else if (ParamNameMatches(p.name, {"WorldLocation"})) {
                    ReadUeVec3Param(buf, p, wx, wy, wz);
                } else if (ParamNameMatches(p.name, {"WorldDirection"})) {
                    ReadUeVec3Param(buf, p, dx, dy, dz);
                }
            }
        });
    if (!invoked || !ok_ret) return false;
    if (!std::isfinite(wx) || !std::isfinite(wy) || !std::isfinite(wz) ||
        !std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz)) {
        return false;
    }
    out_origin = {static_cast<float>(wx), static_cast<float>(wy), static_cast<float>(wz)};
    out_dir = Normalize3({static_cast<float>(dx), static_cast<float>(dy), static_cast<float>(dz)});
    return true;
}

bool SpfUe54LiveBridge::HasLivePostProcessAnimInstance(UeComponentHandle comp) const {
    return const_cast<SpfUe54LiveBridge*>(this)->GetPostProcessAnimInstance(comp) != nullptr;
}

std::vector<SpfUe54LiveBridge::CachedAnimPhysicsNodeDesc>
SpfUe54LiveBridge::GetOrBuildAnimClassPhysicsNodes(
    const void* anim_cls,
    std::vector<uint32_t>* out_linked_target_offsets) const {
    if (out_linked_target_offsets) out_linked_target_offsets->clear();
    if (!anim_cls) return {};
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto it = anim_class_phys_cache_.find(anim_cls);
        if (it != anim_class_phys_cache_.end()) {
            if (refl_.ResolveWeak(it->second.cls_weak) == anim_cls) {
                if (out_linked_target_offsets) {
                    *out_linked_target_offsets = it->second.linked_graph_target_offsets;
                }
                return it->second.nodes;
            }
            anim_class_phys_cache_.erase(it);
        }
    }

    const auto& prof = refl_.Profile();
    std::vector<CachedAnimPhysicsNodeDesc> built;
    std::vector<uint32_t> linked_target_offs;
    const bool walked_ok = InvokeWithSeh([&]() {
    const void* cur_struct = anim_cls;
    for (int depth = 0; cur_struct && depth < 32 && IsFastUserPtr(cur_struct); ++depth) {
        const void* field = ReadAt<const void*>(cur_struct, prof.ustruct_child_properties);
        for (int guard = 0; field && guard < 1024 && IsFastUserPtr(field); ++guard) {
            const std::string fcls = refl_.GetFieldClassName(field);
            if (EqualsIgnoreCase(fcls, "StructProperty")) {
                const void* inner_struct = refl_.GetStructPropertyStruct(field);
                const std::string sname = inner_struct ? refl_.GetObjectName(inner_struct) : std::string{};
                const std::string fname = refl_.ResolveFName(ReadAt<UeFName>(field, prof.ffield_name));
                const uint32_t node_off = ReadAt<uint32_t>(field, prof.fprop_offset_internal);
                const bool is_kawaii = (sname.find("KawaiiPhysics") != std::string::npos ||
                                        fname.find("KawaiiPhysics") != std::string::npos);
                const bool is_anim_dyn = (sname.find("AnimDynamics") != std::string::npos ||
                                          fname.find("AnimDynamics") != std::string::npos);
                const bool is_linked_graph =
                    (sname.find("LinkedAnimGraph") != std::string::npos ||
                     sname.find("LinkedAnimLayer") != std::string::npos ||
                     fname.find("LinkedAnimGraph") != std::string::npos);
                if (inner_struct && is_linked_graph) {
                    uint32_t ti_off = 0;
                    if (refl_.FindPropertyOffset(inner_struct, "TargetInstance", ti_off, nullptr, true)) {
                        linked_target_offs.push_back(node_off + ti_off);
                    }
                }
                if (inner_struct && (is_kawaii || is_anim_dyn)) {
                    CachedAnimPhysicsNodeDesc d;
                    d.node_off = node_off;
                    d.inner_struct = inner_struct;
                    d.is_kawaii = is_kawaii;

                    uint32_t rb_off = 0;
                    const void* rb_field = refl_.FindPropertyField(inner_struct, "RootBone", rb_off, nullptr, true);
                    if (!rb_field) rb_field = refl_.FindPropertyField(inner_struct, "BoundBone", rb_off, nullptr, true);
                    if (rb_field) {
                        d.rb_off = rb_off;
                        const void* br_struct = refl_.GetStructPropertyStruct(rb_field);
                        uint32_t bn_off = 0;
                        if (br_struct && refl_.FindPropertyOffset(br_struct, "BoneName", bn_off, nullptr, true)) {
                            d.rb_bn_off = bn_off;
                            d.rb_has_bn = true;
                        }
                    }

                    if (is_kawaii) {
                        uint32_t arb_off = 0;
                        if (const void* arb_field = refl_.FindPropertyField(inner_struct, "AdditionalRootBones", arb_off, nullptr, true)) {
                            const void* inner = refl_.GetArrayPropertyInner(arb_field);
                            const void* est = inner ? refl_.GetStructPropertyStruct(inner) : nullptr;
                            const int32_t esz = inner ? ReadAt<int32_t>(inner, prof.fprop_element_size) : 0;
                            uint32_t sub_rb_off = 0;
                            const void* sub_rb = est ? refl_.FindPropertyField(est, "RootBone", sub_rb_off, nullptr, true) : nullptr;
                            if (sub_rb && esz > 0 && esz <= 256) {
                                d.arb_off = arb_off;
                                d.arb_esz = esz;
                                d.arb_rb_off = sub_rb_off;
                                const void* sbr_st = refl_.GetStructPropertyStruct(sub_rb);
                                uint32_t sbn_off = 0;
                                if (sbr_st && refl_.FindPropertyOffset(sbr_st, "BoneName", sbn_off, nullptr, true)) {
                                    d.arb_rb_bn_off = sbn_off;
                                    d.arb_rb_has_bn = true;
                                }
                            }
                        }

                        uint32_t ex_off = 0;
                        if (const void* ex_field = refl_.FindPropertyField(inner_struct, "ExcludeBones", ex_off, nullptr, true)) {
                            const void* inner = refl_.GetArrayPropertyInner(ex_field);
                            const void* est = inner ? refl_.GetStructPropertyStruct(inner) : nullptr;
                            const int32_t esz = inner ? ReadAt<int32_t>(inner, prof.fprop_element_size) : 0;
                            uint32_t bn_off = 0;
                            if (est) refl_.FindPropertyOffset(est, "BoneName", bn_off, nullptr, true);
                            d.excl_off = ex_off;
                            d.excl_esz = esz;
                            d.excl_bn_off = bn_off;
                        }

                        uint32_t tag_off = 0;
                        if (const void* tag_field = refl_.FindPropertyField(inner_struct, "KawaiiPhysicsTag", tag_off, nullptr, true)) {
                            d.tag_off = tag_off;
                            const void* tag_st = refl_.GetStructPropertyStruct(tag_field);
                            uint32_t tn_off = 0;
                            if (tag_st && refl_.FindPropertyOffset(tag_st, "TagName", tn_off, nullptr, true)) {
                                d.tag_name_off = tn_off;
                                d.tag_has_name = true;
                            }
                        }
                    }

                    built.push_back(d);
                }
            }
            field = ReadAt<const void*>(field, prof.ffield_next);
        }
        cur_struct = ReadAt<const void*>(cur_struct, prof.ustruct_super);
    }
    });
    if (!walked_ok) return {};

    std::lock_guard<std::mutex> lk(cache_mu_);
    if (anim_class_phys_cache_.size() >= 1024u) anim_class_phys_cache_.clear();
    auto& slot = anim_class_phys_cache_[anim_cls];
    slot.cls_weak = refl_.MakeWeak(const_cast<void*>(anim_cls));
    slot.nodes = built;
    slot.linked_graph_target_offsets = linked_target_offs;
    if (out_linked_target_offsets) {
        *out_linked_target_offsets = linked_target_offs;
    }
    return built;
}

std::vector<void*> SpfUe54LiveBridge::CollectPostProcessAndLinkedAnimInstances(UeComponentHandle comp) const {
    std::vector<void*> out;
    if (comp == 0) return out;
    void* root_pp = const_cast<SpfUe54LiveBridge*>(this)->GetPostProcessAnimInstance(comp);
    if (!root_pp || !refl_.IsObjectAlive(root_pp)) return out;

    auto push_unique = [&](void* inst) {
        if (!IsFastUserPtr(inst) || !refl_.IsObjectAlive(inst)) return;
        if (std::find(out.begin(), out.end(), inst) == out.end() && out.size() < 16u) {
            out.push_back(inst);
        }
    };
    push_unique(root_pp);

    // BFS across nested FAnimNode_LinkedAnimGraph::TargetInstance (e.g. ABP_<Mod>_PP -> SP_PABP_Rosy!)
    InvokeWithSeh([&]() {
    for (size_t i = 0; i < out.size() && out.size() < 16u; ++i) {
        void* cur = out[i];
        const void* cls = refl_.GetObjectClass(cur);
        if (!cls) continue;
        std::vector<uint32_t> linked_offs;
        (void)GetOrBuildAnimClassPhysicsNodes(cls, &linked_offs);
        for (uint32_t off : linked_offs) {
            void* sub = ReadAt<void*>(cur, off);
            push_unique(sub);
        }
    }

    // Also inspect USkeletalMeshComponent::LinkedInstances (transient TArray<TObjectPtr<UAnimInstance>>)
    // for linked instances that carry physics nodes (skipping MainAnimInstance if identical).
    void* comp_obj = reinterpret_cast<void*>(comp);
    if (IsFastUserPtr(comp_obj) && refl_.IsObjectAlive(comp_obj)) {
        const CachedCompAnimLayout anim_lay = GetOrBuildCompAnimLayout(comp_obj);
        if (anim_lay.linked_instances_off != UINT32_MAX) {
            void* const* data = ReadAt<void* const*>(comp_obj, anim_lay.linked_instances_off);
            const int32_t num = ReadAt<int32_t>(comp_obj, anim_lay.linked_instances_off + 8);
            const int32_t max_n = ReadAt<int32_t>(comp_obj, anim_lay.linked_instances_off + 12);
            if (IsFastUserPtr(data) && num > 0 && num <= 32 && num <= max_n) {
                for (int32_t idx = 0; idx < num; ++idx) {
                    void* inst = data[idx];
                    if (!IsFastUserPtr(inst) || !refl_.IsObjectAlive(inst)) continue;
                    const void* icls = refl_.GetObjectClass(inst);
                    if (icls && !GetOrBuildAnimClassPhysicsNodes(icls).empty()) {
                        push_unique(inst);
                    }
                }
            }
        }
    }
    });
    return out;
}

void* SpfUe54LiveBridge::ResolveClassDefaultObjectFast(const void* uclass) const {
    if (!uclass || !refl_.IsObjectAlive(uclass)) return nullptr;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto it = anim_cdo_cache_.find(uclass);
        if (it != anim_cdo_cache_.end()) {
            if (refl_.ResolveWeak(it->second.cls_weak) == uclass && it->second.resolved) {
                return refl_.ResolveWeak(it->second.cdo_weak);
            }
            anim_cdo_cache_.erase(it);
        }
    }

    void* cdo = nullptr;
    const auto& prof = refl_.Profile();
    // Strategy 1 (1-instruction O(1), ZERO GUObjectArray scan!): read UClass::ClassDefaultObject directly!
    if (prof.uclass_cdo != UINT32_MAX) {
        void* cand = ReadAt<void*>(uclass, prof.uclass_cdo);
        if (IsFastUserPtr(cand) && refl_.IsObjectAlive(cand) && refl_.GetObjectClass(cand) == uclass) {
            cdo = cand;
        }
    }
    // Strategy 2 (O(1) UE hash lookup): StaticFindObject in the class's UPackage outer
    if (!cdo && refl_.Symbols().static_find_object != nullptr) {
        const std::string cls_name = refl_.GetObjectName(uclass);
        if (!cls_name.empty()) {
            const std::wstring wname = Utf8ToWideBasic("Default__" + cls_name);
            void* pkg_outer = const_cast<void*>(refl_.GetObjectOuter(uclass));
            void* cand = refl_.Symbols().static_find_object(nullptr, pkg_outer, wname.c_str(), false);
            if (IsFastUserPtr(cand) && refl_.IsObjectAlive(cand)) {
                cdo = cand;
            }
        }
    }
    // Strategy 3 (unit tests with tiny synthetic GUObjectArray ONLY — NEVER scan 400k+ live game GUObjectArray!)
    if (!cdo) {
        const int32_t gcount = CurrentGObjectsCount();
        if (gcount > 0 && gcount < 4096) {
            const std::string cls_name = refl_.GetObjectName(uclass);
            if (!cls_name.empty()) {
                cdo = refl_.FindLoadedObjectByPathOrName("Default__" + cls_name, false);
            }
        }
    }

    std::lock_guard<std::mutex> lk(cache_mu_);
    if (anim_cdo_cache_.size() >= 1024u) anim_cdo_cache_.clear();
    CachedAnimClassCdo rec;
    rec.cls_weak = refl_.MakeWeak(const_cast<void*>(uclass));
    if (cdo && refl_.IsObjectAlive(cdo)) {
        rec.cdo_weak = refl_.MakeWeak(cdo);
    }
    rec.resolved = true;
    anim_cdo_cache_[uclass] = rec;
    return cdo;
}

bool SpfUe54LiveBridge::HasAnyNativePhysicsNodes(UeComponentHandle comp) const {
    if (comp == 0) return false;
    const auto instances = CollectPostProcessAndLinkedAnimInstances(comp);
    for (void* anim_inst : instances) {
        const void* anim_cls = refl_.GetObjectClass(anim_inst);
        if (anim_cls && !GetOrBuildAnimClassPhysicsNodes(anim_cls).empty()) {
            return true;
        }
    }
    return false;
}

namespace {

bool WildcardMatchTagIgnoreCase(std::string_view text, std::string_view pattern) {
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

} // namespace

UeNativePhysicsNodeHandle SpfUe54LiveBridge::FindExistingNativePhysicsNode(
    UeComponentHandle comp, const std::string& bone_name) {
    const auto nodes = FindExistingNativePhysicsNodes(comp, bone_name, {}, false, nullptr);
    return nodes.empty() ? 0 : nodes.front();
}

UeNativePhysicsNodeHandle SpfUe54LiveBridge::RegisterNativePhysicsBackup(
    UeComponentHandle owner_comp,
    void* anim_inst,
    uint8_t* node_ptr,
    const void* inner_struct) {
    const auto handle = reinterpret_cast<UeNativePhysicsNodeHandle>(node_ptr);
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = native_phys_backups_.find(handle); it != native_phys_backups_.end()) {
            if (refl_.ResolveWeak(it->second.anim_inst_weak) == anim_inst) {
                if (owner_comp != 0) it->second.owner_comp = owner_comp;
                return handle;
            }
        }
    }
    // Cache all 19 KawaiiPhysics/AnimDynamics struct offsets ONCE per UScriptStruct* (0 repeated walks per node!)
    CachedPhysNodeStructLayout lay;
    bool have_lay = false;
    if (inner_struct) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = phys_node_struct_layout_cache_.find(inner_struct); it != phys_node_struct_layout_cache_.end()) {
            if (refl_.ResolveWeak(it->second.struct_weak) == inner_struct) {
                lay = it->second;
                have_lay = true;
            } else {
                phys_node_struct_layout_cache_.erase(it);
            }
        }
    }
    if (!have_lay && inner_struct) {
        lay.struct_weak = refl_.MakeWeak(inner_struct);
        const void* settings_struct = inner_struct;
        uint32_t ps_off = 0;
        if (const void* ps_field = refl_.FindPropertyField(inner_struct, "PhysicsSettings", ps_off, nullptr, true)) {
            if (const void* ps_st = refl_.GetStructPropertyStruct(ps_field)) {
                lay.ps_off = ps_off;
                settings_struct = ps_st;
            }
        }
        uint32_t tmp_off = 0;
        int32_t tmp_esz = 0;
        if (refl_.FindPropertyOffset(settings_struct, "Damping", tmp_off, nullptr, true)) lay.off_damping = tmp_off;
        if (refl_.FindPropertyOffset(settings_struct, "WorldDampingLocation", tmp_off, nullptr, true)) lay.off_world_damping_loc = tmp_off;
        if (refl_.FindPropertyOffset(settings_struct, "WorldDampingRotation", tmp_off, nullptr, true)) lay.off_world_damping_rot = tmp_off;
        if (refl_.FindPropertyOffset(settings_struct, "Stiffness", tmp_off, nullptr, true)) lay.off_stiffness = tmp_off;
        if (refl_.FindPropertyOffset(settings_struct, "Radius", tmp_off, nullptr, true)) lay.off_radius = tmp_off;
        if (refl_.FindPropertyOffset(settings_struct, "LimitAngle", tmp_off, nullptr, true)) {
            lay.off_limit_angle = tmp_off;
            lay.limit_angle_in_settings = true;
        } else if (refl_.FindPropertyOffset(inner_struct, "LimitAngle", tmp_off, nullptr, true)) {
            lay.off_limit_angle = tmp_off;
            lay.limit_angle_in_settings = false;
        }
        if (refl_.FindPropertyOffset(inner_struct, "Alpha", tmp_off, nullptr, true)) lay.off_alpha = tmp_off;
        if (refl_.FindPropertyOffset(inner_struct, "AlphaInputType", tmp_off, nullptr, true)) lay.off_alpha_input_type = tmp_off;
        if (const void* asb_field = refl_.FindPropertyField(inner_struct, "AlphaScaleBiasClamp", tmp_off, nullptr, true)) {
            if (const void* asb_st = refl_.GetStructPropertyStruct(asb_field)) {
                uint32_t scale_off = 0;
                if (refl_.FindPropertyOffset(asb_st, "Scale", scale_off, nullptr, true)) lay.off_alpha_scale = tmp_off + scale_off;
                uint32_t bias_off = 0;
                if (refl_.FindPropertyOffset(asb_st, "Bias", bias_off, nullptr, true)) lay.off_alpha_bias = tmp_off + bias_off;
            }
        }
        if (const void* uig_field = refl_.FindPropertyField(inner_struct, "bUpdatePhysicsSettingsInGame", tmp_off, nullptr, true)) {
            lay.off_update_in_game = tmp_off;
            const BoolBitSpec bs = ExtractBoolBitSpec(refl_, uig_field);
            lay.update_in_game_boff = bs.byte_off;
            lay.update_in_game_bmask = bs.byte_mask;
            lay.update_in_game_fmask = bs.field_mask;
        }
        if (refl_.FindPropertyOffset(inner_struct, "Gravity", tmp_off, &tmp_esz, true)) {
            lay.off_gravity = tmp_off;
            lay.gravity_is_double = (tmp_esz >= 24);
        }
        if (refl_.FindPropertyOffset(inner_struct, "DummyBoneLength", tmp_off, nullptr, true)) lay.off_dummy_bone_length = tmp_off;
        if (refl_.FindPropertyOffset(inner_struct, "WindScale", tmp_off, nullptr, true)) lay.off_wind_scale = tmp_off;
        if (const void* ew_field = refl_.FindPropertyField(inner_struct, "bEnableWind", tmp_off, nullptr, true)) {
            lay.off_enable_wind = tmp_off;
            const BoolBitSpec bs = ExtractBoolBitSpec(refl_, ew_field);
            lay.enable_wind_boff = bs.byte_off;
            lay.enable_wind_bmask = bs.byte_mask;
            lay.enable_wind_fmask = bs.field_mask;
        }
        if (refl_.FindPropertyOffset(inner_struct, "TeleportDistanceThreshold", tmp_off, nullptr, true)) lay.off_teleport_distance = tmp_off;

        std::lock_guard<std::mutex> lk(cache_mu_);
        if (phys_node_struct_layout_cache_.size() >= 128u) phys_node_struct_layout_cache_.clear();
        phys_node_struct_layout_cache_[inner_struct] = lay;
    }

    SavedNativePhysicsBackup rec;
    rec.owner_comp = owner_comp;
    rec.anim_inst_weak = refl_.MakeWeak(anim_inst);
    rec.node_ptr = node_ptr;
    rec.settings_ptr = (lay.ps_off != UINT32_MAX) ? (node_ptr + lay.ps_off) : node_ptr;
    rec.off_damping = lay.off_damping;
    rec.off_world_damping_loc = lay.off_world_damping_loc;
    rec.off_world_damping_rot = lay.off_world_damping_rot;
    rec.off_stiffness = lay.off_stiffness;
    rec.off_radius = lay.off_radius;
    rec.off_limit_angle = lay.off_limit_angle;
    rec.limit_angle_in_settings = lay.limit_angle_in_settings;
    rec.off_alpha = lay.off_alpha;
    rec.off_alpha_input_type = lay.off_alpha_input_type;
    rec.off_alpha_scale = lay.off_alpha_scale;
    rec.off_alpha_bias = lay.off_alpha_bias;
    rec.off_update_in_game = lay.off_update_in_game;
    rec.update_in_game_boff = lay.update_in_game_boff;
    rec.update_in_game_bmask = lay.update_in_game_bmask;
    rec.update_in_game_fmask = lay.update_in_game_fmask;
    rec.off_gravity = lay.off_gravity;
    rec.gravity_is_double = lay.gravity_is_double;
    rec.off_dummy_bone_length = lay.off_dummy_bone_length;
    rec.off_wind_scale = lay.off_wind_scale;
    rec.off_enable_wind = lay.off_enable_wind;
    rec.enable_wind_boff = lay.enable_wind_boff;
    rec.enable_wind_bmask = lay.enable_wind_bmask;
    rec.enable_wind_fmask = lay.enable_wind_fmask;
    rec.off_teleport_distance = lay.off_teleport_distance;

    std::lock_guard<std::mutex> lk(cache_mu_);
    native_phys_backups_[handle] = rec;
    if (owner_comp != 0) {
        auto& phs = comp_cache_index_[owner_comp].phys_handles;
        if (std::find(phs.begin(), phs.end(), handle) == phs.end()) {
            phs.push_back(handle);
        }
    }
    return handle;
}

std::vector<UeNativePhysicsNodeHandle> SpfUe54LiveBridge::FindExistingNativePhysicsNodes(
    UeComponentHandle comp,
    const std::string& bone_name,
    const std::string& parent_bone_name,
    bool unlock_excluded_on_cdo,
    bool* out_unlocked_cdo) {
    if (out_unlocked_cdo) *out_unlocked_cdo = false;
    std::vector<UeNativePhysicsNodeHandle> results;
    if (comp == 0 || bone_name.empty()) return results;
    const auto anim_instances = CollectPostProcessAndLinkedAnimInstances(comp);
    if (anim_instances.empty()) return results;

    auto register_node_backup = [&](void* anim_inst, uint8_t* node_ptr, const void* inner_struct) -> UeNativePhysicsNodeHandle {
        return RegisterNativePhysicsBackup(comp, anim_inst, node_ptr, inner_struct);
    };

    struct ParentCandidate {
        void* anim_inst = nullptr;
        const void* anim_cls = nullptr;
        uint8_t* node_ptr = nullptr;
        const void* inner_struct = nullptr;
        uint32_t node_off = 0;
        uint32_t excl_off = UINT32_MAX;
        int32_t excl_esz = 0;
        uint32_t excl_bn_off = 0;
        bool excludes_target = false;
        bool excludes_spine_siblings = false;
    };
    std::vector<ParentCandidate> parent_cands;

    InvokeWithSeh([&]() {
    for (void* anim_inst : anim_instances) {
        const void* anim_cls = refl_.GetObjectClass(anim_inst);
        if (!anim_cls) continue;
        const auto cached_nodes = GetOrBuildAnimClassPhysicsNodes(anim_cls);
        if (cached_nodes.empty()) continue;

        for (const auto& d : cached_nodes) {
            uint8_t* node_ptr = static_cast<uint8_t*>(anim_inst) + d.node_off;

            std::string node_bone;
            if (d.rb_off != UINT32_MAX) {
                const uint32_t fn_off = d.rb_has_bn ? (d.rb_off + d.rb_bn_off) : d.rb_off;
                node_bone = refl_.ResolveFName(ReadAt<UeFName>(node_ptr, fn_off));
            }

            bool direct_match = (!node_bone.empty() && EqualsIgnoreCase(node_bone, bone_name));

            if (!direct_match && d.is_kawaii && d.arb_off != UINT32_MAX && d.arb_esz > 0) {
                const auto* data = ReadAt<const uint8_t*>(node_ptr, d.arb_off);
                const int32_t num = ReadAt<int32_t>(node_ptr, d.arb_off + 8);
                const int32_t max_n = ReadAt<int32_t>(node_ptr, d.arb_off + 12);
                if (IsFastUserPtr(data) && num > 0 && num <= 64 && num <= max_n) {
                    const uint32_t sub_fn_off = d.arb_rb_has_bn ? (d.arb_rb_off + d.arb_rb_bn_off) : d.arb_rb_off;
                    for (int32_t ai = 0; ai < num; ++ai) {
                        const uint8_t* ep = data + static_cast<size_t>(ai) * static_cast<size_t>(d.arb_esz);
                        const std::string ab = refl_.ResolveFName(ReadAt<UeFName>(ep, sub_fn_off));
                        if (!ab.empty() && EqualsIgnoreCase(ab, bone_name)) {
                            direct_match = true;
                            break;
                        }
                    }
                }
            }

            if (direct_match) {
                results.push_back(register_node_backup(anim_inst, node_ptr, d.inner_struct));
            } else if (d.is_kawaii && !parent_bone_name.empty() && !node_bone.empty() &&
                       EqualsIgnoreCase(node_bone, parent_bone_name)) {
                ParentCandidate pc;
                pc.anim_inst = anim_inst;
                pc.anim_cls = anim_cls;
                pc.node_ptr = node_ptr;
                pc.inner_struct = d.inner_struct;
                pc.node_off = d.node_off;
                pc.excl_off = d.excl_off;
                pc.excl_esz = d.excl_esz;
                pc.excl_bn_off = d.excl_bn_off;
                if (d.excl_off != UINT32_MAX && d.excl_esz > 0 && d.excl_esz <= 64) {
                    const auto* data = ReadAt<const uint8_t*>(node_ptr, d.excl_off);
                    const int32_t num = ReadAt<int32_t>(node_ptr, d.excl_off + 8);
                    const int32_t max_n = ReadAt<int32_t>(node_ptr, d.excl_off + 12);
                    if (IsFastUserPtr(data) && num > 0 && num <= 128 && num <= max_n) {
                        for (int32_t ei = 0; ei < num; ++ei) {
                            const uint8_t* ep = data + static_cast<size_t>(ei) * static_cast<size_t>(d.excl_esz);
                            const std::string ex_name = refl_.ResolveFName(ReadAt<UeFName>(ep, d.excl_bn_off));
                            if (EqualsIgnoreCase(ex_name, bone_name)) {
                                pc.excludes_target = true;
                            }
                            if (EqualsIgnoreCase(ex_name, "neck_01") ||
                                EqualsIgnoreCase(ex_name, "clavicle_l") ||
                                EqualsIgnoreCase(ex_name, "clavicle_r")) {
                                pc.excludes_spine_siblings = true;
                            }
                        }
                    }
                }
                if (pc.excludes_spine_siblings) {
                    parent_cands.push_back(pc);
                }
            }
        }
    }
    });

    if (results.empty() && !parent_cands.empty()) {
        for (const auto& pc : parent_cands) {
            if (!pc.excludes_target) {
                results.push_back(register_node_backup(pc.anim_inst, pc.node_ptr, pc.inner_struct));
            }
        }
    }

    if (results.empty() && unlock_excluded_on_cdo && !parent_cands.empty()) {
        bool did_unlock = false;
        std::string last_cls_name;
        for (const auto& pc : parent_cands) {
            if (!pc.excludes_target || pc.excl_off == UINT32_MAX || pc.excl_esz <= 0) continue;
            void* anim_cdo = ResolveClassDefaultObjectFast(pc.anim_cls);
            if (anim_cdo && refl_.IsObjectAlive(anim_cdo)) {
                InvokeWithSeh([&]() {
                uint8_t* cdo_node = static_cast<uint8_t*>(anim_cdo) + pc.node_off;
                auto* data = ReadAt<uint8_t*>(cdo_node, pc.excl_off);
                const int32_t num = ReadAt<int32_t>(cdo_node, pc.excl_off + 8);
                const int32_t max_n = ReadAt<int32_t>(cdo_node, pc.excl_off + 12);
                if (IsFastUserPtr(data) && num > 0 && num <= 128 && num <= max_n) {
                    for (int32_t ei = 0; ei < num; ++ei) {
                        auto* fn_ptr = reinterpret_cast<UeFName*>(
                            data + static_cast<size_t>(ei) * static_cast<size_t>(pc.excl_esz) + pc.excl_bn_off);
                        const std::string ex_name = refl_.ResolveFName(*fn_ptr);
                        if (EqualsIgnoreCase(ex_name, bone_name)) {
                            const UeFName orig_fn = *fn_ptr;
                            {
                                std::lock_guard<std::mutex> lk(cache_mu_);
                                bool already = false;
                                for (const auto& ub : unlocked_excluded_bones_) {
                                    if (ub.cdo_weak.expected_ptr == anim_cdo &&
                                        ub.node_off == pc.node_off &&
                                        ub.excl_arr_off == pc.excl_off &&
                                        ub.elem_index == ei) {
                                        already = true;
                                        break;
                                    }
                                }
                                if (!already) {
                                    UnlockedExcludedBoneBackup rec;
                                    rec.cdo_weak = refl_.MakeWeak(anim_cdo);
                                    rec.node_off = pc.node_off;
                                    rec.excl_arr_off = pc.excl_off;
                                    rec.elem_index = ei;
                                    rec.excl_elem_size = pc.excl_esz;
                                    rec.excl_bn_off = pc.excl_bn_off;
                                    rec.orig_fname = orig_fn;
                                    unlocked_excluded_bones_.push_back(rec);
                                }
                            }
                            *fn_ptr = UeFName{0, 0};
                            did_unlock = true;
                            last_cls_name = refl_.GetObjectName(pc.anim_cls);
                        }
                    }
                }
                });
            }
            results.push_back(register_node_backup(pc.anim_inst, pc.node_ptr, pc.inner_struct));
        }
        if (did_unlock && out_unlocked_cdo) {
            *out_unlocked_cdo = true;
            SpfLogger::Instance().Log(
                LogLevel::Info, "PHYSICS",
                "Unlocked excluded bone '%s' on CDO Default__%s (O(1) UClass::CDO)",
                bone_name.c_str(), last_cls_name.c_str());
        }
    }

    return results;
}

std::vector<UeNativePhysicsNodeHandle> SpfUe54LiveBridge::FindExistingNativePhysicsNodesByTag(
    UeComponentHandle comp,
    const std::vector<std::string>& tag_patterns) {
    std::vector<UeNativePhysicsNodeHandle> results;
    if (comp == 0 || tag_patterns.empty()) return results;
    const auto anim_instances = CollectPostProcessAndLinkedAnimInstances(comp);
    if (anim_instances.empty()) return results;

    auto tag_matches = [&](const std::string& tag_name) -> bool {
        if (tag_name.empty() || EqualsIgnoreCase(tag_name, "None")) return false;
        bool has_pos = false;
        bool pos_hit = false;
        for (const auto& raw : tag_patterns) {
            if (raw.empty()) continue;
            if (raw[0] == '!') {
                if (WildcardMatchTagIgnoreCase(tag_name, std::string_view(raw).substr(1))) return false;
            } else {
                has_pos = true;
                if (WildcardMatchTagIgnoreCase(tag_name, raw)) pos_hit = true;
            }
        }
        return has_pos && pos_hit;
    };

    InvokeWithSeh([&]() {
    for (void* anim_inst : anim_instances) {
        const void* anim_cls = refl_.GetObjectClass(anim_inst);
        if (!anim_cls) continue;
        const auto cached_nodes = GetOrBuildAnimClassPhysicsNodes(anim_cls);
        for (const auto& d : cached_nodes) {
            if (!d.is_kawaii || d.tag_off == UINT32_MAX) continue;
            uint8_t* node_ptr = static_cast<uint8_t*>(anim_inst) + d.node_off;
            const uint32_t fn_off = d.tag_has_name ? (d.tag_off + d.tag_name_off) : d.tag_off;
            const std::string tag_str = refl_.ResolveFName(ReadAt<UeFName>(node_ptr, fn_off));
            if (!tag_matches(tag_str)) continue;
            const UeNativePhysicsNodeHandle handle =
                RegisterNativePhysicsBackup(comp, anim_inst, node_ptr, d.inner_struct);
            if (std::find(results.begin(), results.end(), handle) == results.end()) {
                results.push_back(handle);
            }
        }
    }
    });
    return results;
}

void SpfUe54LiveBridge::RestoreCdoExcludedBonesOnlyLocked() {
    for (const auto& ub : unlocked_excluded_bones_) {
        void* anim_cdo = refl_.ResolveWeak(ub.cdo_weak);
        if (!anim_cdo || ub.elem_index < 0 || ub.excl_elem_size <= 0) continue;
        InvokeWithSeh([&]() {
            uint8_t* cdo_node = static_cast<uint8_t*>(anim_cdo) + ub.node_off;
            auto* data = ReadAt<uint8_t*>(cdo_node, ub.excl_arr_off);
            const int32_t num = ReadAt<int32_t>(cdo_node, ub.excl_arr_off + 8u);
            const int32_t max_n = ReadAt<int32_t>(cdo_node, ub.excl_arr_off + 12u);
            if (IsFastUserPtr(data) && ub.elem_index < num && num <= max_n && num <= 128) {
                auto* fn_ptr = reinterpret_cast<UeFName*>(
                    data + static_cast<size_t>(ub.elem_index) * static_cast<size_t>(ub.excl_elem_size) + ub.excl_bn_off);
                *fn_ptr = ub.orig_fname;
            }
        });
    }
    unlocked_excluded_bones_.clear();
}

void SpfUe54LiveBridge::RestoreUnlockedExcludedPhysicsBonesMemoryOnly() {
    std::lock_guard<std::mutex> lk(cache_mu_);
    RestoreCdoExcludedBonesOnlyLocked();
    saved_override_ppabp_.clear();
}

void SpfUe54LiveBridge::RestoreUnlockedExcludedPhysicsBones() {
    std::vector<std::pair<UeComponentHandle, SavedOverridePpabp>> overrides_to_restore;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        RestoreCdoExcludedBonesOnlyLocked();
        for (auto& kv : saved_override_ppabp_) {
            // Never clobber an active author [Physics*] override managed by author_override_baselines_!
            if (author_override_baselines_.find(kv.first) == author_override_baselines_.end()) {
                overrides_to_restore.push_back(kv);
            }
        }
        saved_override_ppabp_.clear();
    }
    for (const auto& [comp, rec] : overrides_to_restore) {
        void* obj = refl_.ResolveWeak(rec.comp_weak);
        if (!obj || !refl_.IsObjectAlive(obj)) continue;
        void* orig_cls = refl_.ResolveWeak(rec.orig_override_cls_weak);
        InvokeReflectedFunction(obj, "SetOverridePostProcessAnimBP", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (ParamNameMatches(p.name, {"InPostProcessAnimBlueprint", "PostProcessAnimBlueprint"})) {
                    Ue54ReflectionReader::WritePtrParam(buf, p, orig_cls);
                } else if (ParamNameMatches(p.name, {"ReinitAnimInstances", "bReinitAnimInstances"})) {
                    Ue54ReflectionReader::WriteBoolParam(buf, p, true);
                }
            }
        });
        InvalidateComponentAnimCache(comp);
    }
}

void SpfUe54LiveBridge::OverrideNativePhysicsSettings(
    UeComponentHandle /*comp*/,
    UeNativePhysicsNodeHandle existing_node,
    const UeNativePhysicsSettings& settings) {
    if (existing_node == 0 || physics_tripped_.load(std::memory_order_acquire)) return;
    SavedNativePhysicsBackup rec;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto it = native_phys_backups_.find(existing_node);
        if (it == native_phys_backups_.end()) return;
        rec = it->second;
    }
    if (!refl_.ResolveWeak(rec.anim_inst_weak) || !rec.node_ptr || !rec.settings_ptr) return;

    const bool was_backed_up = rec.has_backup;
    uint32_t seh_code = 0;
    const bool ok = InvokeWithSeh([&]() {

    if (!rec.has_backup) {
        if (rec.off_damping != UINT32_MAX) rec.orig_damping = ReadAt<float>(rec.settings_ptr, rec.off_damping);
        if (rec.off_world_damping_loc != UINT32_MAX) rec.orig_world_damping_loc = ReadAt<float>(rec.settings_ptr, rec.off_world_damping_loc);
        if (rec.off_world_damping_rot != UINT32_MAX) rec.orig_world_damping_rot = ReadAt<float>(rec.settings_ptr, rec.off_world_damping_rot);
        if (rec.off_stiffness != UINT32_MAX) rec.orig_stiffness = ReadAt<float>(rec.settings_ptr, rec.off_stiffness);
        if (rec.off_radius != UINT32_MAX) rec.orig_radius = ReadAt<float>(rec.settings_ptr, rec.off_radius);
        if (rec.off_limit_angle != UINT32_MAX) {
            void* la_base = rec.limit_angle_in_settings ? rec.settings_ptr : rec.node_ptr;
            rec.orig_limit_angle = ReadAt<float>(la_base, rec.off_limit_angle);
        }
        if (rec.off_alpha != UINT32_MAX) rec.orig_alpha = ReadAt<float>(rec.node_ptr, rec.off_alpha);
        if (rec.off_alpha_input_type != UINT32_MAX) rec.orig_alpha_input_type = ReadAt<uint8_t>(rec.node_ptr, rec.off_alpha_input_type);
        if (rec.off_alpha_scale != UINT32_MAX) rec.orig_alpha_scale = ReadAt<float>(rec.node_ptr, rec.off_alpha_scale);
        if (rec.off_alpha_bias != UINT32_MAX) rec.orig_alpha_bias = ReadAt<float>(rec.node_ptr, rec.off_alpha_bias);
        if (rec.off_update_in_game != UINT32_MAX) {
            rec.orig_update_in_game = ReadBoolBitSpec(
                rec.node_ptr, rec.off_update_in_game,
                {rec.update_in_game_boff, rec.update_in_game_bmask, rec.update_in_game_fmask});
        }
        if (rec.off_gravity != UINT32_MAX) {
            if (rec.gravity_is_double) rec.orig_gravity_z = ReadAt<double>(rec.node_ptr, rec.off_gravity + 16u);
            else rec.orig_gravity_z = static_cast<double>(ReadAt<float>(rec.node_ptr, rec.off_gravity + 8u));
        }
        if (rec.off_dummy_bone_length != UINT32_MAX) {
            rec.orig_dummy_bone_length = ReadAt<float>(rec.node_ptr, rec.off_dummy_bone_length);
        }
        if (rec.off_wind_scale != UINT32_MAX) {
            rec.orig_wind_scale = ReadAt<float>(rec.node_ptr, rec.off_wind_scale);
        }
        if (rec.off_enable_wind != UINT32_MAX) {
            rec.orig_enable_wind = ReadBoolBitSpec(
                rec.node_ptr, rec.off_enable_wind,
                {rec.enable_wind_boff, rec.enable_wind_bmask, rec.enable_wind_fmask});
        }
        if (rec.off_teleport_distance != UINT32_MAX) {
            rec.orig_teleport_distance = ReadAt<float>(rec.node_ptr, rec.off_teleport_distance);
        }
        rec.has_backup = true;
    }

    // Ensure UE KawaiiPhysics applies modified PhysicsSettings to ModifyBones every frame!
    if (rec.off_update_in_game != UINT32_MAX) {
        WriteBoolBitSpec(
            rec.node_ptr, rec.off_update_in_game,
            {rec.update_in_game_boff, rec.update_in_game_bmask, rec.update_in_game_fmask},
            true);
    }
    if (rec.off_damping != UINT32_MAX) WriteAt<float>(rec.settings_ptr, rec.off_damping, settings.damping);
    if (rec.off_world_damping_loc != UINT32_MAX) WriteAt<float>(rec.settings_ptr, rec.off_world_damping_loc, settings.world_damping);
    if (rec.off_world_damping_rot != UINT32_MAX) WriteAt<float>(rec.settings_ptr, rec.off_world_damping_rot, settings.world_damping_rot);
    if (rec.off_stiffness != UINT32_MAX) WriteAt<float>(rec.settings_ptr, rec.off_stiffness, settings.stiffness);
    if (rec.off_radius != UINT32_MAX) WriteAt<float>(rec.settings_ptr, rec.off_radius, settings.radius);
    if (rec.off_limit_angle != UINT32_MAX) {
        void* la_base = rec.limit_angle_in_settings ? rec.settings_ptr : rec.node_ptr;
        WriteAt<float>(la_base, rec.off_limit_angle, settings.limit_angle);
    }
    if (settings.override_alpha) {
        // Explicit opt-in override_alpha=true: switch EAnimAlphaInputType::Curve (2) -> Float (0).
        if (rec.off_alpha_input_type != UINT32_MAX) {
            WriteAt<uint8_t>(rec.node_ptr, rec.off_alpha_input_type, 0u);
        }
        if (rec.off_alpha != UINT32_MAX) {
            WriteAt<float>(rec.node_ptr, rec.off_alpha, settings.has_alpha ? settings.alpha : 1.0f);
        }
        if (rec.off_alpha_scale != UINT32_MAX) {
            WriteAt<float>(rec.node_ptr, rec.off_alpha_scale, rec.orig_alpha_scale);
        }
        if (rec.off_alpha_bias != UINT32_MAX) {
            WriteAt<float>(rec.node_ptr, rec.off_alpha_bias, 0.0f);
        }
    } else {
        // Restore input type / bias whenever override_alpha toggles back off!
        if (rec.off_alpha_input_type != UINT32_MAX) {
            WriteAt<uint8_t>(rec.node_ptr, rec.off_alpha_input_type, rec.orig_alpha_input_type);
        }
        if (rec.off_alpha_bias != UINT32_MAX) {
            WriteAt<float>(rec.node_ptr, rec.off_alpha_bias, rec.orig_alpha_bias);
        }
        if (settings.has_alpha) {
            if (rec.orig_alpha_input_type == 2u) {
                // Vanilla Curve-driven node (SP_PABP_* PhysicsBlend* curves):
                // Preserve Curve input and modulate via AlphaScaleBiasClamp.Scale so game anti-clipping
                // curves (0.0) remain 0.0 while user sliders scale live curve output natively!
                if (rec.off_alpha_scale != UINT32_MAX) {
                    WriteAt<float>(rec.node_ptr, rec.off_alpha_scale, rec.orig_alpha_scale * settings.alpha);
                }
                if (rec.off_alpha != UINT32_MAX) {
                    WriteAt<float>(rec.node_ptr, rec.off_alpha, rec.orig_alpha);
                }
            } else {
                // Float-driven node (including author custom ABP_<ModId>_PP KawaiiPhysics chains,
                // authored with AlphaInputType=Float): apply explicit settings.alpha directly!
                if (rec.off_alpha != UINT32_MAX) {
                    WriteAt<float>(rec.node_ptr, rec.off_alpha, settings.alpha);
                }
                if (rec.off_alpha_scale != UINT32_MAX) {
                    WriteAt<float>(rec.node_ptr, rec.off_alpha_scale, rec.orig_alpha_scale);
                }
            }
        } else {
            if (rec.off_alpha != UINT32_MAX) {
                WriteAt<float>(rec.node_ptr, rec.off_alpha, rec.orig_alpha);
            }
            if (rec.off_alpha_scale != UINT32_MAX) {
                WriteAt<float>(rec.node_ptr, rec.off_alpha_scale, rec.orig_alpha_scale);
            }
        }
    }
    if (rec.off_gravity != UINT32_MAX) {
        const double gz = settings.has_gravity_z ? static_cast<double>(settings.gravity_z) : rec.orig_gravity_z;
        if (rec.gravity_is_double) WriteAt<double>(rec.node_ptr, rec.off_gravity + 16u, gz);
        else WriteAt<float>(rec.node_ptr, rec.off_gravity + 8u, static_cast<float>(gz));
    }
    if (rec.off_dummy_bone_length != UINT32_MAX) {
        const float dbl = (settings.has_dummy_bone_length && settings.dummy_bone_length >= 0.0f)
                              ? settings.dummy_bone_length
                              : rec.orig_dummy_bone_length;
        WriteAt<float>(rec.node_ptr, rec.off_dummy_bone_length, dbl);
    }
    if (rec.off_wind_scale != UINT32_MAX) {
        WriteAt<float>(rec.node_ptr, rec.off_wind_scale,
                       settings.has_wind_scale ? settings.wind_scale : rec.orig_wind_scale);
    }
    if (rec.off_enable_wind != UINT32_MAX) {
        WriteBoolBitSpec(
            rec.node_ptr, rec.off_enable_wind,
            {rec.enable_wind_boff, rec.enable_wind_bmask, rec.enable_wind_fmask},
            settings.has_enable_wind ? settings.enable_wind : rec.orig_enable_wind);
    }
    if (rec.off_teleport_distance != UINT32_MAX) {
        WriteAt<float>(rec.node_ptr, rec.off_teleport_distance,
                       settings.has_teleport_distance ? settings.teleport_distance : rec.orig_teleport_distance);
    }
    }, &seh_code);
    if (ok && !was_backed_up && rec.has_backup) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        if (auto it = native_phys_backups_.find(existing_node); it != native_phys_backups_.end() && !it->second.has_backup) {
            it->second = rec;
        }
    }
    if (!ok) {
        if (physics_faults_.fetch_add(1u, std::memory_order_acq_rel) + 1u >= 3u) {
            physics_tripped_.store(true, std::memory_order_release);
        }
        SpfLogger::Instance().Log(
            LogLevel::Error, "SEH",
            "OverrideNativePhysicsSettings faulted (exc=0x%08X tripped=%d)",
            seh_code, physics_tripped_.load(std::memory_order_relaxed) ? 1 : 0);
    }
}

void SpfUe54LiveBridge::RestoreNativePhysicsNode(
    UeComponentHandle /*comp*/,
    UeNativePhysicsNodeHandle existing_node) {
    if (existing_node == 0 || physics_tripped_.load(std::memory_order_acquire)) return;
    SavedNativePhysicsBackup rec;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto it = native_phys_backups_.find(existing_node);
        if (it == native_phys_backups_.end()) return;
        rec = it->second;
    }
    if (!rec.has_backup || !refl_.ResolveWeak(rec.anim_inst_weak) || !rec.node_ptr || !rec.settings_ptr) return;

    InvokeWithSeh([&]() {

    if (rec.off_damping != UINT32_MAX) WriteAt<float>(rec.settings_ptr, rec.off_damping, rec.orig_damping);
    if (rec.off_world_damping_loc != UINT32_MAX) WriteAt<float>(rec.settings_ptr, rec.off_world_damping_loc, rec.orig_world_damping_loc);
    if (rec.off_world_damping_rot != UINT32_MAX) WriteAt<float>(rec.settings_ptr, rec.off_world_damping_rot, rec.orig_world_damping_rot);
    if (rec.off_stiffness != UINT32_MAX) WriteAt<float>(rec.settings_ptr, rec.off_stiffness, rec.orig_stiffness);
    if (rec.off_radius != UINT32_MAX) WriteAt<float>(rec.settings_ptr, rec.off_radius, rec.orig_radius);
    if (rec.off_limit_angle != UINT32_MAX) {
        void* la_base = rec.limit_angle_in_settings ? rec.settings_ptr : rec.node_ptr;
        WriteAt<float>(la_base, rec.off_limit_angle, rec.orig_limit_angle);
    }
    if (rec.off_alpha != UINT32_MAX) WriteAt<float>(rec.node_ptr, rec.off_alpha, rec.orig_alpha);
    if (rec.off_alpha_input_type != UINT32_MAX) WriteAt<uint8_t>(rec.node_ptr, rec.off_alpha_input_type, rec.orig_alpha_input_type);
    if (rec.off_alpha_scale != UINT32_MAX) WriteAt<float>(rec.node_ptr, rec.off_alpha_scale, rec.orig_alpha_scale);
    if (rec.off_alpha_bias != UINT32_MAX) WriteAt<float>(rec.node_ptr, rec.off_alpha_bias, rec.orig_alpha_bias);
    if (rec.off_update_in_game != UINT32_MAX) {
        WriteBoolBitSpec(
            rec.node_ptr, rec.off_update_in_game,
            {rec.update_in_game_boff, rec.update_in_game_bmask, rec.update_in_game_fmask},
            rec.orig_update_in_game);
    }
    if (rec.off_gravity != UINT32_MAX) {
        if (rec.gravity_is_double) WriteAt<double>(rec.node_ptr, rec.off_gravity + 16u, rec.orig_gravity_z);
        else WriteAt<float>(rec.node_ptr, rec.off_gravity + 8u, static_cast<float>(rec.orig_gravity_z));
    }
    if (rec.off_dummy_bone_length != UINT32_MAX) WriteAt<float>(rec.node_ptr, rec.off_dummy_bone_length, rec.orig_dummy_bone_length);
    if (rec.off_wind_scale != UINT32_MAX) WriteAt<float>(rec.node_ptr, rec.off_wind_scale, rec.orig_wind_scale);
    if (rec.off_enable_wind != UINT32_MAX) {
        WriteBoolBitSpec(
            rec.node_ptr, rec.off_enable_wind,
            {rec.enable_wind_boff, rec.enable_wind_bmask, rec.enable_wind_fmask},
            rec.orig_enable_wind);
    }
    if (rec.off_teleport_distance != UINT32_MAX) WriteAt<float>(rec.node_ptr, rec.off_teleport_distance, rec.orig_teleport_distance);
    });
}

void SpfUe54LiveBridge::ResetNativePhysicsNode(UeNativePhysicsNodeHandle node) {
    if (node == 0) return;
    void* anim_inst = nullptr;
    {
        std::lock_guard<std::mutex> lk(cache_mu_);
        auto it = native_phys_backups_.find(node);
        if (it != native_phys_backups_.end()) {
            anim_inst = refl_.ResolveWeak(it->second.anim_inst_weak);
        }
    }
    if (anim_inst) {
        ResetSecondaryDynamics(reinterpret_cast<UeAnimInstanceHandle>(anim_inst));
    }
}

} // namespace spf