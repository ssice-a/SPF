#include "SpfCreateCommandlet.h"
#include "Animation/Skeleton.h"
#include "Animation/AnimBlueprint.h"
#include "Animation/AnimInstance.h"
#include "Modules/ModuleManager.h"
#include "AnimGraphNode_LinkedInputPose.h"
#include "AnimGraphNode_Root.h"
#include "AnimGraphNode_Slot.h"
#include "AnimGraphNode_LayeredBoneBlend.h"
#include "AnimGraphNode_ApplyAdditive.h"
#include "AnimGraphNode_IdentityPose.h"
#include "AnimGraphNode_SaveCachedPose.h"
#include "AnimGraphNode_UseCachedPose.h"
#include "AnimGraphNode_LocalToComponentSpace.h"
#include "AnimGraphNode_ComponentToLocalSpace.h"
#include "AnimGraphNode_TwoBoneIK.h"
#include "AnimGraphNode_SpringBone.h"
#include "AnimGraphNode_ModifyBone.h"
#include "AnimGraphNode_LinkedAnimGraph.h"
#include "AnimGraphNode_KawaiiPhysics.h"
#include "GameplayTagContainer.h"
#include "InputCoreTypes.h"
#include "Components/SkinnedMeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "GameFramework/PlayerController.h"
#include "Kismet/GameplayStatics.h"
#include "Kismet/KismetMathLibrary.h"
#include "Kismet/KismetSystemLibrary.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_Event.h"
#include "K2Node_ExecutionSequence.h"
#include "K2Node_IfThenElse.h"
#include "K2Node_Self.h"
#include "K2Node_SwitchInteger.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Factories/AnimBlueprintFactory.h"
#include "Factories/FbxImportUI.h"
#include "Factories/FbxSkeletalMeshImportData.h"
#include "AssetImportTask.h"
#include "AssetToolsModule.h"
#include "IAssetTools.h"
#include "Engine/SkeletalMesh.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "UObject/SavePackage.h"
#include "EdGraphSchema_K2.h"
#include "AnimationGraphSchema.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

IMPLEMENT_PRIMARY_GAME_MODULE(FDefaultGameModuleImpl, SpfAuthor, "SpfAuthor");

namespace {
template<typename T, typename Setup>
T* Add(UEdGraph* Graph, int32 X, int32 Y, Setup Init) {
    FGraphNodeCreator<T> Creator(*Graph);
    T* N = Creator.CreateNode();
    N->NodePosX = X;
    N->NodePosY = Y;
    Init(N);
    Creator.Finalize();
    return N;
}

bool Connect(UEdGraphNode* A, UEdGraphNode* B, FName Input = NAME_None) {
    const UEdGraphSchema* Schema = A->GetGraph()->GetSchema();
    for (UEdGraphPin* From : A->Pins) {
        if (From->Direction != EGPD_Output || From->bHidden) continue;
        for (UEdGraphPin* To : B->Pins) {
            if (To->Direction != EGPD_Input || To->bHidden || (Input != NAME_None && To->PinName != Input)) continue;
            if (Input.IsNone() && From->PinType.PinSubCategoryObject != To->PinType.PinSubCategoryObject) continue;
            if (Schema->TryCreateConnection(From, To)) return true;
        }
    }
    UE_LOG(LogTemp, Error, TEXT("SPF link failed %s -> %s.%s"), *A->GetName(), *B->GetName(), *Input.ToString());
    return false;
}

bool Verify(const FString& Folder, bool bPost, USkeleton* Skeleton, FName Hand, FName SpringBone) {
    const FString Name = bPost ? TEXT("ABP_SPF_Hand_Post") : TEXT("ABP_SPF_Slot_Example");
    const FString Path = Folder / Name + TEXT(".") + Name;
    UAnimBlueprint* BP = LoadObject<UAnimBlueprint>(nullptr, *Path);
    if (!BP || BP->TargetSkeleton != Skeleton) return false;
    FKismetEditorUtilities::CompileBlueprint(BP);
    if (BP->Status == BS_Error || !BP->GeneratedClass) return false;
    bool FoundIK = false, FoundSpring = false, FoundSlot = false, FoundInput = false, FoundRoot = false;
    auto Bound = [](UEdGraphNode* Node, FName Pin, FName Variable) {
        const auto* P = Node->FindPin(Pin, EGPD_Input);
        if (!P || P->LinkedTo.Num() != 1) return false;
        auto* VarNode = Cast<UK2Node_VariableGet>(P->LinkedTo[0]->GetOwningNode());
        return VarNode && VarNode->VariableReference.GetMemberName() == Variable;
    };
    for (auto Graph : BP->FunctionGraphs) {
        for (auto N : Graph->Nodes) {
            if (N->IsA<UAnimGraphNode_Root>()) FoundRoot = true;
            if (N->IsA<UAnimGraphNode_LinkedInputPose>()) FoundInput = true;
            if (auto* Slot = Cast<UAnimGraphNode_Slot>(N)) FoundSlot = Slot->Node.SlotName == TEXT("UpperBody");
            if (auto* IK = Cast<UAnimGraphNode_TwoBoneIK>(N)) {
                FoundIK = IK->Node.IKBone.BoneName == Hand && Bound(IK, TEXT("Alpha"), TEXT("SpfHandWeight")) &&
                          Bound(IK, TEXT("EffectorLocation"), TEXT("SpfHandOffset"));
            }
            if (auto* Spring = Cast<UAnimGraphNode_SpringBone>(N)) {
                FoundSpring = Spring->Node.SpringBone.BoneName == SpringBone && Bound(Spring, TEXT("Alpha"), TEXT("SpfSpringWeight"));
            }
            for (auto* Pin : N->Pins) {
                const auto* Type = Pin->PinType.PinSubCategoryObject.Get();
                if (Type && Type->GetName().Contains(TEXT("PoseLink")) && Pin->LinkedTo.IsEmpty()) return false;
            }
        }
    }
    if (bPost) {
        auto* Vector = FindFProperty<FStructProperty>(BP->GeneratedClass, TEXT("SpfHandOffset"));
        if (!Vector || Vector->Struct != TBaseStructure<FVector>::Get() ||
            !FindFProperty<FFloatProperty>(BP->GeneratedClass, TEXT("SpfHandWeight")) ||
            !FindFProperty<FFloatProperty>(BP->GeneratedClass, TEXT("SpfSpringWeight"))) return false;
    }
    const bool Ok = FoundRoot && FoundInput && (bPost ? FoundIK && FoundSpring : FoundSlot);
    UE_LOG(LogTemp, Display, TEXT("SpfAuthor verified %s = %d"), *Path, Ok);
    return Ok;
}

bool Generate(USkeleton* Skeleton, FName Hand, FName Elbow, FName SpringBone, bool bPost, const FString& Folder) {
    const FString Name = bPost ? TEXT("ABP_SPF_Hand_Post") : TEXT("ABP_SPF_Slot_Example");
    const FString Path = Folder / Name;
    if (FPackageName::DoesPackageExist(Path)) {
        UE_LOG(LogTemp, Error, TEXT("Refusing to overwrite %s. Select a new -Folder=/Game/..."), *Path);
        return false;
    }
    UPackage* Package = CreatePackage(*Path);
    UAnimBlueprintFactory* Factory = NewObject<UAnimBlueprintFactory>();
    Factory->ParentClass = UAnimInstance::StaticClass();
    Factory->TargetSkeleton = Skeleton;
    UAnimBlueprint* BP = Cast<UAnimBlueprint>(static_cast<UFactory*>(Factory)->FactoryCreateNew(
        UAnimBlueprint::StaticClass(), Package, *Name, RF_Public | RF_Standalone, nullptr, GWarn));
    if (!BP) return false;
    FAssetRegistryModule::AssetCreated(BP);
    UAnimGraphNode_Root* Root = nullptr;
    for (auto Graph : BP->FunctionGraphs) {
        for (auto N : Graph->Nodes) if (auto R = Cast<UAnimGraphNode_Root>(N)) Root = R;
    }
    if (!Root) return false;
    UEdGraph* G = Root->GetGraph();
    Root->NodePosX = 640;
    Root->NodePosY = 0;
    auto Empty = [](auto*) {};
    auto* Pose = Add<UAnimGraphNode_LinkedInputPose>(G, -1152, 0, Empty);
    if (!bPost) {
        auto* Slot = Add<UAnimGraphNode_Slot>(G, -384, 0, [](auto* N){ N->Node.SlotName = TEXT("UpperBody"); });
        if (!Connect(Pose, Slot) || !Connect(Slot, Root)) return false;
    } else {
        FEdGraphPinType FloatType;
        FloatType.PinCategory = UEdGraphSchema_K2::PC_Real;
        FloatType.PinSubCategory = UEdGraphSchema_K2::PC_Float;
        FEdGraphPinType VecType;
        VecType.PinCategory = UEdGraphSchema_K2::PC_Struct;
        VecType.PinSubCategoryObject = TBaseStructure<FVector>::Get();
        if (!FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("SpfHandOffset"), VecType) ||
            !FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("SpfHandWeight"), FloatType) ||
            !FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("SpfSpringWeight"), FloatType)) return false;
        FKismetEditorUtilities::CompileBlueprint(BP);
        auto* ToComponent = Add<UAnimGraphNode_LocalToComponentSpace>(G, -864, 0, Empty);
        auto* IK = Add<UAnimGraphNode_TwoBoneIK>(G, -512, 0, [&](auto* N) {
            N->Node.IKBone.BoneName = Hand;
            N->Node.EffectorLocationSpace = BCS_BoneSpace;
            N->Node.EffectorTarget = FBoneSocketTarget(Hand);
            N->Node.JointTargetLocationSpace = BCS_BoneSpace;
            N->Node.JointTarget = FBoneSocketTarget(Elbow);
            N->Node.JointTargetLocation = FVector(0, -12, 0);
            N->Node.bAllowStretching = false;
        });
        auto* Spring = Add<UAnimGraphNode_SpringBone>(G, -64, 0, [&](auto* N) {
            N->Node.SpringBone.BoneName = SpringBone;
            N->Node.bLimitDisplacement = true;
            N->Node.MaxDisplacement = 2.0;
            N->Node.SpringStiffness = 120;
            N->Node.SpringDamping = 20;
        });
        auto* ToLocal = Add<UAnimGraphNode_ComponentToLocalSpace>(G, 320, 0, Empty);
        auto Var = [&](FName V, int32 X, int32 Y) {
            return Add<UK2Node_VariableGet>(G, X, Y, [&](auto* N){ N->VariableReference.SetSelfMember(V); });
        };
        if (!Connect(Pose, ToComponent) || !Connect(ToComponent, IK) || !Connect(IK, Spring) ||
            !Connect(Spring, ToLocal) || !Connect(ToLocal, Root) ||
            !Connect(Var(TEXT("SpfHandOffset"), -864, 160), IK, TEXT("EffectorLocation")) ||
            !Connect(Var(TEXT("SpfHandWeight"), -864, 256), IK, TEXT("Alpha")) ||
            !Connect(Var(TEXT("SpfSpringWeight"), -336, 320), Spring, TEXT("Alpha"))) return false;
    }
    FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
    FKismetEditorUtilities::CompileBlueprint(BP);
    if (BP->Status == BS_Error || !BP->GeneratedClass) return false;
    FSavePackageArgs Args;
    Args.TopLevelFlags = RF_Public | RF_Standalone;
    const FString Filename = FPackageName::LongPackageNameToFilename(Path, FPackageName::GetAssetPackageExtension());
    const bool Ok = UPackage::SavePackage(Package, BP, *Filename, Args);
    if (Ok) UE_LOG(LogTemp, Display, TEXT("SpfCreated %s"), *Path);
    return Ok;
}

struct FSpfModifyBoneSpec {
    FName BoneName;
    FName TranslationVar;
    FName RotationVar;
    FName ScaleVar;
    EBoneControlSpace TransSpace = BCS_ComponentSpace;
    EBoneControlSpace RotSpace = BCS_ComponentSpace;
    EBoneControlSpace ScaleSpace = BCS_BoneSpace;
    bool bPrePhysics = false;
    // Universal extensions (appended after bPrePhysics to keep legacy braced initializers intact):
    FName AlphaVar;                                    // Optional per-node override; NAME_None -> global AlphaVar unless bUseConstAlpha
    bool bUseConstAlpha = false;                       // True when alpha_var=none/const or constant-only modifier without alpha_var
    bool bHasAlphaVarKey = false;                      // Tracks explicit alpha_var= in spec
    float Alpha = 1.0f;                                // Constant alpha OR default value for per-node AlphaVar
    bool bHasConstTranslation = false;
    bool bHasConstRotation = false;
    bool bHasConstScale = false;
    FVector ConstTranslation = FVector::ZeroVector;    // cm
    FRotator ConstRotation = FRotator::ZeroRotator;    // Pitch, Yaw, Roll (deg)
    FVector ConstScale = FVector::OneVector;           // multiplier or additive delta
    EBoneModificationMode TransMode = BMM_Additive;
    EBoneModificationMode RotMode = BMM_Additive;
    EBoneModificationMode ScaleMode = BMM_Additive;
};

struct FSpfSpringBoneSpec {
    FName BoneName;
    float MaxDisplacement = 3.0f;
    float Stiffness = 140.0f;
    float Damping = 14.0f;
};

struct FSpfKawaiiColliderSpec {
    FString ChainId; // "*" or comma-separated chain IDs
    FString Type = TEXT("sphere"); // sphere | capsule | box | planar
    FName DrivingBone;
    FVector Offset = FVector::ZeroVector;
    FRotator Rotation = FRotator::ZeroRotator;
    float Radius = 5.0f;
    float Length = 10.0f;
    FVector Extent = FVector(5.0f, 5.0f, 5.0f);
    ESphericalLimitType LimitType = ESphericalLimitType::Outer;
};

struct FSpfKawaiiConstraintSpec {
    FString ChainId;
    FName Bone1;
    FName Bone2;
    bool bOverrideCompliance = false;
    EXPBDComplianceType ComplianceType = EXPBDComplianceType::Leather;
};

struct FSpfFallbackToggleGroupSpec {
    FString Id;
    FString Key;             // UE FKey name (e.g. "NumPadOne", "One", "F5", "None")
    FString Modifier;        // "None" | "Alt" | "Ctrl" | "Shift"
    int32 DefaultState = 0;
    TArray<int32> ManagedSlots;
    int32 StateCount = 0;
    TArray<TArray<int32>> StateHiddenSlots; // [StateIndex] -> hidden UE material slot IDs
};

struct FSpfAnimLayerSpec {
    FString Id;
    FString Mode = TEXT("layered_bone"); // layered_bone | additive | full
    FName SlotName = TEXT("SpfLayer");
    TArray<FName> RootBones;
    int32 BlendDepth = 0;
    bool bMeshSpaceRotation = false;
    float Alpha = 1.0f;
    FName AlphaVar; // Optional float UPROPERTY overriding blend weight / additive alpha
};

struct FSpfTwoBoneIKSpec {
    FName IKBone;
    FName EffectorBone;
    FName JointTargetBone;
    FVector EffectorOffset = FVector::ZeroVector;
    FVector JointTargetOffset = FVector(0.0f, -12.0f, 0.0f);
    FName EffectorVar;
    FName AlphaVar;
    bool bUseConstAlpha = false;
    bool bHasAlphaVarKey = false;
    float Alpha = 1.0f;
    EBoneControlSpace EffectorSpace = BCS_BoneSpace;
    EBoneControlSpace JointSpace = BCS_BoneSpace;
    bool bAllowStretching = false;
    bool bPrePhysics = true;
};

struct FSpfKawaiiChainSpec {
    FString Id;
    FString Tag;
    FName RootBone;
    TArray<FName> AdditionalRoots;
    TArray<FName> ExcludeBones;
    float DummyBoneLength = 0.0f;
    EBoneForwardAxis BoneForwardAxis = EBoneForwardAxis::X_Positive;
    EKawaiiPhysicsSimulationSpace SimulationSpace = EKawaiiPhysicsSimulationSpace::ComponentSpace;
    FName SimulationBaseBone;
    EPlanarConstraint PlanarConstraint = EPlanarConstraint::None;
    float Damping = 0.15f;
    float Stiffness = 0.18f;
    float WorldDampingLocation = 0.75f;
    float WorldDampingRotation = 0.75f;
    float Radius = 2.5f;
    float LimitAngle = 25.0f;
    float Alpha = 1.0f;
    FName AlphaVar;
    FVector Gravity = FVector::ZeroVector;
    bool bUseWorldSpaceGravity = true;
    bool bEnableWind = false;
    float WindScale = 1.0f;
    float TeleportDistanceThreshold = 300.0f;
    float TeleportRotationThreshold = 30.0f;
    int32 WarmUpFrames = 3;
    int32 LodThreshold = 1;
    bool bPrePhysics = false;
    EXPBDComplianceType GlobalComplianceType = EXPBDComplianceType::Leather;
    int32 ConstraintIterBefore = 1;
    int32 ConstraintIterAfter = 1;
    TArray<TPair<float, float>> DampingCurve;
    TArray<TPair<float, float>> StiffnessCurve;
    TArray<TPair<float, float>> WorldDampingLocCurve;
    TArray<TPair<float, float>> WorldDampingRotCurve;
    TArray<TPair<float, float>> RadiusCurve;
    TArray<TPair<float, float>> LimitAngleCurve;
};

EBoneControlSpace ParseBoneSpace(const FString& Raw, EBoneControlSpace Fallback) {
    const FString S = Raw.TrimStartAndEnd().ToLower();
    if (S == TEXT("bone") || S == TEXT("bcs_bonespace")) return BCS_BoneSpace;
    if (S == TEXT("component") || S == TEXT("bcs_componentspace")) return BCS_ComponentSpace;
    if (S == TEXT("parent") || S == TEXT("bcs_parentbonespace")) return BCS_ParentBoneSpace;
    if (S == TEXT("world") || S == TEXT("bcs_worldspace")) return BCS_WorldSpace;
    return Fallback;
}

EBoneModificationMode ParseModifyMode(const FString& Raw) {
    const FString S = Raw.TrimStartAndEnd().ToLower();
    if (S == TEXT("replace") || S == TEXT("existing") || S == TEXT("bmm_replace")) return BMM_Replace;
    return BMM_Additive;
}

EBoneForwardAxis ParseBoneForwardAxis(const FString& Raw) {
    const FString S = Raw.TrimStartAndEnd().ToLower();
    if (S == TEXT("x_negative") || S == TEXT("-x")) return EBoneForwardAxis::X_Negative;
    if (S == TEXT("y_positive") || S == TEXT("+y") || S == TEXT("y")) return EBoneForwardAxis::Y_Positive;
    if (S == TEXT("y_negative") || S == TEXT("-y")) return EBoneForwardAxis::Y_Negative;
    if (S == TEXT("z_positive") || S == TEXT("+z") || S == TEXT("z")) return EBoneForwardAxis::Z_Positive;
    if (S == TEXT("z_negative") || S == TEXT("-z")) return EBoneForwardAxis::Z_Negative;
    return EBoneForwardAxis::X_Positive;
}

EKawaiiPhysicsSimulationSpace ParseKawaiiSimSpace(const FString& Raw) {
    const FString S = Raw.TrimStartAndEnd().ToLower();
    if (S == TEXT("world") || S == TEXT("worldspace")) return EKawaiiPhysicsSimulationSpace::WorldSpace;
    if (S == TEXT("basebone") || S == TEXT("basebonespace")) return EKawaiiPhysicsSimulationSpace::BaseBoneSpace;
    return EKawaiiPhysicsSimulationSpace::ComponentSpace;
}

EPlanarConstraint ParsePlanarConstraint(const FString& Raw) {
    const FString S = Raw.TrimStartAndEnd().ToLower();
    if (S == TEXT("x")) return EPlanarConstraint::X;
    if (S == TEXT("y")) return EPlanarConstraint::Y;
    if (S == TEXT("z")) return EPlanarConstraint::Z;
    return EPlanarConstraint::None;
}

EXPBDComplianceType ParseComplianceType(const FString& Raw) {
    const FString S = Raw.TrimStartAndEnd().ToLower();
    if (S == TEXT("concrete")) return EXPBDComplianceType::Concrete;
    if (S == TEXT("wood")) return EXPBDComplianceType::Wood;
    if (S == TEXT("tendon")) return EXPBDComplianceType::Tendon;
    if (S == TEXT("rubber")) return EXPBDComplianceType::Rubber;
    if (S == TEXT("muscle")) return EXPBDComplianceType::Muscle;
    if (S == TEXT("fat")) return EXPBDComplianceType::Fat;
    return EXPBDComplianceType::Leather;
}

TArray<FName> ParseCsvBoneNames(const FString& Raw) {
    TArray<FName> Out;
    TArray<FString> Parts;
    Raw.ParseIntoArray(Parts, TEXT(","), true);
    for (FString P : Parts) {
        P = P.TrimStartAndEnd();
        if (!P.IsEmpty()) Out.Add(FName(*P));
    }
    return Out;
}

TArray<int32> ParseCsvIntList(const FString& Raw) {
    TArray<int32> Out;
    TArray<FString> Parts;
    Raw.ParseIntoArray(Parts, TEXT(","), true);
    for (FString P : Parts) {
        P = P.TrimStartAndEnd();
        if (!P.IsEmpty() && FCString::IsNumeric(*P)) {
            Out.AddUnique(FCString::Atoi(*P));
        }
    }
    return Out;
}

FVector ParseVec3Csv(const FString& Raw, const FVector& Fallback) {
    TArray<FString> Parts;
    Raw.ParseIntoArray(Parts, TEXT(","), true);
    if (Parts.Num() < 3) return Fallback;
    return FVector(FCString::Atod(*Parts[0].TrimStartAndEnd()),
                   FCString::Atod(*Parts[1].TrimStartAndEnd()),
                   FCString::Atod(*Parts[2].TrimStartAndEnd()));
}

FRotator ParseRotatorCsv(const FString& Raw, const FRotator& Fallback) {
    TArray<FString> Parts;
    Raw.ParseIntoArray(Parts, TEXT(","), true);
    if (Parts.Num() < 3) return Fallback;
    return FRotator(FCString::Atod(*Parts[0].TrimStartAndEnd()),
                    FCString::Atod(*Parts[1].TrimStartAndEnd()),
                    FCString::Atod(*Parts[2].TrimStartAndEnd()));
}

TArray<TPair<float, float>> ParseCurvePairs(const FString& Raw) {
    TArray<TPair<float, float>> Out;
    TArray<FString> Items;
    Raw.ParseIntoArray(Items, TEXT(","), true);
    for (FString Item : Items) {
        Item = Item.TrimStartAndEnd();
        FString Ts, Vs;
        if (Item.Split(TEXT(":"), &Ts, &Vs)) {
            Out.Emplace(FCString::Atof(*Ts.TrimStartAndEnd()), FCString::Atof(*Vs.TrimStartAndEnd()));
        }
    }
    return Out;
}

void ApplyCurvePairs(FRuntimeFloatCurve& Curve, const TArray<TPair<float, float>>& Pairs) {
    if (Pairs.IsEmpty()) return;
    FRichCurve* Rich = Curve.GetRichCurve();
    if (!Rich) return;
    Rich->Reset();
    for (const auto& KV : Pairs) {
        FKeyHandle H = Rich->AddKey(KV.Key, KV.Value);
        Rich->SetKeyInterpMode(H, RCIM_Cubic);
        Rich->SetKeyTangentMode(H, RCTM_Auto);
    }
}

void SetGameplayTagRaw(FGameplayTag& OutTag, const FString& RawTag) {
    const FString Trimmed = RawTag.TrimStartAndEnd();
    if (Trimmed.IsEmpty()) return;
    if (FNameProperty* NameProp = FindFProperty<FNameProperty>(FGameplayTag::StaticStruct(), TEXT("TagName"))) {
        NameProp->SetPropertyValue_InContainer(&OutTag, FName(*Trimmed));
    }
}

bool ColliderMatchesChain(const FString& SpecChainField, const FString& ChainId) {
    const FString Trimmed = SpecChainField.TrimStartAndEnd();
    if (Trimmed.IsEmpty() || Trimmed == TEXT("*")) return true;
    TArray<FString> Parts;
    Trimmed.ParseIntoArray(Parts, TEXT(","), true);
    for (FString P : Parts) {
        P = P.TrimStartAndEnd();
        if (P == TEXT("*") || P.Equals(ChainId, ESearchCase::IgnoreCase)) return true;
    }
    return false;
}

bool ParseCustomInteractSpecIni(
    const FString& SpecPath,
    TArray<FSpfModifyBoneSpec>& OutModify,
    TArray<FSpfSpringBoneSpec>& OutSprings,
    TArray<FSpfKawaiiChainSpec>& OutKawaiiChains,
    TArray<FSpfKawaiiColliderSpec>& OutKawaiiColliders,
    TArray<FSpfKawaiiConstraintSpec>& OutKawaiiConstraints,
    TArray<FSpfFallbackToggleGroupSpec>& OutFallbackToggles,
    TArray<FSpfAnimLayerSpec>& OutAnimLayers,
    TArray<FSpfTwoBoneIKSpec>& OutTwoBoneIKs,
    FName& OutAlphaVar,
    FName& OutSpringAlphaVar,
    FName& OutSpfManagedVar) {
    TArray<FString> Lines;
    if (!FFileHelper::LoadFileToStringArray(Lines, *SpecPath)) {
        UE_LOG(LogTemp, Error, TEXT("SpfCustomInteract: failed to read -SpecFile=%s"), *SpecPath);
        return false;
    }
    OutModify.Reset();
    OutSprings.Reset();
    OutKawaiiChains.Reset();
    OutKawaiiColliders.Reset();
    OutKawaiiConstraints.Reset();
    OutFallbackToggles.Reset();
    OutAnimLayers.Reset();
    OutTwoBoneIKs.Reset();
    OutAlphaVar = TEXT("SpfInteractAlpha");
    OutSpringAlphaVar = TEXT("SpfSpringAlpha");
    OutSpfManagedVar = TEXT("SpfManaged");

    enum class ESecKind { None, Meta, ModifyBone, SpringBone, KawaiiChain, KawaiiCollider, KawaiiConstraint, FallbackToggleGroup, AnimLayer, TwoBoneIK };
    ESecKind CurKind = ESecKind::None;
    FSpfModifyBoneSpec CurMod;
    FSpfSpringBoneSpec CurSpr;
    FSpfKawaiiChainSpec CurChain;
    FSpfKawaiiColliderSpec CurCol;
    FSpfKawaiiConstraintSpec CurCon;
    FSpfFallbackToggleGroupSpec CurToggle;
    FSpfAnimLayerSpec CurLayer;
    FSpfTwoBoneIKSpec CurIK;
    TMap<int32, TArray<int32>> CurToggleHiddenByState;
    auto Flush = [&]() {
        const bool bHasModVars = !CurMod.TranslationVar.IsNone() || !CurMod.RotationVar.IsNone() || !CurMod.ScaleVar.IsNone();
        const bool bHasModConsts = CurMod.bHasConstTranslation || CurMod.bHasConstRotation || CurMod.bHasConstScale;
        if (CurKind == ESecKind::ModifyBone && !CurMod.BoneName.IsNone() && (bHasModVars || bHasModConsts)) {
            if (!CurMod.bHasAlphaVarKey && !bHasModVars) {
                CurMod.bUseConstAlpha = true;
            }
            OutModify.Add(CurMod);
        } else if (CurKind == ESecKind::SpringBone && !CurSpr.BoneName.IsNone()) {
            OutSprings.Add(CurSpr);
        } else if (CurKind == ESecKind::KawaiiChain && !CurChain.RootBone.IsNone()) {
            if (CurChain.Id.IsEmpty()) CurChain.Id = CurChain.RootBone.ToString();
            OutKawaiiChains.Add(CurChain);
        } else if (CurKind == ESecKind::KawaiiCollider && !CurCol.DrivingBone.IsNone()) {
            OutKawaiiColliders.Add(CurCol);
        } else if (CurKind == ESecKind::KawaiiConstraint && !CurCon.Bone1.IsNone() && !CurCon.Bone2.IsNone()) {
            OutKawaiiConstraints.Add(CurCon);
        } else if (CurKind == ESecKind::FallbackToggleGroup && CurToggle.ManagedSlots.Num() > 0 && CurToggle.StateCount >= 2) {
            if (CurToggle.Id.IsEmpty()) CurToggle.Id = FString::Printf(TEXT("group_%d"), OutFallbackToggles.Num());
            CurToggle.DefaultState = FMath::Clamp(CurToggle.DefaultState, 0, CurToggle.StateCount - 1);
            CurToggle.StateHiddenSlots.SetNum(CurToggle.StateCount);
            for (const auto& Pair : CurToggleHiddenByState) {
                if (Pair.Key >= 0 && Pair.Key < CurToggle.StateCount) {
                    CurToggle.StateHiddenSlots[Pair.Key] = Pair.Value;
                }
            }
            OutFallbackToggles.Add(CurToggle);
        } else if (CurKind == ESecKind::AnimLayer && !CurLayer.SlotName.IsNone() &&
                   (CurLayer.Mode == TEXT("additive") || CurLayer.Mode == TEXT("full") || CurLayer.RootBones.Num() > 0)) {
            if (CurLayer.Id.IsEmpty()) CurLayer.Id = CurLayer.SlotName.ToString();
            OutAnimLayers.Add(CurLayer);
        } else if (CurKind == ESecKind::TwoBoneIK && !CurIK.IKBone.IsNone()) {
            if (CurIK.EffectorBone.IsNone()) CurIK.EffectorBone = CurIK.IKBone;
            if (!CurIK.bHasAlphaVarKey && CurIK.EffectorVar.IsNone()) CurIK.bUseConstAlpha = true;
            OutTwoBoneIKs.Add(CurIK);
        }
        CurMod = FSpfModifyBoneSpec{};
        CurSpr = FSpfSpringBoneSpec{};
        CurChain = FSpfKawaiiChainSpec{};
        CurCol = FSpfKawaiiColliderSpec{};
        CurCon = FSpfKawaiiConstraintSpec{};
        CurToggle = FSpfFallbackToggleGroupSpec{};
        CurLayer = FSpfAnimLayerSpec{};
        CurIK = FSpfTwoBoneIKSpec{};
        CurToggleHiddenByState.Reset();
    };

    for (const FString& RawLine : Lines) {
        FString Line = RawLine.TrimStartAndEnd();
        if (Line.IsEmpty() || Line.StartsWith(TEXT(";")) || Line.StartsWith(TEXT("#"))) continue;
        if (Line.StartsWith(TEXT("[")) && Line.EndsWith(TEXT("]"))) {
            Flush();
            const FString Sec = Line.Mid(1, Line.Len() - 2).TrimStartAndEnd();
            if (Sec.Equals(TEXT("Meta"), ESearchCase::IgnoreCase)) {
                CurKind = ESecKind::Meta;
            } else if (Sec.StartsWith(TEXT("ModifyBone"), ESearchCase::IgnoreCase)) {
                CurKind = ESecKind::ModifyBone;
            } else if (Sec.StartsWith(TEXT("SpringBone"), ESearchCase::IgnoreCase)) {
                CurKind = ESecKind::SpringBone;
            } else if (Sec.StartsWith(TEXT("KawaiiChain"), ESearchCase::IgnoreCase)) {
                CurKind = ESecKind::KawaiiChain;
            } else if (Sec.StartsWith(TEXT("KawaiiCollider"), ESearchCase::IgnoreCase)) {
                CurKind = ESecKind::KawaiiCollider;
            } else if (Sec.StartsWith(TEXT("KawaiiConstraint"), ESearchCase::IgnoreCase)) {
                CurKind = ESecKind::KawaiiConstraint;
            } else if (Sec.StartsWith(TEXT("FallbackToggleGroup"), ESearchCase::IgnoreCase)) {
                CurKind = ESecKind::FallbackToggleGroup;
            } else if (Sec.StartsWith(TEXT("AnimLayer"), ESearchCase::IgnoreCase)) {
                CurKind = ESecKind::AnimLayer;
            } else if (Sec.StartsWith(TEXT("TwoBoneIK"), ESearchCase::IgnoreCase)) {
                CurKind = ESecKind::TwoBoneIK;
            } else {
                CurKind = ESecKind::None;
            }
            continue;
        }
        FString Key, Val;
        if (!Line.Split(TEXT("="), &Key, &Val)) continue;
        Key = Key.TrimStartAndEnd().ToLower();
        Val = Val.TrimStartAndEnd();
        const bool bValTrue = (Val.Equals(TEXT("true"), ESearchCase::IgnoreCase) || Val == TEXT("1"));
        if (CurKind == ESecKind::Meta) {
            if (Key == TEXT("alpha_var") && !Val.IsEmpty()) OutAlphaVar = FName(*Val);
            else if (Key == TEXT("spring_alpha_var") && !Val.IsEmpty()) OutSpringAlphaVar = FName(*Val);
            else if (Key == TEXT("spf_managed_var") && !Val.IsEmpty()) OutSpfManagedVar = FName(*Val);
        } else if (CurKind == ESecKind::ModifyBone) {
            if (Key == TEXT("bone") && !Val.IsEmpty()) CurMod.BoneName = FName(*Val);
            else if (Key == TEXT("translation_var") && !Val.IsEmpty()) CurMod.TranslationVar = FName(*Val);
            else if (Key == TEXT("rotation_var") && !Val.IsEmpty()) CurMod.RotationVar = FName(*Val);
            else if (Key == TEXT("scale_var") && !Val.IsEmpty()) CurMod.ScaleVar = FName(*Val);
            else if (Key == TEXT("translation") && !Val.IsEmpty()) {
                CurMod.ConstTranslation = ParseVec3Csv(Val, FVector::ZeroVector);
                CurMod.bHasConstTranslation = true;
            }
            else if (Key == TEXT("rotation") && !Val.IsEmpty()) {
                CurMod.ConstRotation = ParseRotatorCsv(Val, FRotator::ZeroRotator);
                CurMod.bHasConstRotation = true;
            }
            else if (Key == TEXT("scale") && !Val.IsEmpty()) {
                CurMod.ConstScale = ParseVec3Csv(Val, FVector::OneVector);
                CurMod.bHasConstScale = true;
            }
            else if (Key == TEXT("translation_mode")) CurMod.TransMode = ParseModifyMode(Val);
            else if (Key == TEXT("rotation_mode")) CurMod.RotMode = ParseModifyMode(Val);
            else if (Key == TEXT("scale_mode")) CurMod.ScaleMode = ParseModifyMode(Val);
            else if (Key == TEXT("translation_space")) CurMod.TransSpace = ParseBoneSpace(Val, BCS_ComponentSpace);
            else if (Key == TEXT("rotation_space")) CurMod.RotSpace = ParseBoneSpace(Val, BCS_ComponentSpace);
            else if (Key == TEXT("scale_space")) CurMod.ScaleSpace = ParseBoneSpace(Val, BCS_BoneSpace);
            else if (Key == TEXT("alpha_var")) {
                CurMod.bHasAlphaVarKey = true;
                const FString Low = Val.ToLower();
                if (Low.IsEmpty() || Low == TEXT("none") || Low == TEXT("const") || Low == TEXT("static")) {
                    CurMod.bUseConstAlpha = true;
                    CurMod.AlphaVar = NAME_None;
                } else {
                    CurMod.bUseConstAlpha = false;
                    CurMod.AlphaVar = FName(*Val);
                }
            }
            else if (Key == TEXT("alpha")) CurMod.Alpha = FMath::Clamp(FCString::Atof(*Val), 0.0f, 1.0f);
            else if (Key == TEXT("pre_physics")) CurMod.bPrePhysics = bValTrue;
        } else if (CurKind == ESecKind::SpringBone) {
            if (Key == TEXT("bone") && !Val.IsEmpty()) CurSpr.BoneName = FName(*Val);
            else if (Key == TEXT("max_displacement")) CurSpr.MaxDisplacement = FMath::Max(0.1f, FCString::Atof(*Val));
            else if (Key == TEXT("stiffness")) CurSpr.Stiffness = FMath::Max(1.0f, FCString::Atof(*Val));
            else if (Key == TEXT("damping")) CurSpr.Damping = FMath::Max(0.1f, FCString::Atof(*Val));
        } else if (CurKind == ESecKind::KawaiiChain) {
            if (Key == TEXT("id") && !Val.IsEmpty()) CurChain.Id = Val;
            else if (Key == TEXT("tag") && !Val.IsEmpty()) CurChain.Tag = Val;
            else if ((Key == TEXT("root_bone") || Key == TEXT("bone")) && !Val.IsEmpty()) CurChain.RootBone = FName(*Val);
            else if (Key == TEXT("additional_roots")) CurChain.AdditionalRoots = ParseCsvBoneNames(Val);
            else if (Key == TEXT("exclude_bones")) CurChain.ExcludeBones = ParseCsvBoneNames(Val);
            else if (Key == TEXT("dummy_bone_length")) CurChain.DummyBoneLength = FMath::Max(0.0f, FCString::Atof(*Val));
            else if (Key == TEXT("bone_forward_axis")) CurChain.BoneForwardAxis = ParseBoneForwardAxis(Val);
            else if (Key == TEXT("simulation_space")) CurChain.SimulationSpace = ParseKawaiiSimSpace(Val);
            else if (Key == TEXT("simulation_base_bone") && !Val.IsEmpty()) CurChain.SimulationBaseBone = FName(*Val);
            else if (Key == TEXT("planar_constraint")) CurChain.PlanarConstraint = ParsePlanarConstraint(Val);
            else if (Key == TEXT("damping")) CurChain.Damping = FMath::Clamp(FCString::Atof(*Val), 0.0f, 1.0f);
            else if (Key == TEXT("stiffness")) CurChain.Stiffness = FMath::Clamp(FCString::Atof(*Val), 0.0f, 1.0f);
            else if (Key == TEXT("world_damping_location") || Key == TEXT("world_damping")) CurChain.WorldDampingLocation = FMath::Max(0.0f, FCString::Atof(*Val));
            else if (Key == TEXT("world_damping_rotation") || Key == TEXT("world_damping_rot")) CurChain.WorldDampingRotation = FMath::Max(0.0f, FCString::Atof(*Val));
            else if (Key == TEXT("radius")) CurChain.Radius = FMath::Max(0.0f, FCString::Atof(*Val));
            else if (Key == TEXT("limit_angle")) CurChain.LimitAngle = FMath::Clamp(FCString::Atof(*Val), 0.0f, 180.0f);
            else if (Key == TEXT("alpha")) CurChain.Alpha = FMath::Clamp(FCString::Atof(*Val), 0.0f, 1.0f);
            else if (Key == TEXT("alpha_var") && !Val.IsEmpty()) CurChain.AlphaVar = FName(*Val);
            else if (Key == TEXT("gravity")) CurChain.Gravity = ParseVec3Csv(Val, FVector::ZeroVector);
            else if (Key == TEXT("world_space_gravity")) CurChain.bUseWorldSpaceGravity = bValTrue;
            else if (Key == TEXT("enable_wind")) CurChain.bEnableWind = bValTrue;
            else if (Key == TEXT("wind_scale")) CurChain.WindScale = FMath::Max(0.0f, FCString::Atof(*Val));
            else if (Key == TEXT("teleport_distance")) CurChain.TeleportDistanceThreshold = FMath::Max(0.0f, FCString::Atof(*Val));
            else if (Key == TEXT("teleport_rotation")) CurChain.TeleportRotationThreshold = FMath::Max(0.0f, FCString::Atof(*Val));
            else if (Key == TEXT("warmup_frames")) CurChain.WarmUpFrames = FMath::Max(0, FCString::Atoi(*Val));
            else if (Key == TEXT("lod_threshold")) CurChain.LodThreshold = FMath::Clamp(FCString::Atoi(*Val), -1, 4);
            else if (Key == TEXT("pre_physics")) CurChain.bPrePhysics = bValTrue;
            else if (Key == TEXT("compliance_type")) CurChain.GlobalComplianceType = ParseComplianceType(Val);
            else if (Key == TEXT("constraint_iter_before")) CurChain.ConstraintIterBefore = FMath::Clamp(FCString::Atoi(*Val), 0, 8);
            else if (Key == TEXT("constraint_iter_after")) CurChain.ConstraintIterAfter = FMath::Clamp(FCString::Atoi(*Val), 0, 8);
            else if (Key == TEXT("damping_curve")) CurChain.DampingCurve = ParseCurvePairs(Val);
            else if (Key == TEXT("stiffness_curve")) CurChain.StiffnessCurve = ParseCurvePairs(Val);
            else if (Key == TEXT("world_damping_location_curve")) CurChain.WorldDampingLocCurve = ParseCurvePairs(Val);
            else if (Key == TEXT("world_damping_rotation_curve")) CurChain.WorldDampingRotCurve = ParseCurvePairs(Val);
            else if (Key == TEXT("radius_curve")) CurChain.RadiusCurve = ParseCurvePairs(Val);
            else if (Key == TEXT("limit_angle_curve")) CurChain.LimitAngleCurve = ParseCurvePairs(Val);
        } else if (CurKind == ESecKind::KawaiiCollider) {
            if (Key == TEXT("chain")) CurCol.ChainId = Val;
            else if (Key == TEXT("type")) CurCol.Type = Val.ToLower();
            else if ((Key == TEXT("driving_bone") || Key == TEXT("bone")) && !Val.IsEmpty()) CurCol.DrivingBone = FName(*Val);
            else if (Key == TEXT("offset")) CurCol.Offset = ParseVec3Csv(Val, FVector::ZeroVector);
            else if (Key == TEXT("rotation")) CurCol.Rotation = ParseRotatorCsv(Val, FRotator::ZeroRotator);
            else if (Key == TEXT("radius")) CurCol.Radius = FMath::Max(0.1f, FCString::Atof(*Val));
            else if (Key == TEXT("length")) CurCol.Length = FMath::Max(0.1f, FCString::Atof(*Val));
            else if (Key == TEXT("extent")) CurCol.Extent = ParseVec3Csv(Val, FVector(5.0f, 5.0f, 5.0f));
            else if (Key == TEXT("limit_type")) CurCol.LimitType = Val.Equals(TEXT("inner"), ESearchCase::IgnoreCase) ? ESphericalLimitType::Inner : ESphericalLimitType::Outer;
        } else if (CurKind == ESecKind::KawaiiConstraint) {
            if (Key == TEXT("chain")) CurCon.ChainId = Val;
            else if (Key == TEXT("bone1") && !Val.IsEmpty()) CurCon.Bone1 = FName(*Val);
            else if (Key == TEXT("bone2") && !Val.IsEmpty()) CurCon.Bone2 = FName(*Val);
            else if (Key == TEXT("compliance_type")) {
                CurCon.bOverrideCompliance = true;
                CurCon.ComplianceType = ParseComplianceType(Val);
            }
        } else if (CurKind == ESecKind::FallbackToggleGroup) {
            if (Key == TEXT("id")) CurToggle.Id = Val;
            else if (Key == TEXT("key")) CurToggle.Key = Val;
            else if (Key == TEXT("modifier")) CurToggle.Modifier = Val;
            else if (Key == TEXT("default_state")) CurToggle.DefaultState = FMath::Max(0, FCString::Atoi(*Val));
            else if (Key == TEXT("managed")) CurToggle.ManagedSlots = ParseCsvIntList(Val);
            else if (Key == TEXT("state_count")) CurToggle.StateCount = FMath::Max(0, FCString::Atoi(*Val));
            else if (Key.StartsWith(TEXT("state.")) && Key.EndsWith(TEXT(".hide"))) {
                const FString Mid = Key.Mid(6, Key.Len() - 11);
                if (!Mid.IsEmpty() && FCString::IsNumeric(*Mid)) {
                    const int32 SIdx = FCString::Atoi(*Mid);
                    CurToggleHiddenByState.Add(SIdx, ParseCsvIntList(Val));
                    if (SIdx + 1 > CurToggle.StateCount) CurToggle.StateCount = SIdx + 1;
                }
            }
        } else if (CurKind == ESecKind::AnimLayer) {
            if (Key == TEXT("id") && !Val.IsEmpty()) CurLayer.Id = Val;
            else if (Key == TEXT("mode") && !Val.IsEmpty()) CurLayer.Mode = Val.ToLower();
            else if (Key == TEXT("slot") && !Val.IsEmpty()) CurLayer.SlotName = FName(*Val);
            else if (Key == TEXT("root_bones") || Key == TEXT("bones")) CurLayer.RootBones = ParseCsvBoneNames(Val);
            else if (Key == TEXT("blend_depth")) CurLayer.BlendDepth = FMath::Clamp(FCString::Atoi(*Val), 0, 8);
            else if (Key == TEXT("mesh_space_rotation")) CurLayer.bMeshSpaceRotation = bValTrue;
            else if (Key == TEXT("alpha")) CurLayer.Alpha = FMath::Clamp(FCString::Atof(*Val), 0.0f, 1.0f);
            else if (Key == TEXT("alpha_var") && !Val.IsEmpty() && !Val.Equals(TEXT("none"), ESearchCase::IgnoreCase)) CurLayer.AlphaVar = FName(*Val);
        } else if (CurKind == ESecKind::TwoBoneIK) {
            if ((Key == TEXT("bone") || Key == TEXT("ik_bone")) && !Val.IsEmpty()) CurIK.IKBone = FName(*Val);
            else if (Key == TEXT("effector_bone") && !Val.IsEmpty()) CurIK.EffectorBone = FName(*Val);
            else if (Key == TEXT("joint_target_bone") && !Val.IsEmpty()) CurIK.JointTargetBone = FName(*Val);
            else if (Key == TEXT("effector_offset") && !Val.IsEmpty()) CurIK.EffectorOffset = ParseVec3Csv(Val, FVector::ZeroVector);
            else if (Key == TEXT("joint_target_offset") && !Val.IsEmpty()) CurIK.JointTargetOffset = ParseVec3Csv(Val, FVector(0.0f, -12.0f, 0.0f));
            else if (Key == TEXT("effector_var") && !Val.IsEmpty()) CurIK.EffectorVar = FName(*Val);
            else if (Key == TEXT("effector_space")) CurIK.EffectorSpace = ParseBoneSpace(Val, BCS_BoneSpace);
            else if (Key == TEXT("joint_space")) CurIK.JointSpace = ParseBoneSpace(Val, BCS_BoneSpace);
            else if (Key == TEXT("alpha")) CurIK.Alpha = FMath::Clamp(FCString::Atof(*Val), 0.0f, 1.0f);
            else if (Key == TEXT("alpha_var")) {
                CurIK.bHasAlphaVarKey = true;
                const FString Low = Val.ToLower();
                if (Low.IsEmpty() || Low == TEXT("none") || Low == TEXT("const") || Low == TEXT("static")) {
                    CurIK.bUseConstAlpha = true;
                    CurIK.AlphaVar = NAME_None;
                } else {
                    CurIK.bUseConstAlpha = false;
                    CurIK.AlphaVar = FName(*Val);
                }
            }
            else if (Key == TEXT("allow_stretching")) CurIK.bAllowStretching = bValTrue;
            else if (Key == TEXT("pre_physics")) CurIK.bPrePhysics = bValTrue;
        }
    }
    Flush();
    UE_LOG(LogTemp, Display, TEXT("SpfUnifiedPPABP: parsed %s -> layers=%d ik=%d modify=%d kawaii=%d colliders=%d constraints=%d spring=%d fallbackToggles=%d"),
        *SpecPath, OutAnimLayers.Num(), OutTwoBoneIKs.Num(), OutModify.Num(), OutKawaiiChains.Num(), OutKawaiiColliders.Num(), OutKawaiiConstraints.Num(), OutSprings.Num(), OutFallbackToggles.Num());
    return OutAnimLayers.Num() > 0 || OutTwoBoneIKs.Num() > 0 || OutModify.Num() > 0 || OutSprings.Num() > 0 || OutKawaiiChains.Num() > 0 || OutFallbackToggles.Num() > 0;
}

TArray<FSpfSpringBoneSpec> GetBodyInteractSprings() {
    return {
        {TEXT("Breast_Soft_L"), 3.0f, 140.0f, 14.0f},
        {TEXT("Breast_Soft_R"), 3.0f, 140.0f, 14.0f},
        {TEXT("Butt_L"),        2.5f, 140.0f, 14.0f},
        {TEXT("Butt_R"),        2.5f, 140.0f, 14.0f},
    };
}

TArray<FSpfModifyBoneSpec> GetBodyInteractSpecs() {
    TArray<FSpfModifyBoneSpec> Specs;
    // Pre-physics inertia kicks (placed BEFORE LinkedAnimGraph base PPABP to excite native KawaiiPhysics!)
    Specs.Add({TEXT("chest_1_l"),       TEXT("SpfChestKickL"),     NAME_None,              NAME_None,             BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, true});
    Specs.Add({TEXT("chest_1_r"),       TEXT("SpfChestKickR"),     NAME_None,              NAME_None,             BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, true});
    Specs.Add({TEXT("butt_L_root_jnt"), TEXT("SpfButtKickL"),      TEXT("SpfButtKickRotL"),NAME_None,             BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, true});
    Specs.Add({TEXT("butt_R_root_jnt"), TEXT("SpfButtKickR"),      TEXT("SpfButtKickRotR"),NAME_None,             BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, true});

    // Breast & Nipple soft interaction
    Specs.Add({TEXT("Breast_Soft_L"),   TEXT("SpfBreastLPos"),     TEXT("SpfBreastLRot"),  TEXT("SpfBreastLScale"), BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Nipple_L"),        TEXT("SpfNippleLPos"),     NAME_None,              TEXT("SpfNippleLScale"), BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Breast_Soft_R"),   TEXT("SpfBreastRPos"),     TEXT("SpfBreastRRot"),  TEXT("SpfBreastRScale"), BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Nipple_R"),        TEXT("SpfNippleRPos"),     NAME_None,              TEXT("SpfNippleRScale"), BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});

    // Dildo + Vaginal Canal Suction / Pinch (BCS_BoneSpace -> slides natively along the 22-deg canal axis!)
    Specs.Add({TEXT("Bone_Dildo_01"),       TEXT("SpfDildoPos"),       NAME_None, NAME_None,                 BCS_BoneSpace, BCS_BoneSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Vagina_Suction_Lip"),  TEXT("SpfSuctionLipPos"),  NAME_None, TEXT("SpfSuctionLipScale"),BCS_BoneSpace, BCS_BoneSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Vagina_Suction_Deep"), TEXT("SpfSuctionDeepPos"), NAME_None, TEXT("SpfSuctionDeepScale"),BCS_BoneSpace,BCS_BoneSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Vagina_Front_Pinch"),  TEXT("SpfVagFrontPos"),    NAME_None, NAME_None,                 BCS_BoneSpace, BCS_BoneSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Vagina_Back_Pinch"),   TEXT("SpfVagBackPos"),     NAME_None, NAME_None,                 BCS_BoneSpace, BCS_BoneSpace, BCS_BoneSpace, false});

    // Vulva / Belly / Anus (BCS_ComponentSpace)
    Specs.Add({TEXT("Vagina_01_l"),     TEXT("SpfVag01LPos"),      NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Vagina_01_r"),     TEXT("SpfVag01RPos"),      NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Vagina_02_l"),     TEXT("SpfVag02LPos"),      NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Vagina_02_r"),     TEXT("SpfVag02RPos"),      NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("duzi"),            TEXT("SpfBellyPos"),       NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Anus_control"),    TEXT("SpfAnusPos"),        NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});

    // 3-Stage Travelling Butt Shockwave (BCS_ComponentSpace)
    Specs.Add({TEXT("Butt_L"),          TEXT("SpfButtLPos"),       NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Butt_R"),          TEXT("SpfButtRPos"),       NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Butt_Wave1_L"),    TEXT("SpfButtWave1LPos"),  NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Butt_Wave1_R"),    TEXT("SpfButtWave1RPos"),  NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Butt_Wave2_L"),    TEXT("SpfButtWave2LPos"),  NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Butt_Wave2_R"),    TEXT("SpfButtWave2RPos"),  NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Butt_Wave3_L"),    TEXT("SpfButtWave3LPos"),  NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    Specs.Add({TEXT("Butt_Wave3_R"),    TEXT("SpfButtWave3RPos"),  NAME_None, NAME_None, BCS_ComponentSpace, BCS_ComponentSpace, BCS_BoneSpace, false});
    return Specs;
}

USkeleton* ImportFbxSkeletalMesh(const FString& FbxPath, const FString& DestFolder, const FString& DestName, const FString& TargetSkeletonPkg = TEXT("")) {
    FString ImportFolder = DestFolder;
    FString ImportAssetName = DestName;
    FString ExactSkelPkg = TargetSkeletonPkg;
    USkeleton* ExistingTargetSkel = nullptr;
    if (!ExactSkelPkg.IsEmpty()) {
        int32 DotIdx = INDEX_NONE;
        if (ExactSkelPkg.FindLastChar(TEXT('.'), DotIdx)) ExactSkelPkg = ExactSkelPkg.Left(DotIdx);
        // Import temporary dummy mesh/skeleton under the exact target Skeleton folder so the Skeleton package path matches the game!
        ImportFolder = FPackageName::GetLongPackagePath(ExactSkelPkg);
        const FString SkelShort = FPackageName::GetShortName(ExactSkelPkg);
        const FString ExistingSkelObjPath = ExactSkelPkg + TEXT(".") + SkelShort;
        ExistingTargetSkel = LoadObject<USkeleton>(nullptr, *ExistingSkelObjPath);
        if (SkelShort.EndsWith(TEXT("_Skeleton"), ESearchCase::IgnoreCase)) {
            ImportAssetName = SkelShort.Left(SkelShort.Len() - 9);
        } else {
            ImportAssetName = SkelShort + TEXT("_TmpMesh");
        }
    }

    UAssetImportTask* Task = NewObject<UAssetImportTask>();
    Task->Filename = FbxPath;
    Task->DestinationPath = ImportFolder;
    Task->DestinationName = ImportAssetName;
    Task->bReplaceExisting = true;
    Task->bAutomated = true;
    Task->bSave = true;

    UFbxImportUI* UI = NewObject<UFbxImportUI>();
    UI->bImportAsSkeletal = true;
    UI->bImportMesh = true;
    UI->MeshTypeToImport = FBXIT_SkeletalMesh;
    UI->Skeleton = ExistingTargetSkel;
    UI->bImportAnimations = false;
    UI->bImportMaterials = false;
    UI->bImportTextures = false;
    UI->bCreatePhysicsAsset = false;
    UI->SkeletalMeshImportData->bImportMorphTargets = true;
    UI->SkeletalMeshImportData->bUpdateSkeletonReferencePose = true;
    UI->SkeletalMeshImportData->bUseT0AsRefPose = true;
    Task->Options = UI;

    FAssetToolsModule& AssetToolsModule = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");
    AssetToolsModule.Get().ImportAssetTasks({Task});

    USkeleton* ResultSkel = nullptr;
    for (UObject* Obj : Task->GetObjects()) {
        if (auto* SkMesh = Cast<USkeletalMesh>(Obj)) {
            UE_LOG(LogTemp, Display, TEXT("SpfImported SkeletalMesh: %s morphs=%d"), *SkMesh->GetPathName(), SkMesh->GetMorphTargets().Num());
            if (USkeleton* Skel = SkMesh->GetSkeleton()) {
                // Ensure every bone from the freshly imported FBX SkeletalMesh (including newly added custom physics bones)
                // is merged into ResultSkel's bone tree before building KawaiiPhysics / ModifyBone nodes!
                Skel->MergeAllBonesToBoneTree(SkMesh);
                ResultSkel = Skel;
                break;
            }
        }
        if (auto* Skel = Cast<USkeleton>(Obj)) {
            ResultSkel = Skel;
            break;
        }
    }
    if (!ResultSkel) {
        const FString SkelPath = ImportFolder / (ImportAssetName + TEXT("_Skeleton.")) + ImportAssetName + TEXT("_Skeleton");
        ResultSkel = LoadObject<USkeleton>(nullptr, *SkelPath);
    }
    if (ResultSkel && !ExactSkelPkg.IsEmpty()) {
        const FString CurPkg = ResultSkel->GetOutermost()->GetName();
        if (!CurPkg.Equals(ExactSkelPkg, ESearchCase::IgnoreCase)) {
            const FString DstDir = FPackageName::GetLongPackagePath(ExactSkelPkg);
            const FString DstName = FPackageName::GetShortName(ExactSkelPkg);
            TArray<FAssetRenameData> Renames;
            Renames.Emplace(ResultSkel, DstDir, DstName);
            AssetToolsModule.Get().RenameAssets(Renames);
            const FString RenamedObjPath = ExactSkelPkg + TEXT(".") + DstName;
            if (USkeleton* Reloaded = LoadObject<USkeleton>(nullptr, *RenamedObjPath)) {
                ResultSkel = Reloaded;
            }
        }
        // Always persist the refreshed USkeleton package so cook staging sees every newly merged custom bone.
        if (UPackage* SkelPkg = ResultSkel->GetOutermost()) {
            FSavePackageArgs SaveArgs;
            SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
            const FString SkelFile = FPackageName::LongPackageNameToFilename(SkelPkg->GetName(), FPackageName::GetAssetPackageExtension());
            UPackage::SavePackage(SkelPkg, ResultSkel, *SkelFile, SaveArgs);
        }
        UE_LOG(LogTemp, Display, TEXT("SpfImported Skeleton (exact path): %s bones=%d"), *ResultSkel->GetPathName(), ResultSkel->GetReferenceSkeleton().GetNum());
    }
    return ResultSkel;
}

void DumpInteractiveBoneAxes(USkeleton* Skeleton) {
    const FReferenceSkeleton& Ref = Skeleton->GetReferenceSkeleton();
    const TArray<FTransform>& LocalPoses = Ref.GetRefBonePose();
    TArray<FTransform> CompPoses;
    CompPoses.SetNum(Ref.GetNum());
    for (int32 i = 0; i < Ref.GetNum(); ++i) {
        const int32 ParentIdx = Ref.GetParentIndex(i);
        CompPoses[i] = (ParentIdx == INDEX_NONE) ? LocalPoses[i] : (LocalPoses[i] * CompPoses[ParentIdx]);
    }
    const TArray<FName> WatchBones = {
        TEXT("pelvis"), TEXT("chest_1_l"), TEXT("chest_2_l"),
        TEXT("Breast_Soft_L"), TEXT("Breast_Soft_R"), TEXT("Nipple_L"), TEXT("Nipple_R"),
        TEXT("Bone_Dildo_01"), TEXT("Vagina_Suction_Lip"), TEXT("Vagina_Suction_Deep"),
        TEXT("Vagina_01_l"), TEXT("duzi"), TEXT("Anus_control"),
        TEXT("butt_L_root_jnt"), TEXT("Butt_L"), TEXT("Butt_Wave1_L"), TEXT("Butt_Wave2_L"), TEXT("Butt_Wave3_L")
    };
    UE_LOG(LogTemp, Display, TEXT("=== UE 5.4 COMPONENT-SPACE BONE AXES ==="));
    for (FName BN : WatchBones) {
        const int32 Idx = Ref.FindBoneIndex(BN);
        if (Idx == INDEX_NONE) continue;
        const FTransform& T = CompPoses[Idx];
        const FVector Pos = T.GetLocation();
        const FVector AX = T.GetUnitAxis(EAxis::X);
        const FVector AY = T.GetUnitAxis(EAxis::Y);
        const FVector AZ = T.GetUnitAxis(EAxis::Z);
        UE_LOG(LogTemp, Display, TEXT("  %-20s pos=(%+7.2f,%+7.2f,%+7.2f) X=(%+.2f,%+.2f,%+.2f) Y=(%+.2f,%+.2f,%+.2f) Z=(%+.2f,%+.2f,%+.2f)"),
            *BN.ToString(), Pos.X, Pos.Y, Pos.Z, AX.X, AX.Y, AX.Z, AY.X, AY.Y, AY.Z, AZ.X, AZ.Y, AZ.Z);
    }
}

UPackage* PreparePackageForOverwrite(const FString& PkgPath) {
    if (UPackage* LoadedPkg = FindPackage(nullptr, *PkgPath)) {
        LoadedPkg->FullyLoad();
        TArray<UObject*> ObjectsInPkg;
        GetObjectsWithPackage(LoadedPkg, ObjectsInPkg, false);
        for (UObject* Obj : ObjectsInPkg) {
            if (!Obj || Obj->GetOuter() != LoadedPkg) continue;
            Obj->ClearFlags(RF_Public | RF_Standalone);
            const FName UniqueName = MakeUniqueObjectName(GetTransientPackage(), Obj->GetClass(), TEXT("SPF_Evicted"));
            Obj->Rename(*UniqueName.ToString(), GetTransientPackage(),
                REN_DontCreateRedirectors | REN_NonTransactional | REN_ForceNoResetLoaders);
        }
        LoadedPkg->MarkPackageDirty();
        return LoadedPkg;
    }
    if (FPackageName::DoesPackageExist(PkgPath)) {
        const FString Filename = FPackageName::LongPackageNameToFilename(PkgPath, FPackageName::GetAssetPackageExtension());
        IFileManager::Get().Delete(*Filename, false, true, true);
    }
    return CreatePackage(*PkgPath);
}

UClass* EnsureStubBasePPABP(USkeleton* Skeleton, const FString& BasePkgPath, bool bForceRebuild = false) {
    FString PkgPath = BasePkgPath;
    int32 DotIdx = INDEX_NONE;
    if (PkgPath.FindLastChar(TEXT('.'), DotIdx)) PkgPath = PkgPath.Left(DotIdx);
    const FString AssetName = FPackageName::GetShortName(PkgPath);
    const FString BpObjPath = PkgPath + TEXT(".") + AssetName;
    const FString ClassPath = PkgPath + TEXT(".") + AssetName + TEXT("_C");
    if (UAnimBlueprint* ExistingBP = LoadObject<UAnimBlueprint>(nullptr, *BpObjPath)) {
        bool bHasRoot = false, bHasInput = false;
        for (auto Graph : ExistingBP->FunctionGraphs) {
            for (auto N : Graph->Nodes) {
                if (N->IsA<UAnimGraphNode_Root>()) bHasRoot = true;
                if (N->IsA<UAnimGraphNode_LinkedInputPose>()) bHasInput = true;
            }
        }
        if (ExistingBP->TargetSkeleton == Skeleton && bHasRoot && bHasInput) {
            if (bForceRebuild || !ExistingBP->GeneratedClass) {
                FKismetEditorUtilities::CompileBlueprint(ExistingBP);
                if (ExistingBP->Status != BS_Error && ExistingBP->GeneratedClass) {
                    UPackage* ExistingPkg = ExistingBP->GetOutermost();
                    ExistingPkg->FullyLoad();
                    FSavePackageArgs SaveArgs;
                    SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
                    const FString Filename = FPackageName::LongPackageNameToFilename(PkgPath, FPackageName::GetAssetPackageExtension());
                    UPackage::SavePackage(ExistingPkg, ExistingBP, *Filename, SaveArgs);
                }
            }
            if (ExistingBP->GeneratedClass) {
                return ExistingBP->GeneratedClass;
            }
        }
    } else if (!bForceRebuild) {
        if (UClass* Existing = LoadObject<UClass>(nullptr, *ClassPath)) {
            return Existing;
        }
    }
    UPackage* Package = PreparePackageForOverwrite(PkgPath);
    UAnimBlueprintFactory* Factory = NewObject<UAnimBlueprintFactory>();
    Factory->ParentClass = UAnimInstance::StaticClass();
    Factory->TargetSkeleton = Skeleton;
    UAnimBlueprint* BP = Cast<UAnimBlueprint>(static_cast<UFactory*>(Factory)->FactoryCreateNew(
        UAnimBlueprint::StaticClass(), Package, *AssetName, RF_Public | RF_Standalone, nullptr, GWarn));
    if (!BP) return nullptr;
    FAssetRegistryModule::AssetCreated(BP);
    UAnimGraphNode_Root* Root = nullptr;
    for (auto Graph : BP->FunctionGraphs) {
        for (auto N : Graph->Nodes) if (auto R = Cast<UAnimGraphNode_Root>(N)) Root = R;
    }
    if (!Root) return nullptr;
    UEdGraph* G = Root->GetGraph();
    auto* Pose = Add<UAnimGraphNode_LinkedInputPose>(G, -400, 0, [](auto*) {});
    if (!Connect(Pose, Root)) return nullptr;
    FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
    FKismetEditorUtilities::CompileBlueprint(BP);
    if (BP->Status == BS_Error || !BP->GeneratedClass) return nullptr;
    FSavePackageArgs Args;
    Args.TopLevelFlags = RF_Public | RF_Standalone;
    const FString Filename = FPackageName::LongPackageNameToFilename(PkgPath, FPackageName::GetAssetPackageExtension());
    UPackage::SavePackage(Package, BP, *Filename, Args);
    UE_LOG(LogTemp, Display, TEXT("SpfCreated stub base PPABP (DO NOT PAK): %s"), *PkgPath);
    return BP->GeneratedClass;
}

bool BuildFallbackToggleEventGraph(
    UAnimBlueprint* BP,
    const TArray<FSpfFallbackToggleGroupSpec>& Groups,
    FName SpfManagedVar) {
    if (!BP || Groups.IsEmpty()) return true;

    UEdGraph* EvGraph = FBlueprintEditorUtils::FindEventGraph(BP);
    if (!EvGraph) {
        UE_LOG(LogTemp, Error, TEXT("SpfFallbackToggles: AnimBlueprint has no EventGraph."));
        return false;
    }
    const UEdGraphSchema* Schema = EvGraph->GetSchema();
    auto LinkPins = [&](UEdGraphPin* From, UEdGraphPin* To, const TCHAR* Tag) -> bool {
        if (!From || !To) {
            UE_LOG(LogTemp, Error, TEXT("SpfFallbackToggles: null pin at %s (From=%p To=%p)"), Tag, From, To);
            return false;
        }
        if (!Schema->TryCreateConnection(From, To)) {
            UE_LOG(LogTemp, Error, TEXT("SpfFallbackToggles: TryCreateConnection failed at %s (%s.%s -> %s.%s)"),
                Tag,
                *From->GetOwningNode()->GetName(), *From->PinName.ToString(),
                *To->GetOwningNode()->GetName(), *To->PinName.ToString());
            return false;
        }
        return true;
    };
    auto ExecIn = [](UEdGraphNode* N) -> UEdGraphPin* {
        return N ? N->FindPin(UEdGraphSchema_K2::PN_Execute, EGPD_Input) : nullptr;
    };
    auto ExecOut = [](UEdGraphNode* N) -> UEdGraphPin* {
        return N ? N->FindPin(UEdGraphSchema_K2::PN_Then, EGPD_Output) : nullptr;
    };
    auto AddCall = [&](UClass* OwnerCls, FName FnName, int32 X, int32 Y) -> UK2Node_CallFunction* {
        UFunction* Fn = OwnerCls ? OwnerCls->FindFunctionByName(FnName) : nullptr;
        if (!Fn) {
            UE_LOG(LogTemp, Error, TEXT("SpfFallbackToggles: UFunction not found: %s::%s"),
                OwnerCls ? *OwnerCls->GetName() : TEXT("null"), *FnName.ToString());
            return nullptr;
        }
        return Add<UK2Node_CallFunction>(EvGraph, X, Y, [&](UK2Node_CallFunction* N) {
            N->SetFromFunction(Fn);
        });
    };
    auto AddSelfCall = [&](FName FnName, int32 X, int32 Y) -> UK2Node_CallFunction* {
        return Add<UK2Node_CallFunction>(EvGraph, X, Y, [&](UK2Node_CallFunction* N) {
            N->FunctionReference.SetSelfMember(FnName);
        });
    };
    auto VarGet = [&](FName V, int32 X, int32 Y) -> UK2Node_VariableGet* {
        return Add<UK2Node_VariableGet>(EvGraph, X, Y, [&](UK2Node_VariableGet* N) {
            N->VariableReference.SetSelfMember(V);
        });
    };
    auto VarSet = [&](FName V, int32 X, int32 Y) -> UK2Node_VariableSet* {
        return Add<UK2Node_VariableSet>(EvGraph, X, Y, [&](UK2Node_VariableSet* N) {
            N->VariableReference.SetSelfMember(V);
        });
    };

    const FName InitDoneVar = TEXT("SpfFallbackInitDone");
    TArray<FName> StateVars;
    StateVars.Reserve(Groups.Num());
    for (int32 gi = 0; gi < Groups.Num(); ++gi) {
        StateVars.Add(*FString::Printf(TEXT("SpfFallbackState_%d"), gi));
    }

    FEdGraphPinType BoolType;
    BoolType.PinCategory = UEdGraphSchema_K2::PC_Boolean;
    FEdGraphPinType IntType;
    IntType.PinCategory = UEdGraphSchema_K2::PC_Int;

    // 1) Shared helper CustomEvent: SpfSetSlotVis(int32 MaterialID, bool bShow) -> applies ShowMaterialSection across LOD 0..3
    const FName SetSlotFnName = TEXT("SpfSetSlotVis");
    auto* SetSlotEv = Add<UK2Node_CustomEvent>(EvGraph, 0, 1200, [&](UK2Node_CustomEvent* N) {
        N->CustomFunctionName = SetSlotFnName;
    });
    UEdGraphPin* EvMatIdPin = SetSlotEv->CreateUserDefinedPin(TEXT("MaterialID"), IntType, EGPD_Output);
    UEdGraphPin* EvShowPin = SetSlotEv->CreateUserDefinedPin(TEXT("bShow"), BoolType, EGPD_Output);
    if (!EvMatIdPin || !EvShowPin) {
        UE_LOG(LogTemp, Error, TEXT("SpfFallbackToggles: failed to create user-defined pins on SpfSetSlotVis."));
        return false;
    }

    auto* GetCompNode = AddCall(UAnimInstance::StaticClass(), TEXT("GetOwningComponent"), 220, 1340);
    auto* ValidCompNode = AddCall(UKismetSystemLibrary::StaticClass(), TEXT("IsValid"), 460, 1340);
    auto* BranchComp = Add<UK2Node_IfThenElse>(EvGraph, 460, 1200, [](auto*) {});
    if (!GetCompNode || !ValidCompNode) return false;
    UEdGraphPin* CompRetPin = GetCompNode->GetReturnValuePin();
    UEdGraphPin* CurSetExec = ExecOut(SetSlotEv);
    if (!GetCompNode->IsNodePure()) {
        if (!LinkPins(CurSetExec, ExecIn(GetCompNode), TEXT("SetSlot->GetComp"))) return false;
        CurSetExec = ExecOut(GetCompNode);
    }
    if (!LinkPins(CompRetPin, ValidCompNode->FindPin(TEXT("Object"), EGPD_Input), TEXT("Comp->IsValid"))) return false;
    if (!ValidCompNode->IsNodePure()) {
        if (!LinkPins(CurSetExec, ExecIn(ValidCompNode), TEXT("GetComp->IsValid"))) return false;
        CurSetExec = ExecOut(ValidCompNode);
    }
    if (!LinkPins(CurSetExec, ExecIn(BranchComp), TEXT("SetSlot->BranchComp")) ||
        !LinkPins(ValidCompNode->GetReturnValuePin(), BranchComp->GetConditionPin(), TEXT("IsValidComp->Cond"))) {
        return false;
    }
    UEdGraphPin* LodExec = BranchComp->GetThenPin();
    for (int32 Lod = 0; Lod < 4; ++Lod) {
        auto* ShowNode = AddCall(USkinnedMeshComponent::StaticClass(), TEXT("ShowMaterialSection"), 760 + Lod * 340, 1200);
        if (!ShowNode) return false;
        if (!LinkPins(LodExec, ExecIn(ShowNode), TEXT("LodChain->ShowMaterialSection")) ||
            !LinkPins(CompRetPin, ShowNode->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input), TEXT("Comp->ShowSelf")) ||
            !LinkPins(EvMatIdPin, ShowNode->FindPin(TEXT("MaterialID"), EGPD_Input), TEXT("MatId->Show")) ||
            !LinkPins(EvShowPin, ShowNode->FindPin(TEXT("bShow"), EGPD_Input), TEXT("bShow->Show"))) {
            return false;
        }
        if (UEdGraphPin* SecPin = ShowNode->FindPin(TEXT("SectionIndex"), EGPD_Input)) SecPin->DefaultValue = TEXT("-1");
        if (UEdGraphPin* LodPin = ShowNode->FindPin(TEXT("LODIndex"), EGPD_Input)) LodPin->DefaultValue = FString::FromInt(Lod);
        LodExec = ExecOut(ShowNode);
    }

    // Compile once so SkeletonGeneratedClass exposes SpfSetSlotVis as a callable Self UFunction
    FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
    FKismetEditorUtilities::CompileBlueprint(BP);

    // 2) Per-group Apply CustomEvent: SpfApplyGroup_<gi>
    TArray<FName> ApplyEvNames;
    ApplyEvNames.Reserve(Groups.Num());
    for (int32 gi = 0; gi < Groups.Num(); ++gi) {
        const FSpfFallbackToggleGroupSpec& GSpec = Groups[gi];
        const FName ApplyName(*FString::Printf(TEXT("SpfApplyGroup_%d"), gi));
        ApplyEvNames.Add(ApplyName);
        const int32 BaseY = 1700 + gi * 640;

        auto* ApplyEv = Add<UK2Node_CustomEvent>(EvGraph, 0, BaseY, [&](UK2Node_CustomEvent* N) {
            N->CustomFunctionName = ApplyName;
        });
        auto* StateGet = VarGet(StateVars[gi], 160, BaseY + 140);
        auto* SwNode = Add<UK2Node_SwitchInteger>(EvGraph, 340, BaseY, [&](UK2Node_SwitchInteger* N) {
            N->StartIndex = 0;
        });
        for (int32 s = 0; s < GSpec.StateCount; ++s) {
            SwNode->AddPinToSwitchNode();
        }
        if (!LinkPins(ExecOut(ApplyEv), ExecIn(SwNode), TEXT("ApplyEv->Switch")) ||
            !LinkPins(StateGet->GetValuePin(), SwNode->GetSelectionPin(), TEXT("State->SwitchSel"))) {
            return false;
        }

        for (int32 s = 0; s < GSpec.StateCount; ++s) {
            UEdGraphPin* CasePin = SwNode->FindPin(SwNode->GetPinNameGivenIndex(s), EGPD_Output);
            if (!CasePin) {
                UE_LOG(LogTemp, Error, TEXT("SpfFallbackToggles: missing SwitchInteger pin %d on group %d"), s, gi);
                return false;
            }
            const TArray<int32>& HiddenSlots = GSpec.StateHiddenSlots[s];
            UEdGraphPin* CurCaseExec = CasePin;
            for (int32 mi = 0; mi < GSpec.ManagedSlots.Num(); ++mi) {
                const int32 SlotId = GSpec.ManagedSlots[mi];
                const bool bShow = !HiddenSlots.Contains(SlotId);
                auto* CallSet = AddSelfCall(SetSlotFnName, 660 + mi * 280, BaseY + s * 140);
                if (!LinkPins(CurCaseExec, ExecIn(CallSet), TEXT("Case->SpfSetSlotVis"))) return false;
                if (UEdGraphPin* Mp = CallSet->FindPin(TEXT("MaterialID"), EGPD_Input)) Mp->DefaultValue = FString::FromInt(SlotId);
                if (UEdGraphPin* Bp = CallSet->FindPin(TEXT("bShow"), EGPD_Input)) Bp->DefaultValue = bShow ? TEXT("true") : TEXT("false");
                CurCaseExec = ExecOut(CallSet);
            }
        }
    }

    // Compile once so SkeletonGeneratedClass exposes SpfApplyGroup_0..G-1 as callable Self UFunctions
    FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
    FKismetEditorUtilities::CompileBlueprint(BP);

    // 3) Main Event BlueprintUpdateAnimation:
    //    if (SpfManaged) return; // 0 polling & 0 conflict when SPF.asi is active!
    //    if (!SpfFallbackInitDone) { SpfFallbackInitDone = true; ApplyAllGroups(); }
    //    PC = GetPlayerController(Self, 0); if (IsValid(PC)) { check each bound hotkey -> cycle & apply }
    UK2Node_Event* UpdateEv = nullptr;
    for (UEdGraphNode* Node : EvGraph->Nodes) {
        if (auto* Ev = Cast<UK2Node_Event>(Node)) {
            if (Ev->EventReference.GetMemberName() == TEXT("BlueprintUpdateAnimation")) {
                UpdateEv = Ev;
                break;
            }
        }
    }
    if (UpdateEv) {
        UpdateEv->SetEnabledState(ENodeEnabledState::Enabled, false);
        if (UEdGraphPin* OldThen = ExecOut(UpdateEv)) OldThen->BreakAllPinLinks();
        UpdateEv->NodePosX = 0;
        UpdateEv->NodePosY = 0;
    } else {
        UpdateEv = Add<UK2Node_Event>(EvGraph, 0, 0, [](UK2Node_Event* N) {
            N->EventReference.SetExternalMember(TEXT("BlueprintUpdateAnimation"), UAnimInstance::StaticClass());
            N->bOverrideFunction = true;
        });
    }

    auto* ManagedGet = VarGet(SpfManagedVar, 180, 120);
    auto* BranchManaged = Add<UK2Node_IfThenElse>(EvGraph, 340, 0, [](auto*) {});
    if (!LinkPins(ExecOut(UpdateEv), ExecIn(BranchManaged), TEXT("Update->BranchManaged")) ||
        !LinkPins(ManagedGet->GetValuePin(), BranchManaged->GetConditionPin(), TEXT("SpfManaged->Cond"))) {
        return false;
    }
    // BranchManaged->GetThenPin() intentionally left unconnected -> immediate return when SPF.asi manages this mesh!

    // Collect groups that have a valid UE hotkey bound
    TArray<int32> HotkeyGroupIndices;
    for (int32 gi = 0; gi < Groups.Num(); ++gi) {
        const FString K = Groups[gi].Key.TrimStartAndEnd();
        if (K.IsEmpty() || K.Equals(TEXT("None"), ESearchCase::IgnoreCase)) continue;
        if (!FKey(*K).IsValid()) {
            UE_LOG(LogTemp, Warning, TEXT("SpfFallbackToggles: ignoring invalid UE key '%s' on group '%s'"), *K, *Groups[gi].Id);
            continue;
        }
        HotkeyGroupIndices.Add(gi);
    }

    auto* SeqMain = Add<UK2Node_ExecutionSequence>(EvGraph, 600, 0, [](auto*) {});
    if (!LinkPins(BranchManaged->GetElsePin(), ExecIn(SeqMain), TEXT("NotSpf->SeqMain"))) return false;

    // 3a) SeqMain Then_0: One-time default state initialization
    {
        auto* InitGet = VarGet(InitDoneVar, 740, -100);
        auto* BranchInit = Add<UK2Node_IfThenElse>(EvGraph, 900, -200, [](auto*) {});
        auto* InitSet = VarSet(InitDoneVar, 1180, -200);
        if (UEdGraphPin* ValPin = InitSet->FindPin(InitDoneVar, EGPD_Input)) ValPin->DefaultValue = TEXT("true");
        if (!LinkPins(SeqMain->GetThenPinGivenIndex(0), ExecIn(BranchInit), TEXT("Seq0->BranchInit")) ||
            !LinkPins(InitGet->GetValuePin(), BranchInit->GetConditionPin(), TEXT("InitDone->Cond")) ||
            !LinkPins(BranchInit->GetElsePin(), ExecIn(InitSet), TEXT("NotInit->SetInit"))) {
            return false;
        }
        UEdGraphPin* InitExec = ExecOut(InitSet);
        for (int32 gi = 0; gi < Groups.Num(); ++gi) {
            auto* CallApply = AddSelfCall(ApplyEvNames[gi], 1440 + gi * 260, -200);
            if (!LinkPins(InitExec, ExecIn(CallApply), TEXT("Init->ApplyGroup"))) return false;
            InitExec = ExecOut(CallApply);
        }
    }

    // 3b) SeqMain Then_1: Per-frame lightweight hotkey polling (ONLY when SpfManaged == false!)
    if (HotkeyGroupIndices.Num() > 0) {
        auto* SelfNode = Add<UK2Node_Self>(EvGraph, 720, 260, [](auto*) {});
        auto* GetPC = AddCall(UGameplayStatics::StaticClass(), TEXT("GetPlayerController"), 900, 240);
        auto* ValidPC = AddCall(UKismetSystemLibrary::StaticClass(), TEXT("IsValid"), 1160, 240);
        auto* BranchPC = Add<UK2Node_IfThenElse>(EvGraph, 1160, 100, [](auto*) {});
        if (!GetPC || !ValidPC) return false;
        if (!LinkPins(SelfNode->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Output),
                      GetPC->FindPin(TEXT("WorldContextObject"), EGPD_Input), TEXT("Self->GetPC"))) {
            return false;
        }
        if (UEdGraphPin* IdxPin = GetPC->FindPin(TEXT("PlayerIndex"), EGPD_Input)) IdxPin->DefaultValue = TEXT("0");
        UEdGraphPin* PCPin = GetPC->GetReturnValuePin();
        UEdGraphPin* PcExec = SeqMain->GetThenPinGivenIndex(1);
        if (!GetPC->IsNodePure()) {
            if (!LinkPins(PcExec, ExecIn(GetPC), TEXT("Seq1->GetPC"))) return false;
            PcExec = ExecOut(GetPC);
        }
        if (!LinkPins(PCPin, ValidPC->FindPin(TEXT("Object"), EGPD_Input), TEXT("PC->IsValid"))) return false;
        if (!ValidPC->IsNodePure()) {
            if (!LinkPins(PcExec, ExecIn(ValidPC), TEXT("GetPC->IsValidPC"))) return false;
            PcExec = ExecOut(ValidPC);
        }
        if (!LinkPins(PcExec, ExecIn(BranchPC), TEXT("ValidPC->BranchPC")) ||
            !LinkPins(ValidPC->GetReturnValuePin(), BranchPC->GetConditionPin(), TEXT("IsValidPC->Cond"))) {
            return false;
        }

        UEdGraphPin* KeyRootExec = BranchPC->GetThenPin();
        UK2Node_ExecutionSequence* SeqKeys = nullptr;
        if (HotkeyGroupIndices.Num() > 1) {
            SeqKeys = Add<UK2Node_ExecutionSequence>(EvGraph, 1440, 100, [](auto*) {});
            for (int32 i = 2; i < HotkeyGroupIndices.Num(); ++i) {
                SeqKeys->AddInputPin();
            }
            if (!LinkPins(KeyRootExec, ExecIn(SeqKeys), TEXT("BranchPC->SeqKeys"))) return false;
        }

        auto EvalKeyPin = [&](UEdGraphPin*& CurExec, FName FnName, const FString& KeyName, int32 X, int32 Y) -> UEdGraphPin* {
            auto* Call = AddCall(APlayerController::StaticClass(), FnName, X, Y);
            if (!Call) return nullptr;
            if (!LinkPins(PCPin, Call->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input), TEXT("PC->KeyFn"))) return nullptr;
            if (UEdGraphPin* Kp = Call->FindPin(TEXT("Key"), EGPD_Input)) Kp->DefaultValue = KeyName;
            if (!Call->IsNodePure()) {
                if (!LinkPins(CurExec, ExecIn(Call), TEXT("Exec->KeyFn"))) return nullptr;
                CurExec = ExecOut(Call);
            }
            return Call->GetReturnValuePin();
        };

        auto EvalModDownPin = [&](UEdGraphPin*& CurExec, const FString& ModKind, int32 X, int32 Y) -> UEdGraphPin* {
            FString LeftKey, RightKey;
            if (ModKind == TEXT("alt")) { LeftKey = TEXT("LeftAlt"); RightKey = TEXT("RightAlt"); }
            else if (ModKind == TEXT("ctrl")) { LeftKey = TEXT("LeftControl"); RightKey = TEXT("RightControl"); }
            else if (ModKind == TEXT("shift")) { LeftKey = TEXT("LeftShift"); RightKey = TEXT("RightShift"); }
            else return nullptr;
            UEdGraphPin* LPin = EvalKeyPin(CurExec, TEXT("IsInputKeyDown"), LeftKey, X, Y);
            UEdGraphPin* RPin = EvalKeyPin(CurExec, TEXT("IsInputKeyDown"), RightKey, X, Y + 110);
            if (!LPin || !RPin) return nullptr;
            auto* OrNode = AddCall(UKismetMathLibrary::StaticClass(), TEXT("BooleanOR"), X + 260, Y + 40);
            if (!OrNode) return nullptr;
            if (!LinkPins(LPin, OrNode->FindPin(TEXT("A"), EGPD_Input), TEXT("ModL->OR")) ||
                !LinkPins(RPin, OrNode->FindPin(TEXT("B"), EGPD_Input), TEXT("ModR->OR"))) {
                return nullptr;
            }
            return OrNode->GetReturnValuePin();
        };

        for (int32 ki = 0; ki < HotkeyGroupIndices.Num(); ++ki) {
            const int32 gi = HotkeyGroupIndices[ki];
            const FSpfFallbackToggleGroupSpec& GSpec = Groups[gi];
            const int32 RowY = 100 + ki * 340;
            UEdGraphPin* CurExec = SeqKeys ? SeqKeys->GetThenPinGivenIndex(ki) : KeyRootExec;

            UEdGraphPin* CondPin = EvalKeyPin(CurExec, TEXT("WasInputKeyJustPressed"), GSpec.Key.TrimStartAndEnd(), 1740, RowY + 80);
            if (!CondPin) return false;

            const FString ModLow = GSpec.Modifier.TrimStartAndEnd().ToLower();
            int32 LogicX = 2040;
            if (ModLow == TEXT("alt") || ModLow == TEXT("ctrl") || ModLow == TEXT("shift")) {
                UEdGraphPin* ModPin = EvalModDownPin(CurExec, ModLow, LogicX, RowY + 120);
                if (!ModPin) return false;
                auto* AndNode = AddCall(UKismetMathLibrary::StaticClass(), TEXT("BooleanAND"), LogicX + 420, RowY + 80);
                if (!AndNode) return false;
                if (!LinkPins(CondPin, AndNode->FindPin(TEXT("A"), EGPD_Input), TEXT("Pressed->AND")) ||
                    !LinkPins(ModPin, AndNode->FindPin(TEXT("B"), EGPD_Input), TEXT("Mod->AND"))) {
                    return false;
                }
                CondPin = AndNode->GetReturnValuePin();
                LogicX += 600;
            } else {
                // Only reject modifiers that another group on the SAME base key actually uses (keeps Shift-sprint friendly!)
                TArray<FString> ConflictMods;
                for (int32 otherIdx : HotkeyGroupIndices) {
                    if (otherIdx == gi) continue;
                    if (!Groups[otherIdx].Key.TrimStartAndEnd().Equals(GSpec.Key.TrimStartAndEnd(), ESearchCase::IgnoreCase)) continue;
                    const FString OtherMod = Groups[otherIdx].Modifier.TrimStartAndEnd().ToLower();
                    if (OtherMod == TEXT("alt") || OtherMod == TEXT("ctrl") || OtherMod == TEXT("shift")) {
                        ConflictMods.AddUnique(OtherMod);
                    }
                }
                for (const FString& CMod : ConflictMods) {
                    UEdGraphPin* ModPin = EvalModDownPin(CurExec, CMod, LogicX, RowY + 120);
                    if (!ModPin) return false;
                    auto* NotNode = AddCall(UKismetMathLibrary::StaticClass(), TEXT("Not_PreBool"), LogicX + 420, RowY + 140);
                    auto* AndNode = AddCall(UKismetMathLibrary::StaticClass(), TEXT("BooleanAND"), LogicX + 580, RowY + 80);
                    if (!NotNode || !AndNode) return false;
                    if (!LinkPins(ModPin, NotNode->FindPin(TEXT("A"), EGPD_Input), TEXT("CMod->NOT")) ||
                        !LinkPins(CondPin, AndNode->FindPin(TEXT("A"), EGPD_Input), TEXT("Pressed->NotModAND")) ||
                        !LinkPins(NotNode->GetReturnValuePin(), AndNode->FindPin(TEXT("B"), EGPD_Input), TEXT("NotMod->AND"))) {
                        return false;
                    }
                    CondPin = AndNode->GetReturnValuePin();
                    LogicX += 740;
                }
            }

            auto* BranchKey = Add<UK2Node_IfThenElse>(EvGraph, LogicX, RowY, [](auto*) {});
            if (!LinkPins(CurExec, ExecIn(BranchKey), TEXT("Exec->BranchKey")) ||
                !LinkPins(CondPin, BranchKey->GetConditionPin(), TEXT("KeyCond->BranchKey"))) {
                return false;
            }

            // On key pressed: SpfFallbackState_g = (SpfFallbackState_g + 1) % StateCount; SpfApplyGroup_g()
            auto* CurStateGet = VarGet(StateVars[gi], LogicX + 200, RowY + 130);
            auto* AddOne = AddCall(UKismetMathLibrary::StaticClass(), TEXT("Add_IntInt"), LogicX + 380, RowY + 130);
            auto* ModStates = AddCall(UKismetMathLibrary::StaticClass(), TEXT("Percent_IntInt"), LogicX + 560, RowY + 130);
            auto* StateSet = VarSet(StateVars[gi], LogicX + 740, RowY);
            auto* CallApply = AddSelfCall(ApplyEvNames[gi], LogicX + 1000, RowY);
            if (!AddOne || !ModStates) return false;
            if (UEdGraphPin* BPin = AddOne->FindPin(TEXT("B"), EGPD_Input)) BPin->DefaultValue = TEXT("1");
            if (UEdGraphPin* MPin = ModStates->FindPin(TEXT("B"), EGPD_Input)) MPin->DefaultValue = FString::FromInt(GSpec.StateCount);

            if (!LinkPins(CurStateGet->GetValuePin(), AddOne->FindPin(TEXT("A"), EGPD_Input), TEXT("State->Add1")) ||
                !LinkPins(AddOne->GetReturnValuePin(), ModStates->FindPin(TEXT("A"), EGPD_Input), TEXT("Add1->Mod")) ||
                !LinkPins(ModStates->GetReturnValuePin(), StateSet->FindPin(StateVars[gi], EGPD_Input), TEXT("Mod->SetState")) ||
                !LinkPins(BranchKey->GetThenPin(), ExecIn(StateSet), TEXT("KeyTrue->SetState")) ||
                !LinkPins(ExecOut(StateSet), ExecIn(CallApply), TEXT("SetState->ApplyGroup"))) {
                return false;
            }
        }
    }

    UE_LOG(LogTemp, Display, TEXT("SpfFallbackToggles: built EventGraph with %d group(s) (%d hotkey-bound, gate=%s)"),
        Groups.Num(), HotkeyGroupIndices.Num(), *SpfManagedVar.ToString());
    return true;
}

bool GenerateInteractPPABP(
    USkeleton* Skeleton,
    const FString& Folder,
    const FString& AssetName,
    UClass* BasePPABPClass,
    const TArray<FSpfModifyBoneSpec>& AllSpecs,
    const TArray<FSpfSpringBoneSpec>& AllSprings,
    const TArray<FSpfKawaiiChainSpec>& AllKawaiiChains,
    const TArray<FSpfKawaiiColliderSpec>& AllKawaiiColliders,
    const TArray<FSpfKawaiiConstraintSpec>& AllKawaiiConstraints,
    const TArray<FSpfFallbackToggleGroupSpec>& FallbackToggles,
    const TArray<FSpfAnimLayerSpec>& AllAnimLayers,
    const TArray<FSpfTwoBoneIKSpec>& AllTwoBoneIKs,
    FName AlphaVar,
    FName SpringAlphaVar,
    FName SpfManagedVar,
    bool bOverwrite,
    bool bIncludeAddonSlots = true) {
    const FString Path = Folder / AssetName;
    if (!bOverwrite && FPackageName::DoesPackageExist(Path)) {
        UE_LOG(LogTemp, Error, TEXT("Refusing to overwrite %s (pass -Overwrite or choose another -Folder)."), *Path);
        return false;
    }
    UPackage* Package = PreparePackageForOverwrite(Path);
    UAnimBlueprintFactory* Factory = NewObject<UAnimBlueprintFactory>();
    Factory->ParentClass = UAnimInstance::StaticClass();
    Factory->TargetSkeleton = Skeleton;
    UAnimBlueprint* BP = Cast<UAnimBlueprint>(static_cast<UFactory*>(Factory)->FactoryCreateNew(
        UAnimBlueprint::StaticClass(), Package, *AssetName, RF_Public | RF_Standalone, nullptr, GWarn));
    if (!BP) return false;
    FAssetRegistryModule::AssetCreated(BP);

    UAnimGraphNode_Root* Root = nullptr;
    for (auto Graph : BP->FunctionGraphs) {
        for (auto N : Graph->Nodes) if (auto R = Cast<UAnimGraphNode_Root>(N)) Root = R;
    }
    if (!Root) return false;
    UEdGraph* G = Root->GetGraph();

    FEdGraphPinType FloatType;
    FloatType.PinCategory = UEdGraphSchema_K2::PC_Real;
    FloatType.PinSubCategory = UEdGraphSchema_K2::PC_Float;
    FEdGraphPinType VecType;
    VecType.PinCategory = UEdGraphSchema_K2::PC_Struct;
    VecType.PinSubCategoryObject = TBaseStructure<FVector>::Get();
    FEdGraphPinType RotType;
    RotType.PinCategory = UEdGraphSchema_K2::PC_Struct;
    RotType.PinSubCategoryObject = TBaseStructure<FRotator>::Get();

    const FReferenceSkeleton& Ref = Skeleton->GetReferenceSkeleton();
    TArray<FSpfModifyBoneSpec> PreSpecs, PostSpecs;
    for (const auto& S : AllSpecs) {
        if (Ref.FindBoneIndex(S.BoneName) == INDEX_NONE) {
            UE_LOG(LogTemp, Warning, TEXT("SpfUnifiedPPABP: skipping absent modify bone %s"), *S.BoneName.ToString());
            continue;
        }
        if (S.bPrePhysics) PreSpecs.Add(S);
        else PostSpecs.Add(S);
    }
    TArray<FSpfSpringBoneSpec> ValidSprings;
    for (const auto& SD : AllSprings) {
        if (Ref.FindBoneIndex(SD.BoneName) == INDEX_NONE) {
            UE_LOG(LogTemp, Warning, TEXT("SpfUnifiedPPABP: skipping absent spring bone %s"), *SD.BoneName.ToString());
            continue;
        }
        ValidSprings.Add(SD);
    }
    TArray<FSpfKawaiiChainSpec> PreKawaii, PostKawaii;
    for (const auto& KC : AllKawaiiChains) {
        if (Ref.FindBoneIndex(KC.RootBone) == INDEX_NONE) {
            UE_LOG(LogTemp, Warning, TEXT("SpfUnifiedPPABP: skipping KawaiiChain '%s' (absent root bone %s)"), *KC.Id, *KC.RootBone.ToString());
            continue;
        }
        if (KC.bPrePhysics) PreKawaii.Add(KC);
        else PostKawaii.Add(KC);
    }
    TArray<FSpfAnimLayerSpec> ValidAnimLayers;
    for (const auto& RawL : AllAnimLayers) {
        FSpfAnimLayerSpec L = RawL;
        if (L.Mode == TEXT("layered_bone")) {
            TArray<FName> GoodRoots;
            for (FName RB : L.RootBones) {
                if (Ref.FindBoneIndex(RB) != INDEX_NONE) GoodRoots.AddUnique(RB);
                else UE_LOG(LogTemp, Warning, TEXT("SpfUnifiedPPABP: skipping absent AnimLayer '%s' root bone %s"), *L.Id, *RB.ToString());
            }
            if (GoodRoots.Num() == 0) continue;
            L.RootBones = MoveTemp(GoodRoots);
        }
        ValidAnimLayers.Add(MoveTemp(L));
    }
    TArray<FSpfTwoBoneIKSpec> PreIKs, PostIKs;
    for (const auto& IK : AllTwoBoneIKs) {
        if (Ref.FindBoneIndex(IK.IKBone) == INDEX_NONE) {
            UE_LOG(LogTemp, Warning, TEXT("SpfUnifiedPPABP: skipping absent TwoBoneIK bone %s"), *IK.IKBone.ToString());
            continue;
        }
        if (IK.bPrePhysics) PreIKs.Add(IK);
        else PostIKs.Add(IK);
    }

    TSet<FName> AddedVars;
    auto AddUniqueVar = [&](FName VarName, const FEdGraphPinType& PinType, const FString& DefaultVal) -> bool {
        if (VarName.IsNone() || AddedVars.Contains(VarName)) return true;
        if (!FBlueprintEditorUtils::AddMemberVariable(BP, VarName, PinType, DefaultVal)) return false;
        AddedVars.Add(VarName);
        return true;
    };

    auto UsesGlobalAlpha = [](const FSpfModifyBoneSpec& S) {
        return !S.bUseConstAlpha && S.AlphaVar.IsNone();
    };
    auto IKUsesGlobalAlpha = [](const FSpfTwoBoneIKSpec& S) {
        return !S.bUseConstAlpha && S.AlphaVar.IsNone();
    };
    const bool bAnyGlobalAlpha = PreSpecs.ContainsByPredicate(UsesGlobalAlpha) || PostSpecs.ContainsByPredicate(UsesGlobalAlpha) ||
                                 PreIKs.ContainsByPredicate(IKUsesGlobalAlpha) || PostIKs.ContainsByPredicate(IKUsesGlobalAlpha);
    if (bAnyGlobalAlpha && !AddUniqueVar(AlphaVar, FloatType, TEXT("0.0"))) return false;
    if (ValidSprings.Num() > 0 && !AddUniqueVar(SpringAlphaVar, FloatType, TEXT("0.35"))) return false;
    for (const auto& L : ValidAnimLayers) {
        if (!L.AlphaVar.IsNone() && !AddUniqueVar(L.AlphaVar, FloatType, FString::SanitizeFloat(L.Alpha))) return false;
    }
    auto AddIKVars = [&](const TArray<FSpfTwoBoneIKSpec>& IKs) -> bool {
        for (const auto& IK : IKs) {
            if (!IK.bUseConstAlpha && !IK.AlphaVar.IsNone()) {
                if (!AddUniqueVar(IK.AlphaVar, FloatType, FString::SanitizeFloat(IK.Alpha))) return false;
            }
            const FString DefEff = FString::Printf(TEXT("(X=%f,Y=%f,Z=%f)"), IK.EffectorOffset.X, IK.EffectorOffset.Y, IK.EffectorOffset.Z);
            if (!AddUniqueVar(IK.EffectorVar, VecType, DefEff)) return false;
        }
        return true;
    };
    auto AddSpecVars = [&](const TArray<FSpfModifyBoneSpec>& Specs) -> bool {
        for (const auto& S : Specs) {
            if (!S.bUseConstAlpha && !S.AlphaVar.IsNone()) {
                if (!AddUniqueVar(S.AlphaVar, FloatType, FString::SanitizeFloat(S.Alpha))) return false;
            }
            const FString DefTrans = S.bHasConstTranslation
                ? FString::Printf(TEXT("(X=%f,Y=%f,Z=%f)"), S.ConstTranslation.X, S.ConstTranslation.Y, S.ConstTranslation.Z)
                : TEXT("(X=0.0,Y=0.0,Z=0.0)");
            const FString DefRot = S.bHasConstRotation
                ? FString::Printf(TEXT("(Pitch=%f,Yaw=%f,Roll=%f)"), S.ConstRotation.Pitch, S.ConstRotation.Yaw, S.ConstRotation.Roll)
                : TEXT("(Pitch=0.0,Yaw=0.0,Roll=0.0)");
            const FString DefScale = S.bHasConstScale
                ? FString::Printf(TEXT("(X=%f,Y=%f,Z=%f)"), S.ConstScale.X, S.ConstScale.Y, S.ConstScale.Z)
                : TEXT("(X=1.0,Y=1.0,Z=1.0)");
            if (!AddUniqueVar(S.TranslationVar, VecType, DefTrans)) return false;
            if (!AddUniqueVar(S.RotationVar, RotType, DefRot)) return false;
            if (!AddUniqueVar(S.ScaleVar, VecType, DefScale)) return false;
        }
        return true;
    };
    auto AddKawaiiVars = [&](const TArray<FSpfKawaiiChainSpec>& Chains) -> bool {
        for (const auto& KC : Chains) {
            if (!KC.AlphaVar.IsNone() && !AddUniqueVar(KC.AlphaVar, FloatType, FString::SanitizeFloat(KC.Alpha))) return false;
        }
        return true;
    };
    if (!AddSpecVars(PreSpecs) || !AddSpecVars(PostSpecs) || !AddIKVars(PreIKs) || !AddIKVars(PostIKs) || !AddKawaiiVars(PreKawaii) || !AddKawaiiVars(PostKawaii)) return false;
    if (FallbackToggles.Num() > 0) {
        FEdGraphPinType BoolType;
        BoolType.PinCategory = UEdGraphSchema_K2::PC_Boolean;
        FEdGraphPinType IntType;
        IntType.PinCategory = UEdGraphSchema_K2::PC_Int;
        if (!AddUniqueVar(SpfManagedVar, BoolType, TEXT("false")) ||
            !AddUniqueVar(TEXT("SpfFallbackInitDone"), BoolType, TEXT("false"))) {
            return false;
        }
        for (int32 gi = 0; gi < FallbackToggles.Num(); ++gi) {
            const FName StateVar(*FString::Printf(TEXT("SpfFallbackState_%d"), gi));
            if (!AddUniqueVar(StateVar, IntType, FString::FromInt(FallbackToggles[gi].DefaultState))) {
                return false;
            }
        }
    }
    FKismetEditorUtilities::CompileBlueprint(BP);

    auto Var = [&](FName V, int32 X, int32 Y) {
        return Add<UK2Node_VariableGet>(G, X, Y, [&](auto* N) { N->VariableReference.SetSelfMember(V); });
    };

    auto AppendModifyChain = [&](UEdGraphNode*& CurCS, const TArray<FSpfModifyBoneSpec>& Specs, int32& CurX) -> bool {
        for (const auto& S : Specs) {
            const bool bHasTrans = !S.TranslationVar.IsNone() || S.bHasConstTranslation;
            const bool bHasRot = !S.RotationVar.IsNone() || S.bHasConstRotation;
            const bool bHasScale = !S.ScaleVar.IsNone() || S.bHasConstScale;
            auto* Mod = Add<UAnimGraphNode_ModifyBone>(G, CurX, 0, [&](auto* N) {
                N->Node.BoneToModify.BoneName = S.BoneName;
                N->Node.TranslationMode = bHasTrans ? S.TransMode : BMM_Ignore;
                N->Node.RotationMode = bHasRot ? S.RotMode : BMM_Ignore;
                N->Node.ScaleMode = bHasScale ? S.ScaleMode : BMM_Ignore;
                N->Node.TranslationSpace = S.TransSpace;
                N->Node.RotationSpace = S.RotSpace;
                N->Node.ScaleSpace = S.ScaleSpace;
                N->Node.Alpha = S.Alpha;
                if (S.bHasConstTranslation) N->Node.Translation = S.ConstTranslation;
                if (S.bHasConstRotation) N->Node.Rotation = S.ConstRotation;
                if (S.bHasConstScale) N->Node.Scale = S.ConstScale;
                N->Node.LODThreshold = -1;
            });
            if (!Connect(CurCS, Mod)) return false;
            if (!S.bUseConstAlpha) {
                const FName EffectiveAlphaVar = S.AlphaVar.IsNone() ? AlphaVar : S.AlphaVar;
                if (!EffectiveAlphaVar.IsNone() && !Connect(Var(EffectiveAlphaVar, CurX - 180, 140), Mod, TEXT("Alpha"))) return false;
            }
            if (!S.TranslationVar.IsNone() && !Connect(Var(S.TranslationVar, CurX - 180, 220), Mod, TEXT("Translation"))) return false;
            if (!S.RotationVar.IsNone() && !Connect(Var(S.RotationVar, CurX - 180, 300), Mod, TEXT("Rotation"))) return false;
            if (!S.ScaleVar.IsNone() && !Connect(Var(S.ScaleVar, CurX - 180, 380), Mod, TEXT("Scale"))) return false;
            CurCS = Mod;
            CurX += 380;
        }
        return true;
    };

    auto AppendKawaiiChain = [&](UEdGraphNode*& CurCS, const TArray<FSpfKawaiiChainSpec>& Chains, int32& CurX) -> bool {
        for (const auto& KC : Chains) {
            auto* KP = Add<UAnimGraphNode_KawaiiPhysics>(G, CurX, 0, [&](UAnimGraphNode_KawaiiPhysics* N) {
                FAnimNode_KawaiiPhysics& Node = N->Node;
                Node.RootBone.BoneName = KC.RootBone;
                for (FName ExtraRoot : KC.AdditionalRoots) {
                    if (Ref.FindBoneIndex(ExtraRoot) != INDEX_NONE) {
                        FKawaiiPhysicsRootBoneSetting Setting;
                        Setting.RootBone.BoneName = ExtraRoot;
                        Node.AdditionalRootBones.Add(Setting);
                    }
                }
                for (FName ExBone : KC.ExcludeBones) {
                    if (Ref.FindBoneIndex(ExBone) != INDEX_NONE) {
                        FBoneReference RefB;
                        RefB.BoneName = ExBone;
                        Node.ExcludeBones.Add(RefB);
                    }
                }
                Node.DummyBoneLength = KC.DummyBoneLength;
                Node.BoneForwardAxis = KC.BoneForwardAxis;
                Node.SimulationSpace = KC.SimulationSpace;
                if (KC.SimulationSpace == EKawaiiPhysicsSimulationSpace::BaseBoneSpace &&
                    !KC.SimulationBaseBone.IsNone() && Ref.FindBoneIndex(KC.SimulationBaseBone) != INDEX_NONE) {
                    Node.SimulationBaseBone.BoneName = KC.SimulationBaseBone;
                }
                Node.PlanarConstraint = KC.PlanarConstraint;
                Node.PhysicsSettings.Damping = KC.Damping;
                Node.PhysicsSettings.Stiffness = KC.Stiffness;
                Node.PhysicsSettings.WorldDampingLocation = KC.WorldDampingLocation;
                Node.PhysicsSettings.WorldDampingRotation = KC.WorldDampingRotation;
                Node.PhysicsSettings.Radius = KC.Radius;
                Node.PhysicsSettings.LimitAngle = KC.LimitAngle;
                Node.bUpdatePhysicsSettingsInGame = true;
                Node.LODThreshold = KC.LodThreshold;
                Node.AlphaInputType = EAnimAlphaInputType::Float;
                Node.Alpha = KC.Alpha;
                Node.Gravity = KC.Gravity;
                Node.bUseWorldSpaceGravity = KC.bUseWorldSpaceGravity;
                Node.bEnableWind = KC.bEnableWind;
                Node.WindScale = KC.WindScale;
                Node.TeleportDistanceThreshold = KC.TeleportDistanceThreshold;
                Node.TeleportRotationThreshold = KC.TeleportRotationThreshold;
                Node.WarmUpFrames = KC.WarmUpFrames;
                Node.bNeedWarmUp = (KC.WarmUpFrames > 0);
                Node.bUseWarmUpWhenResetDynamics = true;
                Node.BoneConstraintGlobalComplianceType = KC.GlobalComplianceType;
                Node.BoneConstraintIterationCountBeforeCollision = KC.ConstraintIterBefore;
                Node.BoneConstraintIterationCountAfterCollision = KC.ConstraintIterAfter;
                Node.ExternalForces.Reset();
                if (!KC.Tag.IsEmpty()) {
                    SetGameplayTagRaw(Node.KawaiiPhysicsTag, KC.Tag);
                }
                ApplyCurvePairs(Node.DampingCurveData, KC.DampingCurve);
                ApplyCurvePairs(Node.StiffnessCurveData, KC.StiffnessCurve);
                ApplyCurvePairs(Node.WorldDampingLocationCurveData, KC.WorldDampingLocCurve);
                ApplyCurvePairs(Node.WorldDampingRotationCurveData, KC.WorldDampingRotCurve);
                ApplyCurvePairs(Node.RadiusCurveData, KC.RadiusCurve);
                ApplyCurvePairs(Node.LimitAngleCurveData, KC.LimitAngleCurve);

                // Attach matching colliders (validate driving bone exists on skeleton)
                for (const auto& Col : AllKawaiiColliders) {
                    if (!ColliderMatchesChain(Col.ChainId, KC.Id)) continue;
                    if (Ref.FindBoneIndex(Col.DrivingBone) == INDEX_NONE) {
                        UE_LOG(LogTemp, Warning, TEXT("SpfUnifiedPPABP: skipping collider on absent driving bone %s"), *Col.DrivingBone.ToString());
                        continue;
                    }
                    if (Col.Type == TEXT("capsule")) {
                        FCapsuleLimit Lim;
                        Lim.DrivingBone.BoneName = Col.DrivingBone;
                        Lim.OffsetLocation = Col.Offset;
                        Lim.OffsetRotation = Col.Rotation;
                        Lim.Radius = Col.Radius;
                        Lim.Length = Col.Length;
                        Lim.bEnable = true;
                        Node.CapsuleLimits.Add(Lim);
                    } else if (Col.Type == TEXT("box")) {
                        FBoxLimit Lim;
                        Lim.DrivingBone.BoneName = Col.DrivingBone;
                        Lim.OffsetLocation = Col.Offset;
                        Lim.OffsetRotation = Col.Rotation;
                        Lim.Extent = Col.Extent;
                        Lim.bEnable = true;
                        Node.BoxLimits.Add(Lim);
                    } else if (Col.Type == TEXT("planar") || Col.Type == TEXT("plane")) {
                        FPlanarLimit Lim;
                        Lim.DrivingBone.BoneName = Col.DrivingBone;
                        Lim.OffsetLocation = Col.Offset;
                        Lim.OffsetRotation = Col.Rotation;
                        Lim.bEnable = true;
                        Node.PlanarLimits.Add(Lim);
                    } else {
                        FSphericalLimit Lim;
                        Lim.DrivingBone.BoneName = Col.DrivingBone;
                        Lim.OffsetLocation = Col.Offset;
                        Lim.OffsetRotation = Col.Rotation;
                        Lim.Radius = Col.Radius;
                        Lim.LimitType = Col.LimitType;
                        Lim.bEnable = true;
                        Node.SphericalLimits.Add(Lim);
                    }
                }

                // Attach matching bone distance constraints
                for (const auto& Con : AllKawaiiConstraints) {
                    if (!ColliderMatchesChain(Con.ChainId, KC.Id)) continue;
                    if (Ref.FindBoneIndex(Con.Bone1) == INDEX_NONE || Ref.FindBoneIndex(Con.Bone2) == INDEX_NONE) continue;
                    FModifyBoneConstraint BC;
                    BC.Bone1.BoneName = Con.Bone1;
                    BC.Bone2.BoneName = Con.Bone2;
                    BC.bOverrideCompliance = Con.bOverrideCompliance;
                    BC.ComplianceType = Con.ComplianceType;
                    Node.BoneConstraints.Add(BC);
                }
            });
            if (!Connect(CurCS, KP)) return false;
            if (!KC.AlphaVar.IsNone() && !Connect(Var(KC.AlphaVar, CurX - 180, 180), KP, TEXT("Alpha"))) return false;
            CurCS = KP;
            CurX += 420;
        }
        return true;
    };

    auto AppendTwoBoneIKChain = [&](UEdGraphNode*& CurCS, const TArray<FSpfTwoBoneIKSpec>& IKs, int32& CurX) -> bool {
        for (const auto& S : IKs) {
            auto* IKNode = Add<UAnimGraphNode_TwoBoneIK>(G, CurX, 0, [&](auto* N) {
                N->Node.IKBone.BoneName = S.IKBone;
                N->Node.EffectorLocationSpace = S.EffectorSpace;
                N->Node.EffectorTarget = FBoneSocketTarget(S.EffectorBone);
                N->Node.EffectorLocation = S.EffectorOffset;
                N->Node.bAllowStretching = S.bAllowStretching;
                N->Node.Alpha = S.Alpha;
                if (!S.JointTargetBone.IsNone() && Ref.FindBoneIndex(S.JointTargetBone) != INDEX_NONE) {
                    N->Node.JointTargetLocationSpace = S.JointSpace;
                    N->Node.JointTarget = FBoneSocketTarget(S.JointTargetBone);
                    N->Node.JointTargetLocation = S.JointTargetOffset;
                }
                N->Node.LODThreshold = -1;
            });
            if (!Connect(CurCS, IKNode)) return false;
            if (!S.bUseConstAlpha) {
                const FName EffectiveAlphaVar = S.AlphaVar.IsNone() ? AlphaVar : S.AlphaVar;
                if (!EffectiveAlphaVar.IsNone() && !Connect(Var(EffectiveAlphaVar, CurX - 180, 140), IKNode, TEXT("Alpha"))) return false;
            }
            if (!S.EffectorVar.IsNone() && !Connect(Var(S.EffectorVar, CurX - 180, 220), IKNode, TEXT("EffectorLocation"))) return false;
            CurCS = IKNode;
            CurX += 380;
        }
        return true;
    };

    auto AppendSpringChain = [&](UEdGraphNode*& CurCS, int32& CurX) -> bool {
        for (const auto& SD : ValidSprings) {
            auto* Sp = Add<UAnimGraphNode_SpringBone>(G, CurX, 0, [&](auto* N) {
                N->Node.SpringBone.BoneName = SD.BoneName;
                N->Node.bLimitDisplacement = true;
                N->Node.MaxDisplacement = SD.MaxDisplacement;
                N->Node.SpringStiffness = SD.Stiffness;
                N->Node.SpringDamping = SD.Damping;
                N->Node.LODThreshold = -1;
            });
            if (!Connect(CurCS, Sp) || !Connect(Var(SpringAlphaVar, CurX - 180, 180), Sp, TEXT("Alpha"))) return false;
            CurCS = Sp;
            CurX += 360;
        }
        return true;
    };

    int32 CurX = -400;
    auto* Pose = Add<UAnimGraphNode_LinkedInputPose>(G, CurX, 0, [](auto*) {});
    CurX += 320;
    UEdGraphNode* CurLocal = Pose;

    // 0) Stage 1: Unified Custom Animation Layers (LayeredBoneBlend / ApplyAdditive / Post-Full Slot)
    //    Runs BEFORE ModifyBone, TwoBoneIK, BasePPABP, and KawaiiPhysics so:
    //      - Unmasked bones (left arm, legs, face) keep 100% of the game's live animation & facial curves;
    //      - Action motion excites both vanilla & custom KawaiiPhysics naturally;
    //      - Interactive ModifyBone / TwoBoneIK still work cleanly ON TOP of playing animations!
    for (int32 LayerIdx = 0; LayerIdx < ValidAnimLayers.Num(); ++LayerIdx) {
        const FSpfAnimLayerSpec& L = ValidAnimLayers[LayerIdx];
        if (L.Mode == TEXT("layered_bone")) {
            const FString CacheNm = FString::Printf(TEXT("SpfAnimLayerBase_%d"), LayerIdx);
            auto* SaveNode = Add<UAnimGraphNode_SaveCachedPose>(G, CurX, -220, [&](auto* N) {
                N->CacheName = CacheNm;
            });
            if (!Connect(CurLocal, SaveNode)) return false;
            auto* UseBase = Add<UAnimGraphNode_UseCachedPose>(G, CurX + 260, 0, [&](auto* N) {
                N->SaveCachedPoseNode = SaveNode;
                N->GetNodeTitle(ENodeTitleType::FullTitle);
            });
            auto* UseSlot = Add<UAnimGraphNode_UseCachedPose>(G, CurX + 260, 200, [&](auto* N) {
                N->SaveCachedPoseNode = SaveNode;
                N->GetNodeTitle(ENodeTitleType::FullTitle);
            });
            auto* SlotNode = Add<UAnimGraphNode_Slot>(G, CurX + 540, 200, [&](auto* N) {
                N->Node.SlotName = L.SlotName;
            });
            auto* LBB = Add<UAnimGraphNode_LayeredBoneBlend>(G, CurX + 820, 0, [&](auto* N) {
                N->Node.BlendMode = ELayeredBoneBlendMode::BranchFilter;
                N->Node.bMeshSpaceRotationBlend = L.bMeshSpaceRotation;
                N->Node.CurveBlendOption = ECurveBlendOption::Override;
                N->Node.LODThreshold = -1;
                if (N->Node.LayerSetup.Num() == 0) N->Node.AddPose();
                N->Node.BlendWeights[0] = L.Alpha;
                N->Node.LayerSetup[0].BranchFilters.Reset();
                for (FName RB : L.RootBones) {
                    FBranchFilter BF;
                    BF.BoneName = RB;
                    BF.BlendDepth = L.BlendDepth;
                    N->Node.LayerSetup[0].BranchFilters.Add(BF);
                }
            });
            if (!Connect(UseSlot, SlotNode, TEXT("Source")) ||
                !Connect(UseBase, LBB, TEXT("BasePose")) ||
                !Connect(SlotNode, LBB, TEXT("BlendPoses_0"))) {
                return false;
            }
            if (!L.AlphaVar.IsNone() && !Connect(Var(L.AlphaVar, CurX + 600, 340), LBB, TEXT("BlendWeights_0"))) {
                return false;
            }
            CurLocal = LBB;
            CurX += 1160;
        } else if (L.Mode == TEXT("additive")) {
            auto* IdNode = Add<UAnimGraphNode_IdentityPose>(G, CurX, 220, [](auto*) {});
            auto* SlotNode = Add<UAnimGraphNode_Slot>(G, CurX + 240, 220, [&](auto* N) {
                N->Node.SlotName = L.SlotName;
            });
            auto* AddNode = Add<UAnimGraphNode_ApplyAdditive>(G, CurX + 520, 0, [&](auto* N) {
                N->Node.Alpha = L.Alpha;
                N->Node.LODThreshold = -1;
            });
            if (!Connect(IdNode, SlotNode, TEXT("Source")) ||
                !Connect(CurLocal, AddNode, TEXT("Base")) ||
                !Connect(SlotNode, AddNode, TEXT("Additive"))) {
                return false;
            }
            if (!L.AlphaVar.IsNone() && !Connect(Var(L.AlphaVar, CurX + 320, 360), AddNode, TEXT("Alpha"))) {
                return false;
            }
            CurLocal = AddNode;
            CurX += 840;
        } else {
            auto* SlotNode = Add<UAnimGraphNode_Slot>(G, CurX, 0, [&](auto* N) {
                N->Node.SlotName = L.SlotName;
            });
            if (!Connect(CurLocal, SlotNode, TEXT("Source"))) return false;
            CurLocal = SlotNode;
            CurX += 340;
        }
    }

    // 0b) Standardized UE 5.4 Composable PPABP Extension Slots (UAnimInstance::LinkAnimGraphByTag):
    //     Allows independent Action Packs / PrePhysics / PostPhysics addon mods to link directly into
    //     a Body/Physics UnifiedPPABP at runtime with ZERO frame cost when unlinked (InstanceClass==nullptr)!
    auto AppendTaggedAddonSlot = [&](const TCHAR* TagName, UEdGraphNode*& LocalNode, int32& X) -> bool {
        if (!bIncludeAddonSlots || !LocalNode) return true;
        auto* AddonNode = Add<UAnimGraphNode_LinkedAnimGraph>(G, X, 0, [&](auto* N) {
            N->Node.InstanceClass = nullptr;
            N->SetTag(FName(TagName));
        });
        // UAnimGraphNode_LinkedAnimGraphBase::CreateOutputPins skips InPose when InstanceClass==nullptr,
        // while AllocatePoseLinks() + FAnimNode_LinkedAnimGraph::Evaluate_AnyThread natively wire and
        // pass-through any EGPD_Input local-space pose pin (zero cost when unlinked, dynamic InPose when linked)!
        if (!AddonNode->FindPin(TEXT("InPose"), EGPD_Input)) {
            if (UEdGraphPin* InPin = AddonNode->CreatePin(
                    EGPD_Input, UAnimationGraphSchema::MakeLocalSpacePosePin(), TEXT("InPose"))) {
                InPin->PinFriendlyName = FText::FromString(TEXT("InPose"));
            }
        }
        X += 320;
        if (!Connect(LocalNode, AddonNode, TEXT("InPose"))) return false;
        LocalNode = AddonNode;
        return true;
    };
    if (!AppendTaggedAddonSlot(TEXT("SpfActionLayer"), CurLocal, CurX)) return false;
    if (!AppendTaggedAddonSlot(TEXT("SpfPrePhysicsAddon"), CurLocal, CurX)) return false;

    // 1) Pre-physics ModifyBone / TwoBoneIK / KawaiiPhysics chain (BEFORE LinkedAnimGraph BasePPABP)
    if (PreSpecs.Num() > 0 || PreIKs.Num() > 0 || PreKawaii.Num() > 0) {
        auto* PreToCS = Add<UAnimGraphNode_LocalToComponentSpace>(G, CurX, 0, [](auto*) {});
        CurX += 260;
        if (!Connect(CurLocal, PreToCS)) return false;
        UEdGraphNode* CurCS = PreToCS;
        if (!AppendModifyChain(CurCS, PreSpecs, CurX)) return false;
        if (!AppendTwoBoneIKChain(CurCS, PreIKs, CurX)) return false;
        if (!AppendKawaiiChain(CurCS, PreKawaii, CurX)) return false;
        if (BasePPABPClass) {
            auto* PreToLocal = Add<UAnimGraphNode_ComponentToLocalSpace>(G, CurX, 0, [](auto*) {});
            CurX += 260;
            if (!Connect(CurCS, PreToLocal)) return false;
            CurLocal = PreToLocal;
        } else {
            // Stay in Component Space straight into PostKawaii -> PostSpecs -> PostIKs -> SpringBones!
            if (!AppendKawaiiChain(CurCS, PostKawaii, CurX)) return false;
            if (!AppendModifyChain(CurCS, PostSpecs, CurX)) return false;
            if (!AppendTwoBoneIKChain(CurCS, PostIKs, CurX)) return false;
            if (!AppendSpringChain(CurCS, CurX)) return false;
            auto* ToLocal = Add<UAnimGraphNode_ComponentToLocalSpace>(G, CurX, 0, [](auto*) {});
            CurX += 280;
            if (!Connect(CurCS, ToLocal)) return false;
            CurLocal = ToLocal;
            if (!AppendTaggedAddonSlot(TEXT("SpfPostPhysicsAddon"), CurLocal, CurX)) return false;
            Root->NodePosX = CurX;
            Root->NodePosY = 0;
            if (!Connect(CurLocal, Root)) return false;
            CurLocal = nullptr;
        }
    }

    // 2) Optional LinkedAnimGraph(BasePPABP) — preserves vanilla SP_PABP_* hair/accessory physics!
    if (CurLocal != nullptr && BasePPABPClass) {
        auto* Linked = Add<UAnimGraphNode_LinkedAnimGraph>(G, CurX, 0, [&](auto* N) {
            N->Node.InstanceClass = BasePPABPClass;
        });
        if (FProperty* InstProp = FAnimNode_LinkedAnimGraph::StaticStruct()->FindPropertyByName(
                GET_MEMBER_NAME_CHECKED(FAnimNode_LinkedAnimGraph, InstanceClass))) {
            FPropertyChangedEvent Ev(InstProp);
            Linked->PostEditChangeProperty(Ev);
        } else {
            Linked->ReconstructNode();
        }
        CurX += 360;
        if (!Connect(CurLocal, Linked)) return false;
        CurLocal = Linked;
    }

    // 3) Post-BasePPABP Unified KawaiiPhysics -> Interactive ModifyBone -> PostIK -> optional SpringBone -> SpfPostPhysicsAddon
    if (CurLocal != nullptr) {
        if (PostKawaii.Num() > 0 || PostSpecs.Num() > 0 || PostIKs.Num() > 0 || ValidSprings.Num() > 0) {
            auto* PostToCS = Add<UAnimGraphNode_LocalToComponentSpace>(G, CurX, 0, [](auto*) {});
            CurX += 260;
            if (!Connect(CurLocal, PostToCS)) return false;
            UEdGraphNode* CurCS = PostToCS;
            if (!AppendKawaiiChain(CurCS, PostKawaii, CurX)) return false;
            if (!AppendModifyChain(CurCS, PostSpecs, CurX)) return false;
            if (!AppendTwoBoneIKChain(CurCS, PostIKs, CurX)) return false;
            if (!AppendSpringChain(CurCS, CurX)) return false;
            auto* ToLocal = Add<UAnimGraphNode_ComponentToLocalSpace>(G, CurX, 0, [](auto*) {});
            CurX += 280;
            if (!Connect(CurCS, ToLocal)) return false;
            CurLocal = ToLocal;
        }
        if (!AppendTaggedAddonSlot(TEXT("SpfPostPhysicsAddon"), CurLocal, CurX)) return false;
        Root->NodePosX = CurX;
        Root->NodePosY = 0;
        if (!Connect(CurLocal, Root)) return false;
    }

    if (FallbackToggles.Num() > 0) {
        if (!BuildFallbackToggleEventGraph(BP, FallbackToggles, SpfManagedVar)) {
            UE_LOG(LogTemp, Error, TEXT("SpfUnifiedPPABP: failed to build FallbackToggle EventGraph for %s"), *Path);
            return false;
        }
    }

    FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
    FKismetEditorUtilities::CompileBlueprint(BP);
    if (BP->Status == BS_Error || !BP->GeneratedClass) {
        UE_LOG(LogTemp, Error, TEXT("SpfUnifiedPPABP compile failed for %s"), *Path);
        return false;
    }
    FSavePackageArgs Args;
    Args.TopLevelFlags = RF_Public | RF_Standalone;
    const FString Filename = FPackageName::LongPackageNameToFilename(Path, FPackageName::GetAssetPackageExtension());
    const bool Ok = UPackage::SavePackage(Package, BP, *Filename, Args);
    if (Ok) UE_LOG(LogTemp, Display, TEXT("SpfCreated Unified PPABP: %s (layers=%d preMod=%d postMod=%d ik=%d kawaii=%d springs=%d fallbackToggles=%d base=%s)"),
        *Path, ValidAnimLayers.Num(), PreSpecs.Num(), PostSpecs.Num(), PreIKs.Num() + PostIKs.Num(), PreKawaii.Num() + PostKawaii.Num(), ValidSprings.Num(), FallbackToggles.Num(),
        BasePPABPClass ? *BasePPABPClass->GetPathName() : TEXT("none"));
    return Ok;
}

bool VerifyInteractPPABP(
    const FString& Folder,
    const FString& AssetName,
    USkeleton* Skeleton,
    FName AlphaVar,
    int32 MinModifyCount,
    int32 MinSpringCount,
    int32 MinKawaiiCount,
    const TArray<FName>& RequiredStructVars,
    FName RequiredBoolVar = NAME_None,
    int32 MinSlotCount = 0,
    int32 MinIKCount = 0) {
    const FString Path = Folder / AssetName + TEXT(".") + AssetName;
    UAnimBlueprint* BP = LoadObject<UAnimBlueprint>(nullptr, *Path);
    if (!BP || BP->TargetSkeleton != Skeleton) return false;
    FKismetEditorUtilities::CompileBlueprint(BP);
    if (BP->Status == BS_Error || !BP->GeneratedClass) return false;
    int32 ModifyCount = 0, SpringCount = 0, KawaiiCount = 0, SlotCount = 0, IKCount = 0;
    bool FoundRoot = false, FoundInput = false;
    for (auto Graph : BP->FunctionGraphs) {
        for (auto N : Graph->Nodes) {
            if (N->IsA<UAnimGraphNode_Root>()) FoundRoot = true;
            if (N->IsA<UAnimGraphNode_LinkedInputPose>()) FoundInput = true;
            if (N->IsA<UAnimGraphNode_ModifyBone>()) ++ModifyCount;
            if (N->IsA<UAnimGraphNode_SpringBone>()) ++SpringCount;
            if (N->IsA<UAnimGraphNode_KawaiiPhysics>()) ++KawaiiCount;
            if (N->IsA<UAnimGraphNode_Slot>()) ++SlotCount;
            if (N->IsA<UAnimGraphNode_TwoBoneIK>()) ++IKCount;
            for (auto* Pin : N->Pins) {
                const auto* Type = Pin->PinType.PinSubCategoryObject.Get();
                if (Type && Type->GetName().Contains(TEXT("PoseLink")) && Pin->LinkedTo.IsEmpty()) {
                    UE_LOG(LogTemp, Error, TEXT("Unconnected PoseLink on %s.%s"), *N->GetName(), *Pin->PinName.ToString());
                    return false;
                }
            }
        }
    }
    const bool HasAlpha = AlphaVar.IsNone() || (MinModifyCount == 0 && MinIKCount == 0) || (FindFProperty<FFloatProperty>(BP->GeneratedClass, AlphaVar) != nullptr);
    const bool HasBoolVar = RequiredBoolVar.IsNone() || (FindFProperty<FBoolProperty>(BP->GeneratedClass, RequiredBoolVar) != nullptr);
    if (!HasBoolVar) {
        UE_LOG(LogTemp, Error, TEXT("Missing expected AnimBP bool variable: %s"), *RequiredBoolVar.ToString());
    }
    bool AllVarsOk = true;
    for (FName VN : RequiredStructVars) {
        if (!FindFProperty<FStructProperty>(BP->GeneratedClass, VN)) {
            UE_LOG(LogTemp, Error, TEXT("Missing expected AnimBP variable: %s"), *VN.ToString());
            AllVarsOk = false;
        }
    }
    const bool Ok = FoundRoot && FoundInput && ModifyCount >= MinModifyCount && SpringCount >= MinSpringCount &&
                    KawaiiCount >= MinKawaiiCount && SlotCount >= MinSlotCount && IKCount >= MinIKCount &&
                    HasAlpha && HasBoolVar && AllVarsOk;
    UE_LOG(LogTemp, Display, TEXT("SpfAuthor verified UnifiedPPABP %s = %d (slots=%d ik=%d modify=%d kawaii=%d spring=%d boolVar=%d)"),
        *Path, Ok, SlotCount, IKCount, ModifyCount, KawaiiCount, SpringCount, HasBoolVar ? 1 : 0);
    return Ok;
}
}

int32 USpfCreateCommandlet::Main(const FString& Params) {
    FString Preset;
    FParse::Value(*Params, TEXT("Preset="), Preset);
    if (Preset.Equals(TEXT("CustomInteract"), ESearchCase::IgnoreCase) ||
        Preset.Equals(TEXT("UnifiedPPABP"), ESearchCase::IgnoreCase)) {
        FString SpecFile, SkelPath, ImportFbx, ImportName = TEXT("SK_Custom_Interact_Body");
        FString Folder = TEXT("/Game/ModContent/Custom/Anim");
        FString AssetName = TEXT("ABP_Custom_PP");
        FString BasePPABP;
        FParse::Value(*Params, TEXT("SpecFile="), SpecFile);
        FParse::Value(*Params, TEXT("Skeleton="), SkelPath);
        FParse::Value(*Params, TEXT("ImportFbx="), ImportFbx);
        FParse::Value(*Params, TEXT("ImportName="), ImportName);
        FParse::Value(*Params, TEXT("Folder="), Folder);
        FParse::Value(*Params, TEXT("AssetName="), AssetName);
        FParse::Value(*Params, TEXT("BasePPABP="), BasePPABP);
        const bool bOverwrite = FParse::Param(*Params, TEXT("Overwrite"));
        const bool bCreateStub = FParse::Param(*Params, TEXT("CreateStubBasePPABP"));
        const bool bVerifyOnly = FParse::Param(*Params, TEXT("Verify"));
        const bool bIncludeAddonSlots = !FParse::Param(*Params, TEXT("NoAddonSlots"));

        TArray<FSpfModifyBoneSpec> ModSpecs;
        TArray<FSpfSpringBoneSpec> SprSpecs;
        TArray<FSpfKawaiiChainSpec> KawaiiChains;
        TArray<FSpfKawaiiColliderSpec> KawaiiColliders;
        TArray<FSpfKawaiiConstraintSpec> KawaiiConstraints;
        TArray<FSpfFallbackToggleGroupSpec> FallbackToggles;
        TArray<FSpfAnimLayerSpec> AnimLayers;
        TArray<FSpfTwoBoneIKSpec> TwoBoneIKs;
        FName AlphaVar = TEXT("SpfInteractAlpha");
        FName SpringAlphaVar = TEXT("SpfSpringAlpha");
        FName SpfManagedVar = TEXT("SpfManaged");
        if (SpecFile.IsEmpty() || !ParseCustomInteractSpecIni(
                SpecFile, ModSpecs, SprSpecs, KawaiiChains, KawaiiColliders, KawaiiConstraints, FallbackToggles,
                AnimLayers, TwoBoneIKs, AlphaVar, SpringAlphaVar, SpfManagedVar)) {
            UE_LOG(LogTemp, Error, TEXT("SpfUnifiedPPABP: valid -SpecFile=<path.ini> with >=1 AnimLayer/TwoBoneIK/ModifyBone/KawaiiChain/SpringBone/FallbackToggleGroup required."));
            return 1;
        }

        USkeleton* Skel = nullptr;
        if (!ImportFbx.IsEmpty()) {
            // Always prefer -ImportFbx over any cached USkeleton so newly added custom physics bones
            // in the author's latest Blender FBX are never silently skipped!
            Skel = ImportFbxSkeletalMesh(ImportFbx, Folder, ImportName, SkelPath);
        }
        if (!Skel && !SkelPath.IsEmpty()) {
            FString ObjPath = SkelPath;
            if (!ObjPath.Contains(TEXT("."))) {
                ObjPath = SkelPath + TEXT(".") + FPackageName::GetShortName(SkelPath);
            }
            Skel = LoadObject<USkeleton>(nullptr, *ObjPath);
        }
        if (!Skel || !Folder.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(Folder)) {
            UE_LOG(LogTemp, Error, TEXT("SpfUnifiedPPABP: valid -Skeleton= or -ImportFbx= and /Game/ -Folder= required."));
            return 1;
        }
        const int32 MinMod = ModSpecs.Num() > 0 ? 1 : 0;
        const int32 MinSpr = SprSpecs.Num() > 0 ? 1 : 0;
        const int32 MinKaw = KawaiiChains.Num() > 0 ? 1 : 0;
        const int32 MinSlot = AnimLayers.Num() > 0 ? 1 : 0;
        const int32 MinIK = TwoBoneIKs.Num() > 0 ? 1 : 0;
        const bool bAnyGlobalAlpha = ModSpecs.ContainsByPredicate([](const FSpfModifyBoneSpec& S) {
            return !S.bUseConstAlpha && S.AlphaVar.IsNone();
        }) || TwoBoneIKs.ContainsByPredicate([](const FSpfTwoBoneIKSpec& S) {
            return !S.bUseConstAlpha && S.AlphaVar.IsNone();
        });
        const FName ReqAlphaVar = bAnyGlobalAlpha ? AlphaVar : NAME_None;
        const FName ReqBoolVar = FallbackToggles.Num() > 0 ? SpfManagedVar : NAME_None;
        if (bVerifyOnly) {
            return VerifyInteractPPABP(Folder, AssetName, Skel, ReqAlphaVar, MinMod, MinSpr, MinKaw, {}, ReqBoolVar, MinSlot, MinIK) ? 0 : 3;
        }
        UClass* BaseClass = nullptr;
        if (!BasePPABP.IsEmpty()) {
            BaseClass = bCreateStub ? EnsureStubBasePPABP(Skel, BasePPABP, bOverwrite) : LoadObject<UClass>(nullptr, *BasePPABP);
            if (!BaseClass) {
                UE_LOG(LogTemp, Error, TEXT("SpfUnifiedPPABP: failed to resolve -BasePPABP=%s"), *BasePPABP);
                return 2;
            }
        }
        if (!GenerateInteractPPABP(Skel, Folder, AssetName, BaseClass, ModSpecs, SprSpecs,
                KawaiiChains, KawaiiColliders, KawaiiConstraints, FallbackToggles, AnimLayers, TwoBoneIKs,
                AlphaVar, SpringAlphaVar, SpfManagedVar, bOverwrite, bIncludeAddonSlots)) {
            return 2;
        }
        return VerifyInteractPPABP(Folder, AssetName, Skel, ReqAlphaVar, MinMod, MinSpr, MinKaw, {}, ReqBoolVar, MinSlot, MinIK) ? 0 : 3;
    }

    if (Preset.Equals(TEXT("BodyInteract"), ESearchCase::IgnoreCase)) {
        FString SkelPath, ImportFbx, ImportName = TEXT("SK_Rosy_Interact_Body");
        FString Folder = TEXT("/Game/SPF/Rosy");
        FString AssetName = TEXT("ABP_Rosy_Interact_PP");
        FString BasePPABP;
        FParse::Value(*Params, TEXT("Skeleton="), SkelPath);
        FParse::Value(*Params, TEXT("ImportFbx="), ImportFbx);
        FParse::Value(*Params, TEXT("ImportName="), ImportName);
        FParse::Value(*Params, TEXT("Folder="), Folder);
        FParse::Value(*Params, TEXT("AssetName="), AssetName);
        FParse::Value(*Params, TEXT("BasePPABP="), BasePPABP);
        const bool bOverwrite = FParse::Param(*Params, TEXT("Overwrite"));
        const bool bCreateStub = FParse::Param(*Params, TEXT("CreateStubBasePPABP"));
        const bool bVerifyOnly = FParse::Param(*Params, TEXT("Verify"));
        const bool bIncludeAddonSlots = !FParse::Param(*Params, TEXT("NoAddonSlots"));

        USkeleton* Skel = nullptr;
        if (!ImportFbx.IsEmpty()) {
            Skel = ImportFbxSkeletalMesh(ImportFbx, Folder, ImportName, SkelPath);
        } else if (!SkelPath.IsEmpty()) {
            Skel = LoadObject<USkeleton>(nullptr, *SkelPath);
        }
        if (!Skel || !Folder.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(Folder)) {
            UE_LOG(LogTemp, Error, TEXT("SpfBodyInteract: valid -Skeleton= or -ImportFbx= and /Game/ -Folder= required."));
            return 1;
        }
        DumpInteractiveBoneAxes(Skel);
        const TArray<FName> ReqVars = {TEXT("SpfBreastLPos"), TEXT("SpfDildoPos")};
        if (bVerifyOnly) {
            return VerifyInteractPPABP(Folder, AssetName, Skel, TEXT("SpfInteractAlpha"), 10, 2, 0, ReqVars) ? 0 : 3;
        }
        UClass* BaseClass = nullptr;
        if (!BasePPABP.IsEmpty()) {
            BaseClass = bCreateStub ? EnsureStubBasePPABP(Skel, BasePPABP, bOverwrite) : LoadObject<UClass>(nullptr, *BasePPABP);
            if (!BaseClass) {
                UE_LOG(LogTemp, Error, TEXT("SpfBodyInteract: failed to resolve -BasePPABP=%s"), *BasePPABP);
                return 2;
            }
        }
        if (!GenerateInteractPPABP(Skel, Folder, AssetName, BaseClass, GetBodyInteractSpecs(), GetBodyInteractSprings(),
                {}, {}, {}, {}, {}, {}, TEXT("SpfInteractAlpha"), TEXT("SpfSpringAlpha"), TEXT("SpfManaged"), bOverwrite)) return 2;
        return VerifyInteractPPABP(Folder, AssetName, Skel, TEXT("SpfInteractAlpha"), 10, 2, 0, ReqVars) ? 0 : 3;
    }

    FString Path = TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP_Skeleton.TutorialTPP_Skeleton");
    FString Folder = TEXT("/Game/SPF/Examples"), Hand = TEXT("hand_r"), Elbow = TEXT("lowerarm_r"), Spring = TEXT("hand_r");
    FParse::Value(*Params, TEXT("Skeleton="), Path);
    FParse::Value(*Params, TEXT("Folder="), Folder);
    FParse::Value(*Params, TEXT("Hand="), Hand);
    FParse::Value(*Params, TEXT("Elbow="), Elbow);
    if (!FParse::Value(*Params, TEXT("SpringBone="), Spring)) Spring = Hand;
    USkeleton* S = LoadObject<USkeleton>(nullptr, *Path);
    if (!S || !Folder.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(Folder)) return 1;
    for (const auto& Bone : {Hand, Elbow, Spring}) {
        if (S->GetReferenceSkeleton().FindBoneIndex(*Bone) == INDEX_NONE) {
            UE_LOG(LogTemp, Error, TEXT("Unknown bone %s"), *Bone);
            return 1;
        }
    }
    if (FParse::Param(*Params, TEXT("Verify"))) {
        if (Verify(Folder, true, S, *Hand, *Spring) && Verify(Folder, false, S, *Hand, *Spring)) return 0;
        UE_LOG(LogTemp, Error, TEXT("SpfAuthor verification failed. Check skeleton, variables, pins and slot."));
        return 3;
    }
    return Generate(S, *Hand, *Elbow, *Spring, true, Folder) &&
           Generate(S, *Hand, *Elbow, *Spring, false, Folder) ? 0 : 2;
}
