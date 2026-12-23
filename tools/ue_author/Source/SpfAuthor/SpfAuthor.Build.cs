using UnrealBuildTool;
public class SpfAuthor : ModuleRules {
    public SpfAuthor(ReadOnlyTargetRules Target) : base(Target) {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PrivateDependencyModuleNames.AddRange(new[] {
            "Core", "CoreUObject", "Engine", "InputCore", "UnrealEd", "AssetTools", "BlueprintGraph", "Kismet",
            "AnimGraph", "AnimGraphRuntime", "AssetRegistry", "KismetCompiler",
            "GameplayTags", "StructUtils", "KawaiiPhysics", "KawaiiPhysicsEd"
        });
    }
}
