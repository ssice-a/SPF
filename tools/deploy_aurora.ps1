param(
    [string]$AuroraModsDir = "D:\SilverPalaceLauncherCN\Silver Palace\SilverPalace\Content\Paks\AuroraMods",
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

# 1) Stage standalone SPF.asi & ZIP for Aurora GUI -> Injected Plugins import
$DistDir = Join-Path $SpfRoot "dist"
New-Item -ItemType Directory -Force -Path $DistDir | Out-Null
$DistAsi = Join-Path $DistDir "SPF.asi"
Copy-Item $AsiSrc $DistAsi -Force

$DistZip = Join-Path $DistDir "SPF_Aurora_Plugin.zip"
if (Test-Path $DistZip) { Remove-Item $DistZip -Force }
Compress-Archive -Path $DistAsi -DestinationPath $DistZip -Force

Write-Host "[1/2] Staged Aurora GUI plugin:"
Write-Host "      File: $DistAsi"
Write-Host "      ZIP : $DistZip"

# 2) Deploy Aurora-safe persistent data root: <AuroraMods>\_SPF\
#    Aurora's exit sanitizer wipes Binaries\Win64\Everlight & Plugins,
#    so keeping config/offsets/icons/state/logs in AuroraMods\_SPF guarantees 100% persistence!
if (-not (Test-Path $AuroraModsDir)) {
    Write-Warning "AuroraMods directory not found at: $AuroraModsDir (skipping persistent _SPF sync)"
    exit 0
}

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
    Write-Host "[2/2] Installed spf.ini -> $CfgDst"
} else {
    Write-Host "[2/2] Preserved existing $CfgDst (pass -ForceConfig to overwrite)"
}

$OffDst = Join-Path $SpfDataDir "ue54_offsets.ini"
if ($ForceConfig -or -not (Test-Path $OffDst)) {
    Copy-Item $OffsetsSrc $OffDst -Force
    Write-Host "      Installed ue54_offsets.ini -> $OffDst"
} else {
    Write-Host "      Preserved existing $OffDst (pass -ForceConfig to overwrite)"
}

$ProfDst = Join-Path $SpfDataDir "game_profile.ini"
if ((Test-Path $ProfileSrc) -and ($ForceConfig -or -not (Test-Path $ProfDst))) {
    Copy-Item $ProfileSrc $ProfDst -Force
    Write-Host "      Installed game_profile.ini -> $ProfDst"
} else {
    Write-Host "      Preserved existing $ProfDst (pass -ForceConfig to overwrite)"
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

Write-Host "[OK] SPF deployment complete! Source SHA256=$($srcHash.Substring(0,16))"
