@echo off
setlocal
pushd "%~dp0\..\.."

where cl >nul 2>nul
if errorlevel 1 (
  for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul
)
where cl >nul 2>nul
if errorlevel 1 (
  echo [ERROR] MSVC x64 toolchain not found.
  popd
  exit /b 1
)

if not exist "build\imgui\obj" mkdir "build\imgui\obj"
if exist "build\imgui\spf_imgui.lib" (
  if /i not "%~1"=="rebuild" (
    echo [INFO] Reusing cached build\imgui\spf_imgui.lib (pass 'rebuild' to force^)
    popd
    exit /b 0
  )
)

echo [ImGui] Compiling static ImGui 1.93.2 (/MT Win32 + DX11 + DX12 + Null)...
cl /nologo /MP /FS /utf-8 /c /O2 /Oi /Gy /Gw /MT /EHsc /std:c++17 /W3 ^
  /Ideps\imgui /Ideps\imgui\backends ^
  /Fo"build\imgui\obj\\" ^
  deps\imgui\imgui.cpp ^
  deps\imgui\imgui_draw.cpp ^
  deps\imgui\imgui_tables.cpp ^
  deps\imgui\imgui_widgets.cpp ^
  deps\imgui\backends\imgui_impl_win32.cpp ^
  deps\imgui\backends\imgui_impl_dx11.cpp ^
  deps\imgui\backends\imgui_impl_dx12.cpp ^
  deps\imgui\backends\imgui_impl_null.cpp
if errorlevel 1 (
  popd
  exit /b 1
)

lib /nologo /OUT:"build\imgui\spf_imgui.lib" ^
  build\imgui\obj\imgui.obj ^
  build\imgui\obj\imgui_draw.obj ^
  build\imgui\obj\imgui_tables.obj ^
  build\imgui\obj\imgui_widgets.obj ^
  build\imgui\obj\imgui_impl_win32.obj ^
  build\imgui\obj\imgui_impl_dx11.obj ^
  build\imgui\obj\imgui_impl_dx12.obj ^
  build\imgui\obj\imgui_impl_null.obj
if errorlevel 1 (
  popd
  exit /b 1
)

echo [ImGui] Built build\imgui\spf_imgui.lib OK.
popd
exit /b 0
