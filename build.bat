@echo off
setlocal EnableDelayedExpansion
rem Build grenade_helper.exe (x64, console).
cd /d "%~dp0"

set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"

rem 1) already inside a VS developer shell?
if defined VSCMD_ARG_TGT_ARCH if exist "%VSINSTALLDIR%\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%VSINSTALLDIR%\VC\Auxiliary\Build\vcvars64.bat"

rem 2) ask vswhere for the newest VS that has the x64 C++ toolset
if not defined VCVARS if exist "!VSWHERE!" (
  for /f "usebackq tokens=*" %%i in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINS=%%i"
  if defined VSINS if exist "!VSINS!\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=!VSINS!\VC\Auxiliary\Build\vcvars64.bat"
)

rem 3) last resort: well-known layout (VS 2022 / 18 and 2019)
if not defined VCVARS (
  for %%v in (18 2022) do (
    for %%e in (Enterprise Professional Community BuildTools) do (
      if not defined VCVARS if exist "%ProgramFiles%\Microsoft Visual Studio\%%v\%%e\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\%%v\%%e\VC\Auxiliary\Build\vcvars64.bat"
    )
  )
)
if not defined VCVARS if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\2019\Community\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%ProgramFiles(x86)%\Microsoft Visual Studio\2019\Community\VC\Auxiliary\Build\vcvars64.bat"

if not defined VCVARS (
  echo [-] vcvars64.bat not found.
  echo     Open an "x64 Native Tools Command Prompt for VS" and run:
  echo     cl /nologo /O2 /std:c++17 /EHsc /W3 grenade_helper.cpp /Fe:grenade_helper.exe /link /SUBSYSTEM:CONSOLE user32.lib
  exit /b 1
)

echo [i] using !VCVARS!
call "!VCVARS!" >nul
cl /nologo /O2 /std:c++17 /EHsc /W3 grenade_helper.cpp /Fe:grenade_helper.exe /link /SUBSYSTEM:CONSOLE user32.lib
echo BUILD_EXIT=%ERRORLEVEL%
