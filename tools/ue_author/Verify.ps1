param(
    [string]$Engine = $(if ($env:UE54_ENGINE_DIR) { $env:UE54_ENGINE_DIR } else { "C:\Program Files\Epic Games\UE_5.4" }),
    [string]$Skeleton = "",
    [string]$Folder = "/Game/SPF/Examples",
    [string]$Hand = "hand_r",
    [string]$Elbow = "lowerarm_r",
    [string]$SpringBone = "",
    [switch]$Create
)
$ErrorActionPreference = "Stop"
$project = Join-Path $PSScriptRoot "SpfAuthor.uproject"
$build = Join-Path $Engine "Engine\Build\BatchFiles\Build.bat"
$editor = Join-Path $Engine "Engine\Binaries\Win64\UnrealEditor-Cmd.exe"
& $build SpfAuthorEditor Win64 Development "-Project=$project" -NoHotReload -NoEngineChanges -MaxParallelActions=3
if ($LASTEXITCODE -ne 0) { throw "SpfAuthor build failed" }
$options = @($project, "-NullRHI", "-NoSound", "-unattended", "-nop4", "-nosplash", "-stdout",
             "-NoShaderCompile", "-run=SpfCreate", "-Folder=$Folder", "-Hand=$Hand", "-Elbow=$Elbow")
if ($Skeleton) { $options += "-Skeleton=$Skeleton" }
if ($SpringBone) { $options += "-SpringBone=$SpringBone" }
if ($Create) {
    & $editor @options
    if ($LASTEXITCODE -ne 0) { throw "Creation failed. Check the selected skeleton, bone names and destination." }
}
& $editor @options -Verify
if ($LASTEXITCODE -ne 0) { throw "Could not verify both Animation Blueprints" }
