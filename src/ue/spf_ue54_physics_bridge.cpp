#include "ue/spf_ue54_bridge_internal.h"
#include "ue/spf_ue_anim_chain.h"

#include "core/spf_log.h"

#include <algorithm>
#include <cmath>
#include <cstring>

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
    if (!sk_comp_cls) sk_comp_cls = refl_.FindLoadedObjectByPathOrName("SkeletalMeshComponent", true);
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
    const UeFName sock_fn = mount_bone.empty() ? UeFName{} : refl_.MakeFName(mount_bone);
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
    if (!sm_comp_cls) sm_comp_cls = refl_.FindLoadedObjectByPathOrName("StaticMeshComponent", true);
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

    const UeFName sock_fn = mount_bone.empty() ? UeFName{} : refl_.MakeFName(mount_bone);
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

UeComponentHandle SpfUe54LiveBridge::SpawnAndAttachNiagara(
    UeComponentHandle parent_comp, const std::string& niagara_ue_path,
    const std::string& mount_bone, const std::array<float, 9>& offset) {
    if (parent_comp == 0 || niagara_ue_path.empty()) return 0;
    void* parent_obj = reinterpret_cast<void*>(parent_comp);
    if (!refl_.IsObjectAlive(parent_obj)) return 0;

    void* ns_asset = ResolveObjectByPath(niagara_ue_path, false);
    if (!ns_asset) return 0;

    void* owner_actor = nullptr;
    InvokeReflectedFunction(parent_obj, "GetOwner", nullptr,
        [&](const void* buf, const std::vector<ReflectedParamInfo>& ps) {
            for (const auto& p : ps) {
                if (p.is_return_param) { owner_actor = Ue54ReflectionReader::ReadPtrParam(buf, p); break; }
            }
        });
    if (!owner_actor) owner_actor = refl_.GetObjectOuter(parent_obj);
    if (!owner_actor || !refl_.IsObjectAlive(owner_actor)) return 0;

    void* nc_cls = ResolveObjectByPath("/Script/Niagara.NiagaraComponent", true);
    if (!nc_cls) nc_cls = refl_.FindLoadedObjectByPathOrName("NiagaraComponent", true);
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

    const UeFName sock_fn = mount_bone.empty() ? UeFName{} : refl_.MakeFName(mount_bone);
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
    ApplyRelativeTransformOffset(child, offset);

    InvokeReflectedFunction(child, "Activate", [&](void* buf, const std::vector<ReflectedParamInfo>& ps) {
        for (const auto& p : ps) {
            if (ParamNameMatches(p.name, {"bReset"})) {
                Ue54ReflectionReader::WriteBoolParam(buf, p, true);
            }
        }
    });
    return reinterpret_cast<UeComponentHandle>(child);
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

void SpfUe54LiveBridge::DestroyNiagara(UeComponentHandle niagara_comp) {
    DestroyAttachment(niagara_comp);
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

void SpfUe54LiveBridge::PlayCharacterAnimationAsset(
    UeComponentHandle comp,
    const std::string& ue_asset_path,
    AnimPlayMode mode,
    const std::string& slot_name,
    bool loop,
    float rate,
    float blend_in,
    float blend_out,
    PhysicsPhase phase) {
    if (comp == 0 || ue_asset_path.empty()) return;
    EnsureMorphTargetCompatibleOnComponent(comp);
    void* anim_asset = ResolveObjectByPath(ue_asset_path, false);
    if (!anim_asset) return;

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

    const std::string cls_name = refl_.GetClassName(anim_asset);
    const std::string mkey = std::to_string(comp) + "|" + ToLowerAscii(NormalizeUePath(ue_asset_path));

    // If this looping animation is already actively playing on the EXACT same live UAnimInstance,
    // update its play rate in-place without restarting/popping the loop!
    if (loop) {
        void* existing_montage = nullptr;
        void* existing_inst = nullptr;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (auto it = active_montages_.find(mkey); it != active_montages_.end()) {
                existing_montage = refl_.ResolveWeak(it->second.montage);
                existing_inst = refl_.ResolveWeak(it->second.anim_inst);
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
        active_montages_[mkey] = ActiveMontageRecord{refl_.MakeWeak(played_montage), refl_.MakeWeak(anim_inst), loop};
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

std::vector<void*> SpfUe54LiveBridge::CollectComponentAnimInstances(UeComponentHandle comp) {
    std::vector<void*> out;
    if (comp == 0 || !IsComponentAlive(comp)) return out;
    void* obj = reinterpret_cast<void*>(comp);
    const CachedCompAnimLayout lay = GetOrBuildCompAnimLayout(obj);

    // Fast path: reuse GC-safe weak handles cached per component (0 ProcessEvent calls per frame!)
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
                    if (pp) out.push_back(pp);
                    if (ma && ma != pp) out.push_back(ma);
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
        out.push_back(pp);
    }
    if (main_ai) {
        rec.main_weak = refl_.MakeWeak(main_ai);
        rec.has_main = true;
        if (main_ai != pp) out.push_back(main_ai);
    }
    if (rec.has_pp || rec.has_main) {
        std::lock_guard<std::mutex> lk(cache_mu_);
        comp_anim_cache_[comp] = rec;
    }
    return out;
}

void SpfUe54LiveBridge::SetAnimInstanceScalarProperty(
    UeComponentHandle comp, const std::string& prop_name, double value) {
    if (comp == 0 || prop_name.empty() || physics_tripped_.load(std::memory_order_acquire)) return;
    const auto instances = CollectComponentAnimInstances(comp);
    int matched = 0;
    uint32_t seh_code = 0;
    const bool ok = InvokeWithSeh([&]() {
    for (void* inst : instances) {
        const CachedAnimProp cap = LookupCachedAnimProp(refl_.GetObjectClass(inst), prop_name);
        if (cap.kind == AnimPropKind::NotFound) continue;
        ++matched;
        switch (cap.kind) {
            case AnimPropKind::Float:
                WriteAt<float>(inst, cap.offset, static_cast<float>(value));
                break;
            case AnimPropKind::Double:
                WriteAt<double>(inst, cap.offset, value);
                break;
            case AnimPropKind::Bool: {
                const bool bv = std::fabs(value) >= 1e-12;
                if (cap.bool_field_mask != 0u) {
                    WriteBoolBitSpec(inst, cap.offset,
                        {cap.bool_byte_offset, cap.bool_byte_mask, cap.bool_field_mask}, bv);
                } else {
                    WriteAt<uint8_t>(inst, cap.offset, bv ? 1u : 0u);
                }
                break;
            }
            case AnimPropKind::Int:
                WriteAt<int32_t>(inst, cap.offset, static_cast<int32_t>(std::llround(value)));
                break;
            default:
                break;
        }
    }
    }, &seh_code);
    if (!ok) {
        if (physics_faults_.fetch_add(1u, std::memory_order_acq_rel) + 1u >= 3u) {
            physics_tripped_.store(true, std::memory_order_release);
        }
        SpfLogger::Instance().Log(
            LogLevel::Error, "SEH",
            "SetAnimInstanceScalarProperty faulted on %s (exc=0x%08X tripped=%d)",
            prop_name.c_str(), seh_code, physics_tripped_.load(std::memory_order_relaxed) ? 1 : 0);
        return;
    }
    if (!instances.empty()) {
        bool log_first = false;
        bool log_matched = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (anim_var_diag_logged_comps_.size() < 2048u) {
                log_first = anim_var_diag_logged_comps_.insert(comp).second;
            }
            if (matched > 0 && anim_var_matched_logged_comps_.size() < 2048u) {
                log_matched = anim_var_matched_logged_comps_.insert(comp).second && !log_first;
            }
        }
        if (log_first || log_matched) {
            void* pp = GetPostProcessAnimInstance(comp);
            void* main_ai = GetMainAnimInstance(comp);
            SpfLogger::Instance().Log(
                LogLevel::Info, "ANIM",
                "%s AnimVar write on comp=0x%llX prop=%s(scalar=%.3f) instances=%zu matched=%d pp=%s main=%s",
                log_matched ? "First matched" : "First",
                static_cast<unsigned long long>(comp), prop_name.c_str(), value,
                instances.size(), matched,
                pp ? refl_.GetClassName(pp).c_str() : "none",
                main_ai ? refl_.GetClassName(main_ai).c_str() : "none");
        }
    }
}

void SpfUe54LiveBridge::SetAnimInstanceVectorProperty(
    UeComponentHandle comp, const std::string& prop_name, float x, float y, float z) {
    if (comp == 0 || prop_name.empty()) return;
    const auto instances = CollectComponentAnimInstances(comp);
    int matched = 0;
    for (void* inst : instances) {
        const CachedAnimProp cap = LookupCachedAnimProp(refl_.GetObjectClass(inst), prop_name);
        if (cap.kind == AnimPropKind::StructVec3D) {
            const double v[3] = {static_cast<double>(x), static_cast<double>(y), static_cast<double>(z)};
            std::memcpy(static_cast<uint8_t*>(inst) + cap.offset, v, sizeof(v));
            ++matched;
        } else if (cap.kind == AnimPropKind::StructVec3F) {
            const float v[3] = {x, y, z};
            std::memcpy(static_cast<uint8_t*>(inst) + cap.offset, v, sizeof(v));
            ++matched;
        }
    }
    if (!instances.empty()) {
        bool log_first = false;
        bool log_matched = false;
        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            if (anim_var_diag_logged_comps_.size() < 2048u) {
                log_first = anim_var_diag_logged_comps_.insert(comp).second;
            }
            if (matched > 0 && anim_var_matched_logged_comps_.size() < 2048u) {
                log_matched = anim_var_matched_logged_comps_.insert(comp).second && !log_first;
            }
        }
        if (log_first || log_matched) {
            void* pp = GetPostProcessAnimInstance(comp);
            void* main_ai = GetMainAnimInstance(comp);
            SpfLogger::Instance().Log(
                LogLevel::Info, "ANIM",
                "%s AnimVar write on comp=0x%llX prop=%s(vec=%.2f,%.2f,%.2f) instances=%zu matched=%d pp=%s main=%s",
                log_matched ? "First matched" : "First",
                static_cast<unsigned long long>(comp), prop_name.c_str(),
                static_cast<double>(x), static_cast<double>(y), static_cast<double>(z),
                instances.size(), matched,
                pp ? refl_.GetClassName(pp).c_str() : "none",
                main_ai ? refl_.GetClassName(main_ai).c_str() : "none");
        }
    }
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
            had_saved = true;
            orig_disabled = it->second.orig_disabled;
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
    // 1) Lock-free 64-bit bloom: if this pooled component may have a saved override, enter slow path to check/restore!
    if (saved_need_init_count_.load(std::memory_order_acquire) > 0) {
        const uintptr_t p = reinterpret_cast<uintptr_t>(comp_obj);
        const uint64_t bit = 1ULL << static_cast<unsigned>(((p >> 4) ^ (p >> 13)) & 63u);
        if ((saved_need_init_bloom_.load(std::memory_order_acquire) & bit) != 0) {
            return true;
        }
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
                    RebuildSavedNeedInitBloomLocked();
                }
                need_init_reinit_attempted_.erase(comp);
                if (prehook_need_init_logged_.size() < 2048u) {
                    log_now = prehook_need_init_logged_.insert(comp).second;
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
                RebuildSavedNeedInitBloomLocked();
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
    {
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
    bool ok = call_set_override(const_cast<void*>(anim_cls), true);
    if (!ok) {
        // Stock UE 5.4 fallback when SetOverridePostProcessAnimBP is absent:
        // SetAnimationMode(EAnimationMode::AnimationBlueprint, true) calls InitializeAnimScriptInstance(true).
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

        {
            std::lock_guard<std::mutex> lk(cache_mu_);
            auto it = ref_skel_layout_cache_.find(cls);
            if (it != ref_skel_layout_cache_.end() && refl_.ResolveWeak(it->second.cls_weak) == cls) {
                if (it->second.final_info_arr_off == UINT32_MAX) return false;
                return try_extract_from_tarray(
                    static_cast<const uint8_t*>(target_obj) + it->second.final_info_arr_off,
                    it->second.elem_stride);
            }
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
                        return bit->second; // O(1) zero-scan hit (~0.1us, ZERO 20MB GNames scan!)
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
                    if (bone_paths_cache_.size() > 512u) EvictHalfMap(bone_paths_cache_);
                    bone_paths_cache_[mesh_asset] = {refl_.MakeWeak(mesh_asset), std::move(fast_bones)};
                }
                if (auto it = mesh_bone_fnames_cache_.find(mesh_asset); it != mesh_bone_fnames_cache_.end()) {
                    if (auto bit = it->second.by_low_name.find(low_bn); bit != it->second.by_low_name.end()) {
                        return bit->second;
                    }
                }
            }
        }
    }

    // Fallback for custom USkeletalMeshSocket names not in RefSkeleton or minimal test mocks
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

    // Resolve component world transform (used both for drag_space="actor" and for local_x/y/z surface coordinates).
    double comp_q[4] = {0.0, 0.0, 0.0, 1.0};
    double comp_t[3] = {0.0, 0.0, 0.0};
    const bool has_comp_tr = query_socket_transform(UeFName{}, comp_q, comp_t);

    // Resolve the drag frame quaternion:
    //  - "bone": bone world orientation (matches AnimGraph BCS_BoneSpace 1:1)
    //  - "world": world axes (identity)
    //  - "actor" / "component" (default): component world orientation (matches AnimGraph BCS_ComponentSpace across World/UI/Cutscene)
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

    // Project 3 orthogonal 10 cm probes along the chosen drag_space axes to form the 2x3 screen Jacobian J!
    constexpr double kProbeCm = 10.0;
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

    out_proj.world_pos = {static_cast<float>(wx), static_cast<float>(wy), static_cast<float>(wz)};
    out_proj.screen_x = static_cast<float>(sx0);
    out_proj.screen_y = static_cast<float>(sy0);
    out_proj.pixels_per_cm = px_per_cm;
    out_proj.world_axis_x = {static_cast<float>(ax[0]), static_cast<float>(ax[1]), static_cast<float>(ax[2])};
    out_proj.world_axis_y = {static_cast<float>(ay[0]), static_cast<float>(ay[1]), static_cast<float>(ay[2])};
    out_proj.world_axis_z = {static_cast<float>(az[0]), static_cast<float>(az[1]), static_cast<float>(az[2])};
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
    const void* cur_struct = anim_cls;
    for (int depth = 0; cur_struct && depth < 32; ++depth) {
        const void* field = ReadAt<const void*>(cur_struct, prof.ustruct_child_properties);
        for (int guard = 0; field && guard < 1024; ++guard) {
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
    SavedNativePhysicsBackup rec;
    rec.owner_comp = owner_comp;
    rec.anim_inst_weak = refl_.MakeWeak(anim_inst);
    rec.node_ptr = node_ptr;
    rec.settings_ptr = node_ptr;
    const void* settings_struct = inner_struct;

    uint32_t ps_off = 0;
    if (const void* ps_field = refl_.FindPropertyField(inner_struct, "PhysicsSettings", ps_off, nullptr, true)) {
        if (const void* ps_st = refl_.GetStructPropertyStruct(ps_field)) {
            rec.settings_ptr = node_ptr + ps_off;
            settings_struct = ps_st;
        }
    }

    uint32_t tmp_off = 0;
    int32_t tmp_esz = 0;
    if (refl_.FindPropertyOffset(settings_struct, "Damping", tmp_off, nullptr, true)) rec.off_damping = tmp_off;
    if (refl_.FindPropertyOffset(settings_struct, "WorldDampingLocation", tmp_off, nullptr, true)) rec.off_world_damping_loc = tmp_off;
    if (refl_.FindPropertyOffset(settings_struct, "WorldDampingRotation", tmp_off, nullptr, true)) rec.off_world_damping_rot = tmp_off;
    if (refl_.FindPropertyOffset(settings_struct, "Stiffness", tmp_off, nullptr, true)) rec.off_stiffness = tmp_off;
    if (refl_.FindPropertyOffset(settings_struct, "Radius", tmp_off, nullptr, true)) rec.off_radius = tmp_off;
    if (refl_.FindPropertyOffset(settings_struct, "LimitAngle", tmp_off, nullptr, true)) {
        rec.off_limit_angle = tmp_off;
        rec.limit_angle_in_settings = true;
    } else if (refl_.FindPropertyOffset(inner_struct, "LimitAngle", tmp_off, nullptr, true)) {
        rec.off_limit_angle = tmp_off;
        rec.limit_angle_in_settings = false;
    }
    if (refl_.FindPropertyOffset(inner_struct, "Alpha", tmp_off, nullptr, true)) rec.off_alpha = tmp_off;
    if (refl_.FindPropertyOffset(inner_struct, "AlphaInputType", tmp_off, nullptr, true)) rec.off_alpha_input_type = tmp_off;
    if (const void* asb_field = refl_.FindPropertyField(inner_struct, "AlphaScaleBiasClamp", tmp_off, nullptr, true)) {
        if (const void* asb_st = refl_.GetStructPropertyStruct(asb_field)) {
            uint32_t scale_off = 0;
            if (refl_.FindPropertyOffset(asb_st, "Scale", scale_off, nullptr, true)) {
                rec.off_alpha_scale = tmp_off + scale_off;
            }
            uint32_t bias_off = 0;
            if (refl_.FindPropertyOffset(asb_st, "Bias", bias_off, nullptr, true)) {
                rec.off_alpha_bias = tmp_off + bias_off;
            }
        }
    }
    if (const void* uig_field = refl_.FindPropertyField(inner_struct, "bUpdatePhysicsSettingsInGame", tmp_off, nullptr, true)) {
        rec.off_update_in_game = tmp_off;
        const BoolBitSpec bs = ExtractBoolBitSpec(refl_, uig_field);
        rec.update_in_game_boff = bs.byte_off;
        rec.update_in_game_bmask = bs.byte_mask;
        rec.update_in_game_fmask = bs.field_mask;
    }
    if (refl_.FindPropertyOffset(inner_struct, "Gravity", tmp_off, &tmp_esz, true)) {
        rec.off_gravity = tmp_off;
        rec.gravity_is_double = (tmp_esz >= 24);
    }
    if (refl_.FindPropertyOffset(inner_struct, "DummyBoneLength", tmp_off, nullptr, true)) {
        rec.off_dummy_bone_length = tmp_off;
    }
    if (refl_.FindPropertyOffset(inner_struct, "WindScale", tmp_off, nullptr, true)) {
        rec.off_wind_scale = tmp_off;
    }
    if (const void* ew_field = refl_.FindPropertyField(inner_struct, "bEnableWind", tmp_off, nullptr, true)) {
        rec.off_enable_wind = tmp_off;
        const BoolBitSpec bs = ExtractBoolBitSpec(refl_, ew_field);
        rec.enable_wind_boff = bs.byte_off;
        rec.enable_wind_bmask = bs.byte_mask;
        rec.enable_wind_fmask = bs.field_mask;
    }
    if (refl_.FindPropertyOffset(inner_struct, "TeleportDistanceThreshold", tmp_off, nullptr, true)) {
        rec.off_teleport_distance = tmp_off;
    }

    std::lock_guard<std::mutex> lk(cache_mu_);
    native_phys_backups_[handle] = rec;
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
    std::lock_guard<std::mutex> lk(cache_mu_);
    auto it = native_phys_backups_.find(existing_node);
    if (it == native_phys_backups_.end()) return;
    auto& rec = it->second;
    if (!refl_.ResolveWeak(rec.anim_inst_weak) || !rec.node_ptr || !rec.settings_ptr) return;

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
    } else if (settings.has_alpha) {
        if (rec.orig_alpha_input_type == 2u) {
            // Vanilla Curve-driven node (SP_PABP_* PhysicsBlend* curves):
            // Preserve Curve input and modulate via AlphaScaleBiasClamp.Scale so game anti-clipping
            // curves (0.0) remain 0.0 while user sliders scale live curve output natively!
            if (rec.off_alpha_scale != UINT32_MAX) {
                WriteAt<float>(rec.node_ptr, rec.off_alpha_scale, rec.orig_alpha_scale * settings.alpha);
            }
        } else if (rec.off_alpha != UINT32_MAX) {
            // Float-driven node (including author custom ABP_<ModId>_PP KawaiiPhysics chains,
            // authored with AlphaInputType=Float): apply explicit settings.alpha directly!
            WriteAt<float>(rec.node_ptr, rec.off_alpha, settings.alpha);
        }
    }
    if (settings.has_gravity_z && rec.off_gravity != UINT32_MAX) {
        if (rec.gravity_is_double) WriteAt<double>(rec.node_ptr, rec.off_gravity + 16u, static_cast<double>(settings.gravity_z));
        else WriteAt<float>(rec.node_ptr, rec.off_gravity + 8u, settings.gravity_z);
    }
    if (settings.has_dummy_bone_length && settings.dummy_bone_length >= 0.0f && rec.off_dummy_bone_length != UINT32_MAX) {
        WriteAt<float>(rec.node_ptr, rec.off_dummy_bone_length, settings.dummy_bone_length);
    }
    if (settings.has_wind_scale && rec.off_wind_scale != UINT32_MAX) {
        WriteAt<float>(rec.node_ptr, rec.off_wind_scale, settings.wind_scale);
    }
    if (settings.has_enable_wind && rec.off_enable_wind != UINT32_MAX) {
        WriteBoolBitSpec(
            rec.node_ptr, rec.off_enable_wind,
            {rec.enable_wind_boff, rec.enable_wind_bmask, rec.enable_wind_fmask},
            settings.enable_wind);
    }
    if (settings.has_teleport_distance && rec.off_teleport_distance != UINT32_MAX) {
        WriteAt<float>(rec.node_ptr, rec.off_teleport_distance, settings.teleport_distance);
    }
    }, &seh_code);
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
    std::lock_guard<std::mutex> lk(cache_mu_);
    auto it = native_phys_backups_.find(existing_node);
    if (it == native_phys_backups_.end()) return;
    auto& rec = it->second;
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