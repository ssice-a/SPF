@echo off
setlocal
pushd "%~dp0"

where cl >nul 2>nul
if errorlevel 1 (
  for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul
)
where cl >nul 2>nul
if errorlevel 1 (
  echo [ERROR] MSVC x64 tools unavailable.
  goto :failed
)

set "ERRORLEVEL="
if not exist "bin\obj" mkdir "bin\obj"

set "SPF_CORE_OBJS=bin\obj\spf_ini_parser.obj bin\obj\spf_expr_vm.obj bin\obj\spf_program_compiler.obj bin\obj\spf_state_store.obj"
set "SPF_UE_BRIDGE_OBJS=bin\obj\spf_ue54_reflection.obj bin\obj\spf_ue54_material_bridge.obj bin\obj\spf_ue54_physics_bridge.obj bin\obj\spf_ue54_live_bridge.obj"
set "SPF_UE_HOOK_OBJS=bin\obj\spf_ue54_discovery.obj bin\obj\spf_ue54_hooks.obj bin\obj\spf_x64_detour.obj"

echo [1/5] Ensuring static ImGui library...
call tools\build_imgui.bat %~1
if %errorlevel% neq 0 goto :failed

echo [2/5] Compiling SPF modular production objects (/MT /W4 /WX /std:c++17 — ZERO DX12 hook)...
cl /nologo /MP /FS /utf-8 /c /O2 /Oi /Gy /Gw /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /DSPF_BUILD_PRODUCTION=1 ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"bin\obj\\" ^
  /Fd"bin\spf_compile.pdb" ^
  src\core\spf_ini_parser.cpp ^
  src\core\spf_expr_vm.cpp ^
  src\core\spf_program_compiler.cpp ^
  src\core\spf_state_store.cpp ^
  src\assets\spf_assets.cpp ^
  src\assets\spf_iostore_scanner.cpp ^
  src\ui\spf_ui_panel.cpp ^
  src\ui\spf_ui_orchestrator.cpp ^
  src\ue\spf_ue_adapter.cpp ^
  src\ue\spf_ue54_reflection.cpp ^
  src\ue\spf_ue54_material_bridge.cpp ^
  src\ue\spf_ue54_physics_bridge.cpp ^
  src\ue\spf_ue54_live_bridge.cpp ^
  src\ue\spf_ue54_discovery.cpp ^
  src\ue\spf_ue54_hooks.cpp ^
  src\ue\spf_x64_detour.cpp ^
  src\entry\spf_overlay_window.cpp ^
  src\entry\spf_win32_input.cpp ^
  src\entry\spf_dll_main.cpp
if %errorlevel% neq 0 goto :failed

echo [3/5] Linking bin\SPF.asi (pure code, ZERO embedded art assets, ZERO DX12/DXGI imports)...
link /nologo /DLL /DEBUG /OPT:REF /OPT:ICF /INCREMENTAL:NO /NODEFAULTLIB:MSVCRT ^
  /OUT:"bin\SPF.asi" ^
  /PDB:"bin\SPF.pdb" ^
  %SPF_CORE_OBJS% ^
  bin\obj\spf_assets.obj ^
  bin\obj\spf_iostore_scanner.obj ^
  bin\obj\spf_ui_panel.obj ^
  bin\obj\spf_ui_orchestrator.obj ^
  bin\obj\spf_ue_adapter.obj ^
  %SPF_UE_BRIDGE_OBJS% ^
  %SPF_UE_HOOK_OBJS% ^
  bin\obj\spf_overlay_window.obj ^
  bin\obj\spf_win32_input.obj ^
  bin\obj\spf_dll_main.obj ^
  bin\spf_imgui.lib ^
  d3d11.lib windowscodecs.lib ole32.lib user32.lib gdi32.lib
if %errorlevel% neq 0 goto :failed

echo [4/5] Building standalone DX12 previewer, CLI validator, and Pak converter...
cl /nologo /utf-8 /c /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"bin\obj\spf_dx12_overlay.obj" src\entry\spf_dx12_overlay.cpp
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc ^
  /Fo"bin\obj\spf_validate.obj" ^
  tools\spf_validate.cpp ^
  %SPF_CORE_OBJS% ^
  bin\obj\spf_assets.obj ^
  /Fe"bin\spf_validate.exe" ^
  /link /NODEFAULTLIB:MSVCRT windowscodecs.lib ole32.lib user32.lib
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc ^
  /Fo"bin\obj\spf_convert.obj" ^
  tools\spf_convert.cpp ^
  %SPF_CORE_OBJS% ^
  bin\obj\spf_iostore_scanner.obj ^
  /Fe"bin\spf_convert.exe" ^
  /link /NODEFAULTLIB:MSVCRT user32.lib
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"bin\obj\spf_ui_preview.obj" ^
  tools\spf_ui_preview.cpp ^
  %SPF_CORE_OBJS% ^
  bin\obj\spf_assets.obj ^
  bin\obj\spf_ui_panel.obj ^
  bin\obj\spf_ui_orchestrator.obj ^
  bin\obj\spf_ue_adapter.obj ^
  bin\obj\spf_dx12_overlay.obj ^
  bin\spf_imgui.lib ^
  /Fe"bin\spf_ui_preview.exe" ^
  /link /NODEFAULTLIB:MSVCRT d3d12.lib dxgi.lib windowscodecs.lib ole32.lib user32.lib
if %errorlevel% neq 0 goto :failed

echo [5/5] Building and running all verification suites...
cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"bin\obj\test_spf_core.obj" ^
  tests\test_spf_core.cpp ^
  %SPF_CORE_OBJS% ^
  bin\obj\spf_assets.obj ^
  bin\obj\spf_iostore_scanner.obj ^
  bin\obj\spf_ui_orchestrator.obj ^
  bin\obj\spf_ue_adapter.obj ^
  %SPF_UE_BRIDGE_OBJS% ^
  %SPF_UE_HOOK_OBJS% ^
  /Fe"bin\test_spf_core.exe" ^
  /link /NODEFAULTLIB:MSVCRT windowscodecs.lib ole32.lib user32.lib
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"bin\obj\test_spf_perf.obj" ^
  tests\test_spf_perf.cpp ^
  %SPF_CORE_OBJS% ^
  bin\obj\spf_assets.obj ^
  bin\obj\spf_iostore_scanner.obj ^
  bin\obj\spf_ui_orchestrator.obj ^
  bin\obj\spf_ue_adapter.obj ^
  %SPF_UE_BRIDGE_OBJS% ^
  %SPF_UE_HOOK_OBJS% ^
  /Fe"bin\test_spf_perf.exe" ^
  /link /NODEFAULTLIB:MSVCRT windowscodecs.lib ole32.lib user32.lib
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /DSPF_UI_TEST=1 ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"bin\obj\test_spf_ui_smoke.obj" ^
  tests\test_spf_ui_smoke.cpp ^
  %SPF_CORE_OBJS% ^
  bin\obj\spf_assets.obj ^
  bin\obj\spf_ui_panel.obj ^
  bin\obj\spf_ui_orchestrator.obj ^
  bin\obj\spf_ue_adapter.obj ^
  bin\spf_imgui.lib ^
  /Fe"bin\test_spf_ui_smoke.exe" ^
  /link /NODEFAULTLIB:MSVCRT d3d12.lib dxgi.lib windowscodecs.lib ole32.lib user32.lib
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"bin\obj\test_spf_dx12_hook.obj" ^
  tests\test_spf_dx12_hook.cpp ^
  %SPF_CORE_OBJS% ^
  bin\obj\spf_assets.obj ^
  bin\obj\spf_iostore_scanner.obj ^
  bin\obj\spf_ui_panel.obj ^
  bin\obj\spf_ui_orchestrator.obj ^
  bin\obj\spf_ue_adapter.obj ^
  %SPF_UE_BRIDGE_OBJS% ^
  %SPF_UE_HOOK_OBJS% ^
  bin\obj\spf_overlay_window.obj ^
  bin\obj\spf_win32_input.obj ^
  bin\obj\spf_dll_main.obj ^
  bin\spf_imgui.lib ^
  /Fe"bin\test_spf_dx12_hook.exe" ^
  /link /NODEFAULTLIB:MSVCRT d3d11.lib windowscodecs.lib ole32.lib user32.lib gdi32.lib
if %errorlevel% neq 0 goto :failed

echo --- Running test_spf_core.exe ---
bin\test_spf_core.exe
if %errorlevel% neq 0 goto :failed

echo --- Running test_spf_perf.exe (Phase 1 DAG, Multi-Mod, MPC, Dissolve, 20k-INI Perf ^& 100-Map Leak) ---
bin\test_spf_perf.exe
if %errorlevel% neq 0 goto :failed

echo --- Running test_spf_ui_smoke.exe ---
bin\test_spf_ui_smoke.exe
if %errorlevel% neq 0 goto :failed

echo --- Running test_spf_dx12_hook.exe (Production Host + Layered Overlay + Input + Watcher) ---
bin\test_spf_dx12_hook.exe
if %errorlevel% neq 0 goto :failed

echo --- Validating all example mod.ini files ---
bin\spf_validate.exe examples\Alf_Deluxe\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_validate.exe examples\Hand_Interaction\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_validate.exe examples\Alf_Interactive\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_validate.exe examples\SPF_Global_Dissolve\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_validate.exe examples\SPF_Global_MaterialOverride\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_validate.exe examples\SPF_Global_MaterialWetGloss\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_validate.exe examples\SPF_Shell_ModHub\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_validate.exe examples\Alf_CustomUI\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_validate.exe examples\Mimino_Showcase\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_validate.exe examples\SPF_Global_NiagaraEffect\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_validate.exe examples\Stocking_Interactive\mod.ini
if %errorlevel% neq 0 goto :failed
bin\spf_convert.exe --help >nul
if %errorlevel% neq 0 goto :failed

echo --- Running real DX12 preview smoke (5 frames) ---
bin\spf_ui_preview.exe --smoke-frames 5
if %errorlevel% neq 0 goto :failed

echo [OK] SPF.asi, spf_ui_preview.exe, and all verification tests PASSED.
popd
exit /b 0

:failed
echo [FAILED] SPF build or test failed.
popd
exit /b 1