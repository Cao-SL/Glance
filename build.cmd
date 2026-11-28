@echo off
rem Build Glance. Usage: build.cmd [Release|Debug]   (default Release)
rem Toolchain: MSVC from Visual Studio + CMake/Ninja from E:\DevTools (nothing installed on C:).
setlocal
set CONFIG=%1
if "%CONFIG%"=="" set CONFIG=Release
set "PATH=E:\DevTools\cmake\bin;E:\DevTools\ninja;%PATH%"

if not defined VCToolsInstallDir (
  for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
  call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
)

set BUILD_DIR=%~dp0build\%CONFIG%
cmake -S "%~dp0." -B "%BUILD_DIR%" -G Ninja -DCMAKE_BUILD_TYPE=%CONFIG% >nul || exit /b 1
cmake --build "%BUILD_DIR%" || exit /b 1
echo Built: %BUILD_DIR%\glance.exe
