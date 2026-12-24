param(
    [string]$AuroraModsDir = "",
    [switch]$ForceConfig
)

$ErrorActionPreference = "Stop"
$SpfRoot = Split-Path -Parent $PSScriptRoot
$AsiSrc = Join-Path $SpfRoot "bin\SPF.asi"
$ConfigSrc = Join-Path $SpfRoot "config\spf.ini"
$OffsetsSrc = Join-Path $SpfRoot "config\ue54_offsets.ini"
$ProfileSrc = Join-Path $SpfRoot "config\game_profile.ini"
$IconsSrc = Join-Path $SpfRoot "assets\icons\builtin"

if (-not (Test-Path $AsiSrc)) {
    throw "Missing $AsiSrc - run build.bat first."
}

function Resolve-AuroraModsDir {
    param([string]$ExplicitDir)
    if ($ExplicitDir) { return $ExplicitDir }
    if ($env:SPF_AURORA_MODS_DIR) { return $env:SPF_AURORA_MODS_DIR }

    $relCandidates = @(
        "SilverPalaceLauncherCN\Silver Palace\SilverPalace\Content\Paks\AuroraMods",
        "SilverPalaceLauncher\Silver Palace\SilverPalace\Content\Paks\AuroraMods",
        "Silver Palace\SilverPalace\Content\Paks\AuroraMods",
        "SilverPalace\SilverPalace\Content\Paks\AuroraMods",
        "Games\SilverPalaceLauncherCN\Silver Palace\SilverPalace\Content\Paks\AuroraMods",
        "Program Files\SilverPalaceLauncherCN\Silver Palace\SilverPalace\Content\Paks\AuroraMods"
    )
    foreach ($drive in @("C", "D", "E", "F", "G")) {
        foreach ($rel in $relCandidates) {
            $cand = "${drive}:\$rel"
            if (Test-Path $cand) { return $cand }
        }
    }
    return ""
}

function Get-ProfileVersion {
    param([string]$IniPath)
    if (-not (Test-Path $IniPath)) { return 0 }
    foreach ($line in (Get-Content -Path $IniPath -Encoding UTF8 -ErrorAction SilentlyContinue)) {
        if ($line -match '^\s*profile_version\s*=\s*(\d+)') {
            return [int]$Matches[1]
        }
    }
    return 1
}

$AuroraModsDir = Resolve-AuroraModsDir -ExplicitDir $AuroraModsDir

# 1) Stage standalone SPF.asi & release ZIPs from canonical production binary (bin\SPF.asi)
$DistDir = Join-Path $SpfRoot "dist"
New-Item -ItemType Directory -Force -Path $DistDir | Out-Null
# Keep dist\ strictly limited to current release deliverables (no stray .pdb or stale zips)
Get-ChildItem $DistDir -File -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
$DistAsi = Join-Path $DistDir "SPF.asi"
Copy-Item $AsiSrc $DistAsi -Force

$DistZip = Join-Path $DistDir "SPF_Aurora_Plugin.zip"
if (Test-Path $DistZip) { Remove-Item $DistZip -Force }
Compress-Archive -Path $DistAsi -DestinationPath $DistZip -Force

# Stage optional full _SPF data pack ZIP for public releases (configs + 29 builtin DDS icons + default logic INI)
$DataStageRoot = Join-Path $DistDir "_stage_data_pack"
if (Test-Path $DataStageRoot) { Remove-Item $DataStageRoot -Recurse -Force }
$StageSpf = Join-Path $DataStageRoot "_SPF"
$StageIcons = Join-Path $StageSpf "assets\icons\builtin"
$StageLogic = Join-Path $StageSpf "logic\SPF_Global_MaterialOverride"
New-Item -ItemType Directory -Force -Path $StageIcons, $StageLogic | Out-Null
Copy-Item $ConfigSrc (Join-Path $StageSpf "spf.ini") -Force
Copy-Item $OffsetsSrc (Join-Path $StageSpf "ue54_offsets.ini") -Force
if (Test-Path $ProfileSrc) { Copy-Item $ProfileSrc (Join-Path $StageSpf "game_profile.ini") -Force }
foreach ($ic in (Get-ChildItem $IconsSrc -Filter "*.dds")) {
    Copy-Item $ic.FullName (Join-Path $StageIcons $ic.Name) -Force
}
$DefaultLogicSrc = Join-Path $SpfRoot "examples\SPF_Global_MaterialOverride\mod.ini"
if (Test-Path $DefaultLogicSrc) { Copy-Item $DefaultLogicSrc (Join-Path $StageLogic "mod.ini") -Force }
$DataPackZip = Join-Path $DistDir "SPF_Data_Pack.zip"
if (Test-Path $DataPackZip) { Remove-Item $DataPackZip -Force }
Compress-Archive -Path $StageSpf -DestinationPath $DataPackZip -Force
Remove-Item $DataStageRoot -Recurse -Force

Write-Host "[1/3] Staged Aurora GUI plugin & optional data pack:"
Write-Host "      File: $DistAsi"
Write-Host "      ZIP : $DistZip"
Write-Host "      Data: $DataPackZip"

# 2) Deploy Aurora-safe persistent data root: <AuroraMods>\_SPF\
#    Aurora's exit sanitizer wipes Binaries\Win64\Everlight & Plugins,
#    so keeping config/offsets/icons/state/logs in AuroraMods\_SPF guarantees 100% persistence!
$hasAuroraMods = ($AuroraModsDir -and (Test-Path $AuroraModsDir))
if (-not $hasAuroraMods) {
    Write-Warning "AuroraMods directory not found (pass -AuroraModsDir '<GameRoot>\SilverPalace\Content\Paks\AuroraMods' or set SPF_AURORA_MODS_DIR); skipping _SPF sync."
} else {
    Write-Host "[2/3] Syncing persistent data root: $AuroraModsDir\_SPF"
    $SpfDataDir = Join-Path $AuroraModsDir "_SPF"
    $IconsDst = Join-Path $SpfDataDir "assets\icons\builtin"
    $LogicDst = Join-Path $SpfDataDir "logic"
    $CustomDst = Join-Path $SpfDataDir "custom"
    New-Item -ItemType Directory -Force -Path $IconsDst | Out-Null
    New-Item -ItemType Directory -Force -Path $LogicDst | Out-Null
    New-Item -ItemType Directory -Force -Path $CustomDst | Out-Null

    $CfgDst = Join-Path $SpfDataDir "spf.ini"
    if ($ForceConfig -or -not (Test-Path $CfgDst)) {
        Copy-Item $ConfigSrc $CfgDst -Force
        Write-Host "      Installed spf.ini -> $CfgDst"
    } else {
        Write-Host "      Preserved existing $CfgDst (pass -ForceConfig to overwrite)"
    }

    $OffDst = Join-Path $SpfDataDir "ue54_offsets.ini"
    if ($ForceConfig -or -not (Test-Path $OffDst)) {
        Copy-Item $OffsetsSrc $OffDst -Force
        Write-Host "      Installed ue54_offsets.ini -> $OffDst"
    } else {
        Write-Host "      Preserved existing $OffDst (pass -ForceConfig to overwrite)"
    }

    # Versioned game_profile.ini auto-upgrades when profile_version increments;
    # personal customizations belong in game_profile.user.ini and are NEVER overwritten.
    $ProfDst = Join-Path $SpfDataDir "game_profile.ini"
    if (Test-Path $ProfileSrc) {
        $srcVer = Get-ProfileVersion -IniPath $ProfileSrc
        $dstVer = Get-ProfileVersion -IniPath $ProfDst
        if ($ForceConfig -or -not (Test-Path $ProfDst)) {
            Copy-Item $ProfileSrc $ProfDst -Force
            Write-Host "      Installed game_profile.ini (v$srcVer) -> $ProfDst"
        } elseif ($srcVer -gt $dstVer) {
            Copy-Item $ProfileSrc $ProfDst -Force
            Write-Host "      Auto-upgraded game_profile.ini (v$dstVer -> v$srcVer) -> $ProfDst (game_profile.user.ini untouched)"
        } else {
            Write-Host "      Preserved game_profile.ini (v$dstVer >= v$srcVer; pass -ForceConfig to overwrite)"
        }
    }

    $iconFiles = Get-ChildItem $IconsSrc -Filter "*.dds"
    foreach ($ic in $iconFiles) {
        Copy-Item $ic.FullName (Join-Path $IconsDst $ic.Name) -Force
    }
    # Remove stale loose PNGs if present from older installs
    Get-ChildItem $IconsDst -Filter "*.png" -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
    Write-Host "      Synced $($iconFiles.Count) pre-baked builtin DDS icons -> $IconsDst"

    # Sync the default material rules into _SPF\logic\
    $LogicPacks = @("SPF_Global_MaterialOverride")
    foreach ($lp in $LogicPacks) {
        $srcIni = Join-Path (Join-Path (Join-Path $SpfRoot "examples") $lp) "mod.ini"
        if (Test-Path $srcIni) {
            $dstPackDir = Join-Path $LogicDst $lp
            New-Item -ItemType Directory -Force -Path $dstPackDir | Out-Null
            $dstIni = Join-Path $dstPackDir "mod.ini"
            if ($ForceConfig -or -not (Test-Path $dstIni)) {
                Copy-Item $srcIni $dstIni -Force
                Write-Host "      Installed logic INI -> $dstIni"
            } else {
                Write-Host "      Preserved existing logic INI -> $dstIni (pass -ForceConfig to overwrite)"
            }
        }
    }
}

# 3) Direct live deployment into Aurora's managed custom_addons cache + game Everlight\Modules (when game is closed)
$gameProc = Get-Process -Name "SilverPalaceClient-Win64-Shipping" -ErrorAction SilentlyContinue
$srcHash = (Get-FileHash $DistAsi -Algorithm SHA256).Hash

$AuroraAddonAsi = Join-Path $env:APPDATA "Aurora\UserData\ThirdParty\sp\Modules\SPF.asi"
$AuroraAddonDir = Split-Path -Parent $AuroraAddonAsi
if (Test-Path $AuroraAddonDir) {
    Copy-Item $DistAsi $AuroraAddonAsi -Force
    $h1 = (Get-FileHash $AuroraAddonAsi -Algorithm SHA256).Hash
    Write-Host "[3/3] Deployed to Aurora cache : $AuroraAddonAsi (SHA256=$($h1.Substring(0,16)))"
} else {
    Write-Host "[3/3] Aurora cache dir not found ($AuroraAddonDir); import ZIP manually in Aurora GUI."
}

if ($hasAuroraMods) {
    $GameRoot = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $AuroraModsDir))
    $EverlightAsi = Join-Path $GameRoot "Binaries\Win64\Everlight\Modules\SPF.asi"
    $EverlightDir = Split-Path -Parent $EverlightAsi
    if (Test-Path $EverlightDir) {
        if ($gameProc) {
            Write-Warning "Game is currently running (PID=$($gameProc.Id)); skipped overwriting live $EverlightAsi. Restart game via Aurora to pick up updated Aurora cache."
        } else {
            Copy-Item $DistAsi $EverlightAsi -Force
            $h2 = (Get-FileHash $EverlightAsi -Algorithm SHA256).Hash
            Write-Host "      Deployed to game runtime: $EverlightAsi (SHA256=$($h2.Substring(0,16)))"
        }
    }
}

Write-Host "[OK] SPF deployment complete! Source SHA256=$($srcHash.Substring(0,16))"
