@echo off
rem Runs a command from the repo root inside a Visual Studio x64 environment.
rem Usage: Fork\env.cmd py Meta\ladybird.py build
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" echo env.cmd: vswhere.exe not found, is Visual Studio installed? 1>&2 & exit /b 1
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSROOT=%%i"
if not defined VSROOT echo env.cmd: no Visual Studio installation found 1>&2 & exit /b 1
rem VsDevCmd looks for vswhere on PATH and prints an error on every run when it is missing.
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSROOT%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul || exit /b 1

rem The CMake bundled with Visual Studio is 32-bit. It reports the host as x86, which breaks the vcpkg triplet
rem detection, so a 64-bit CMake has to come first. Override the folder with LADYBIRD_CMAKE_DIR.
if not defined LADYBIRD_CMAKE_DIR set "LADYBIRD_CMAKE_DIR=%USERPROFILE%\scoop\apps\cmake\current\bin"
if exist "%LADYBIRD_CMAKE_DIR%\cmake.exe" set "PATH=%LADYBIRD_CMAKE_DIR%;%PATH%"

rem Clang 23 warns about set-but-unused globals, which upstream's Clang 22 CI does not see, and the build uses
rem -Werror. CL is prepended to every clang-cl command line.
if not defined CL set "CL=-Wno-error=unused-but-set-global"

rem Visual Studio points VCPKG_ROOT at its own vcpkg. When a plain ninja call makes CMake run again, that value
rem switches the build to the other vcpkg, which deletes the CMake cache and rebuilds every dependency with another
rem compiler. This is the value that Meta\ladybird.py sets for the Release preset.
for %%i in ("%~dp0..") do set "VCPKG_ROOT=%%~fi\Build\vcpkg-release"

cd /d "%~dp0.." || exit /b 1
%*
exit /b %ERRORLEVEL%
