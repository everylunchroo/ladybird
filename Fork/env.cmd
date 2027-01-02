@echo off
rem Runs a command from the repo root inside a Visual Studio x64 environment.
rem Caches the Visual Studio environment delta in %TEMP%\ladybird-vsdev-env-v1.cmd for near-instant startup.
rem Usage: Fork\env.cmd py Meta\ladybird.py build
setlocal

set "LADYBIRD_ENV_CACHE=%TEMP%\ladybird-vsdev-env-v1.cmd"
set "LADYBIRD_ENV_STAMP=%TEMP%\ladybird-vsdev-env-v1.stamp"

if defined LADYBIRD_NO_ENV_CACHE goto :cold_init
if not exist "%LADYBIRD_ENV_CACHE%" goto :cold_init
if not exist "%LADYBIRD_ENV_STAMP%" goto :cold_init

set "CACHED_VSDEV="
for /f "usebackq tokens=1 delims=|" %%i in ("%LADYBIRD_ENV_STAMP%") do set "CACHED_VSDEV=%%i"
if not defined CACHED_VSDEV goto :cold_init
if not exist "%CACHED_VSDEV%" goto :cold_init

call "%LADYBIRD_ENV_CACHE%"
if errorlevel 1 goto :cold_init
goto :apply_fork_env

:cold_init
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" echo env.cmd: vswhere.exe not found, is Visual Studio installed? 1>&2 & exit /b 1
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSROOT=%%i"
if not defined VSROOT echo env.cmd: no Visual Studio installation found 1>&2 & exit /b 1
rem VsDevCmd looks for vswhere on PATH and prints an error on every run when it is missing.
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
set "LADYBIRD_PRE_PATH=%PATH%"
call "%VSROOT%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul || exit /b 1

if defined LADYBIRD_NO_ENV_CACHE goto :apply_fork_env
powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0write-vs-env-cache.ps1" -CacheFile "%LADYBIRD_ENV_CACHE%" -StampFile "%LADYBIRD_ENV_STAMP%" -VsDevCmd "%VSROOT%\Common7\Tools\VsDevCmd.bat" >nul 2>&1
set "LADYBIRD_PRE_PATH="

:apply_fork_env
rem The CMake bundled with Visual Studio is 32-bit. It reports the host as x86, which breaks the vcpkg triplet
rem detection, so a 64-bit CMake has to come first. Override the folder with LADYBIRD_CMAKE_DIR.
if not defined LADYBIRD_CMAKE_DIR set "LADYBIRD_CMAKE_DIR=%USERPROFILE%\scoop\apps\cmake\current\bin"
if exist "%LADYBIRD_CMAKE_DIR%\cmake.exe" set "PATH=%LADYBIRD_CMAKE_DIR%;%PATH%"

rem Clang 23 warns about set-but-unused globals, which upstream's Clang 22 CI does not see, and the build uses
rem -Werror. CL is prepended to every clang-cl command line.
rem Upstream's ExtensionPlaces.cpp leaves Request::load_serial out of an initializer in clear_history(), which only
rem zeroes a field that path never reads. Drop missing-field-initializers once upstream fills it in.
if not defined CL set "CL=-Wno-error=unused-but-set-global -Wno-error=missing-field-initializers"

rem Give sccache enough room for both C++ and Rust compilation artifacts.
if not defined SCCACHE_CACHE_SIZE set "SCCACHE_CACHE_SIZE=20G"

rem Visual Studio points VCPKG_ROOT at its own vcpkg. When a plain ninja call makes CMake run again, that value
rem switches the build to the other vcpkg, which deletes the CMake cache and rebuilds every dependency with another
rem compiler. This is the value that Meta\ladybird.py sets for the Release preset.
for %%i in ("%~dp0..") do set "VCPKG_ROOT=%%~fi\Build\vcpkg-release"

cd /d "%~dp0.." || exit /b 1
%*
set "LADYBIRD_RESULT=%ERRORLEVEL%"
rem cargo keeps what every older build made, 3 to 5 GB for each sync with upstream, so a build that passed deletes it.
rem What goes wrong there is printed, and does not fail the build.
if "%LADYBIRD_RESULT%"=="0" if /i "%~2"=="Meta\ladybird.py" if /i "%~3"=="build" py -3 Fork\prune-build.py
exit /b %LADYBIRD_RESULT%
