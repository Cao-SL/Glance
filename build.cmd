@echo off
rem Build Glance. Usage: build.cmd [Release|Debug] [dir]   (default Release, into build\<config>;
rem with a second argument: into build\<dir>, so several builds can run side by side)
rem Toolchain: MSVC from Visual Studio + CMake/Ninja from E:\DevTools or D:\DevTools (nothing installed on C:).
setlocal
set CONFIG=%1
if "%CONFIG%"=="" set CONFIG=Release
set "PATH=E:\DevTools\cmake\bin;E:\DevTools\ninja;D:\DevTools\cmake\bin;D:\DevTools\ninja;%PATH%"

if defined VCToolsInstallDir goto :build
set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
  for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
)
rem fallback: newest Visual Studio found under Program Files
if not defined VCVARS for /d %%v in ("%ProgramFiles%\Microsoft Visual Studio\*") do for /d %%e in ("%%v\*") do if exist "%%e\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%e\VC\Auxiliary\Build\vcvars64.bat"
rem fallback: Build Tools installed next to CMake/Ninja
if not defined VCVARS for %%d in (E D) do if exist "%%d:\DevTools\VS2022BuildTools\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%d:\DevTools\VS2022BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not defined VCVARS (
  echo Visual Studio with the C++ x64 tools was not found.
  exit /b 1
)
call "%VCVARS%" >nul || exit /b 1

:build
set BUILD_DIR=%~dp0build\%CONFIG%
if not "%2"=="" set BUILD_DIR=%~dp0build\%2
rem cl prints its "including file" notes in the console code page; ninja records headers only when the notes look as they
rem did at configure time. Always UTF-8 therefore, and a folder configured before this (no marker) starts over: with lost
rem records a changed header does not rebuild its users (0.7.0 was linked from stale objects that way).
for /f "tokens=2 delims=:" %%c in ('chcp') do set "OLDCP=%%c"
chcp 65001 >nul
set FRESH=
if exist "%BUILD_DIR%\CMakeCache.txt" if not exist "%BUILD_DIR%\utf8-deps" set FRESH=--fresh
cmake %FRESH% -S "%~dp0." -B "%BUILD_DIR%" -G Ninja -DCMAKE_BUILD_TYPE=%CONFIG% >nul || goto :failed
echo.> "%BUILD_DIR%\utf8-deps"
cmake --build "%BUILD_DIR%" || goto :failed
if defined OLDCP chcp %OLDCP% >nul
echo Built: %BUILD_DIR%\glance.exe
exit /b 0

:failed
if defined OLDCP chcp %OLDCP% >nul
exit /b 1
