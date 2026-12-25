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
if not exist "bin" mkdir "bin"
if not exist "bin\tools" mkdir "bin\tools"
if not exist "build\obj" mkdir "build\obj"
if not exist "build\symbols" mkdir "build\symbols"
if not exist "build\tests" mkdir "build\tests"

set "SPF_CORE_OBJS=build\obj\spf_ini_parser.obj build\obj\spf_i18n.obj build\obj\spf_expr_vm.obj build\obj\spf_program_compiler.obj build\obj\spf_state_store.obj"
set "SPF_UE_BRIDGE_OBJS=build\obj\spf_ue54_reflection.obj build\obj\spf_ue54_material_bridge.obj build\obj\spf_ue54_physics_bridge.obj build\obj\spf_ue54_live_bridge.obj"
set "SPF_UE_HOOK_OBJS=build\obj\spf_ue54_discovery.obj build\obj\spf_ue54_hooks.obj build\obj\spf_x64_detour.obj"

echo [1/5] Ensuring static ImGui library and embedded seed blob...
call tools\scripts\build_imgui.bat %~1
if %errorlevel% neq 0 goto :failed
python tools\scripts\generate_embedded_seed.py
if %errorlevel% neq 0 goto :failed

echo [2/5] Compiling SPF modular production objects (/MT /W4 /WX /std:c++17 — ZERO DX12 hook)...
cl /nologo /MP /FS /utf-8 /c /O2 /Oi /Gy /Gw /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /DSPF_BUILD_PRODUCTION=1 ^
  /Isrc /Ibuild\gen /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"build\obj\\" ^
  /Fd"build\obj\spf_compile.pdb" ^
  src\core\spf_ini_parser.cpp ^
  src\core\spf_i18n.cpp ^
  src\core\spf_expr_vm.cpp ^
  src\core\spf_program_compiler.cpp ^
  src\core\spf_state_store.cpp ^
  src\assets\spf_assets.cpp ^
  src\assets\spf_embedded_seed.cpp ^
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

echo [3/5] Linking production bin\SPF.asi (symbols -> build\symbols\SPF.pdb)...
link /nologo /DLL /DEBUG /OPT:REF /OPT:ICF /INCREMENTAL:NO /NODEFAULTLIB:MSVCRT ^
  /OUT:"bin\SPF.asi" ^
  /PDB:"build\symbols\SPF.pdb" ^
  /IMPLIB:"build\symbols\SPF.lib" ^
  %SPF_CORE_OBJS% ^
  build\obj\spf_assets.obj ^
  build\obj\spf_embedded_seed.obj ^
  build\obj\spf_iostore_scanner.obj ^
  build\obj\spf_ui_panel.obj ^
  build\obj\spf_ui_orchestrator.obj ^
  build\obj\spf_ue_adapter.obj ^
  %SPF_UE_BRIDGE_OBJS% ^
  %SPF_UE_HOOK_OBJS% ^
  build\obj\spf_overlay_window.obj ^
  build\obj\spf_win32_input.obj ^
  build\obj\spf_dll_main.obj ^
  build\imgui\spf_imgui.lib ^
  d3d11.lib windowscodecs.lib ole32.lib user32.lib gdi32.lib
if %errorlevel% neq 0 goto :failed

echo [4/5] Building CLI tools and offline DX12 previewer (bin\tools\*)...
cl /nologo /utf-8 /c /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"build\obj\spf_dx12_overlay.obj" ^
  /Fd"build\obj\spf_dx12_overlay.pdb" ^
  src\entry\spf_dx12_overlay.cpp
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc ^
  /Fo"build\obj\spf_validate.obj" ^
  /Fd"build\obj\spf_validate.pdb" ^
  tools\cli\spf_validate.cpp ^
  %SPF_CORE_OBJS% ^
  build\obj\spf_assets.obj ^
  /Fe"bin\tools\spf_validate.exe" ^
  /link /INCREMENTAL:NO /PDB:"build\symbols\spf_validate.pdb" /NODEFAULTLIB:MSVCRT windowscodecs.lib ole32.lib user32.lib
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc ^
  /Fo"build\obj\spf_convert.obj" ^
  /Fd"build\obj\spf_convert.pdb" ^
  tools\cli\spf_convert.cpp ^
  %SPF_CORE_OBJS% ^
  build\obj\spf_iostore_scanner.obj ^
  /Fe"bin\tools\spf_convert.exe" ^
  /link /INCREMENTAL:NO /PDB:"build\symbols\spf_convert.pdb" /NODEFAULTLIB:MSVCRT user32.lib
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"build\obj\spf_ui_preview.obj" ^
  /Fd"build\obj\spf_ui_preview.pdb" ^
  tools\cli\spf_ui_preview.cpp ^
  %SPF_CORE_OBJS% ^
  build\obj\spf_assets.obj ^
  build\obj\spf_ui_panel.obj ^
  build\obj\spf_ui_orchestrator.obj ^
  build\obj\spf_ue_adapter.obj ^
  build\obj\spf_dx12_overlay.obj ^
  build\imgui\spf_imgui.lib ^
  /Fe"bin\tools\spf_ui_preview.exe" ^
  /link /INCREMENTAL:NO /PDB:"build\symbols\spf_ui_preview.pdb" /NODEFAULTLIB:MSVCRT d3d12.lib dxgi.lib windowscodecs.lib ole32.lib user32.lib
if %errorlevel% neq 0 goto :failed

echo [5/5] Building and running all verification suites (build\tests\*)...
cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX /bigobj ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"build\obj\test_spf_core.obj" ^
  /Fd"build\obj\test_spf_core.pdb" ^
  tests\test_spf_core.cpp ^
  %SPF_CORE_OBJS% ^
  build\obj\spf_assets.obj ^
  build\obj\spf_embedded_seed.obj ^
  build\obj\spf_iostore_scanner.obj ^
  build\obj\spf_ui_orchestrator.obj ^
  build\obj\spf_ue_adapter.obj ^
  %SPF_UE_BRIDGE_OBJS% ^
  %SPF_UE_HOOK_OBJS% ^
  /Fe"build\tests\test_spf_core.exe" ^
  /link /INCREMENTAL:NO /PDB:"build\symbols\test_spf_core.pdb" /NODEFAULTLIB:MSVCRT windowscodecs.lib ole32.lib user32.lib
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"build\obj\test_spf_perf.obj" ^
  /Fd"build\obj\test_spf_perf.pdb" ^
  tests\test_spf_perf.cpp ^
  %SPF_CORE_OBJS% ^
  build\obj\spf_assets.obj ^
  build\obj\spf_iostore_scanner.obj ^
  build\obj\spf_ui_orchestrator.obj ^
  build\obj\spf_ue_adapter.obj ^
  %SPF_UE_BRIDGE_OBJS% ^
  %SPF_UE_HOOK_OBJS% ^
  /Fe"build\tests\test_spf_perf.exe" ^
  /link /INCREMENTAL:NO /PDB:"build\symbols\test_spf_perf.pdb" /NODEFAULTLIB:MSVCRT windowscodecs.lib ole32.lib user32.lib
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /DSPF_UI_TEST=1 ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"build\obj\test_spf_ui_smoke.obj" ^
  /Fd"build\obj\test_spf_ui_smoke.pdb" ^
  tests\test_spf_ui_smoke.cpp ^
  %SPF_CORE_OBJS% ^
  build\obj\spf_assets.obj ^
  build\obj\spf_ui_panel.obj ^
  build\obj\spf_ui_orchestrator.obj ^
  build\obj\spf_ue_adapter.obj ^
  build\imgui\spf_imgui.lib ^
  /Fe"build\tests\test_spf_ui_smoke.exe" ^
  /link /INCREMENTAL:NO /PDB:"build\symbols\test_spf_ui_smoke.pdb" /NODEFAULTLIB:MSVCRT d3d12.lib dxgi.lib windowscodecs.lib ole32.lib user32.lib
if %errorlevel% neq 0 goto :failed

cl /nologo /utf-8 /O2 /Zi /MT /EHsc /std:c++17 /W4 /WX ^
  /Isrc /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"build\obj\test_spf_dx12_hook.obj" ^
  /Fd"build\obj\test_spf_dx12_hook.pdb" ^
  tests\test_spf_dx12_hook.cpp ^
  %SPF_CORE_OBJS% ^
  build\obj\spf_assets.obj ^
  build\obj\spf_embedded_seed.obj ^
  build\obj\spf_iostore_scanner.obj ^
  build\obj\spf_ui_panel.obj ^
  build\obj\spf_ui_orchestrator.obj ^
  build\obj\spf_ue_adapter.obj ^
  %SPF_UE_BRIDGE_OBJS% ^
  %SPF_UE_HOOK_OBJS% ^
  build\obj\spf_overlay_window.obj ^
  build\obj\spf_win32_input.obj ^
  build\obj\spf_dll_main.obj ^
  build\imgui\spf_imgui.lib ^
  /Fe"build\tests\test_spf_dx12_hook.exe" ^
  /link /INCREMENTAL:NO /PDB:"build\symbols\test_spf_dx12_hook.pdb" /IMPLIB:"build\symbols\test_spf_dx12_hook.lib" /NODEFAULTLIB:MSVCRT d3d11.lib windowscodecs.lib ole32.lib user32.lib gdi32.lib
if %errorlevel% neq 0 goto :failed

echo --- Running test_spf_core.exe ---
build\tests\test_spf_core.exe
if %errorlevel% neq 0 goto :failed

echo --- Running test_spf_perf.exe (Phase 1 DAG, Multi-Mod, MPC, Dissolve, 20k-INI Perf ^& 100-Map Leak) ---
build\tests\test_spf_perf.exe
if %errorlevel% neq 0 goto :failed

echo --- Running test_spf_ui_smoke.exe ---
build\tests\test_spf_ui_smoke.exe
if %errorlevel% neq 0 goto :failed

echo --- Running test_spf_dx12_hook.exe (Production Host + Layered Overlay + Input + Watcher) ---
build\tests\test_spf_dx12_hook.exe
if %errorlevel% neq 0 goto :failed

echo --- Validating all example mod.ini files ---
bin\tools\spf_validate.exe examples\Alf_Deluxe\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_validate.exe examples\Hand_Interaction\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_validate.exe examples\Alf_Interactive\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_validate.exe examples\SPF_Global_MaterialOverride\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_validate.exe examples\SPF_Global_MaterialWetGloss\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_validate.exe examples\SPF_Shell_ModHub\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_validate.exe examples\Alf_CustomUI\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_validate.exe examples\Mimino_Showcase\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_validate.exe examples\SPF_Global_NiagaraEffect\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_validate.exe examples\Stocking_Interactive\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_validate.exe examples\Rosy_Interact\mod.ini
if %errorlevel% neq 0 goto :failed
bin\tools\spf_convert.exe --help >nul
if %errorlevel% neq 0 goto :failed

echo --- Running real DX12 preview smoke (5 frames) ---
bin\tools\spf_ui_preview.exe --smoke-frames 5
if %errorlevel% neq 0 goto :failed

where python >nul 2>nul
if %errorlevel% equ 0 (
  echo --- Running static UE5 usmap/Shipping schema validation ---
  python tools\scripts\verify_usmap_schema.py
  if %errorlevel% neq 0 goto :failed
)

echo [OK] Production bin\SPF.asi, bin\tools\*, and all verification tests PASSED.
popd
exit /b 0

:failed
echo [FAILED] SPF build or test failed.
popd
exit /b 1
