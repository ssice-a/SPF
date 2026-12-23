using UnrealBuildTool;
public class SpfAuthorEditorTarget : TargetRules {
    public SpfAuthorEditorTarget(TargetInfo Target) : base(Target) {
        Type = TargetType.Editor;
        DefaultBuildSettings = BuildSettingsVersion.V5;
        ExtraModuleNames.Add("SpfAuthor");
    }
}
